// Three explicitly selected bench position lanes. Transport-only state: actual device
// behavior and color curves remain in the shared Rust controller.
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "rules.h"
#include "radio_log.h"
#include "zigbee_watch.h"

#define TAG "lh-watch"
#define TICK_MS 100
#define POLL_MS 2000
#define TIMEOUT_MS 1500
#define MAX_AGE_MS 5000
#define SETTLE_MS 500
#define WHEEL_MAX_AGE_MS 3000
#define QUEUE_CAPACITY 32
#define WATCH_COUNT 16
#define BENCH_COUNT 3

typedef enum { PROFILE_OUTLET, PROFILE_LEVEL, PROFILE_WHITE, PROFILE_RGB } profile_t;
typedef enum { PHASE_IDLE, PHASE_POWER, PHASE_LEVEL, PHASE_COLOR } phase_t;
enum { COLOR_MODE_HS=0, COLOR_MODE_XY=1, COLOR_MODE_CT=2 };
enum { COLOR_CAP_XY=1<<3, COLOR_CAP_CT=1<<4 };

typedef struct {
    uint16_t endpoint;
    uint8_t kind, count;
    uint64_t number, received;
} input_t;

typedef struct {
    bool network_ready;
    bool managed;
    bool probe; // stopped-controller, read-only inventory lane
    bool scheduled;
    bool active;
    bool reconfigure;
    bool waiting, retried;
    bool baseline;
    bool confirm;
    bool emitted;
    profile_t profile;
    phase_t phase;
    esp_zb_ieee_addr_t ieee;
    uint8_t endpoint;
    uint8_t transaction;
    uint16_t source;
    bool on;
    uint8_t level;
    uint16_t mired, min, max;
    uint16_t x, y, expected_x, expected_y;
    uint8_t color_mode;
    uint64_t deadline, due, cycle_started, fresh_at, number;
    uint16_t wheel;
    lh_command_t expected, command;
    uint64_t bridge_ticket;
    uint8_t bridge_status, bridge_kind;
    lh_engine_t *engine;
    input_t *queue;
    unsigned head, length;
    uint64_t last_number;
    bool seen_number;
    uint64_t report_due;
    uint8_t completed, failed, last_error, failed_phase;
} watch_t;
static watch_t watches[WATCH_COUNT];
static input_t bench_queues[BENCH_COUNT][QUEUE_CAPACITY];
static uint8_t route_mask;
static uint64_t last_bridge_ticket;

static void fail_pending_bridge(watch_t *w)
{
    if (w->bridge_status == LH_WRITE_PENDING) w->bridge_status = LH_WRITE_FAILED;
}

static void clear_route(void)
{
    route_mask = 0;
    for (unsigned i=0; i<WATCH_COUNT; ++i) {
        watch_t *w=&watches[i];
        w->head=w->length=0;
        w->seen_number=false;
        if (w->engine) lh_engine_wheel_reset(w->engine,1);
    }
}

static uint64_t millis(void) { return (uint64_t)esp_timer_get_time() / 1000; }

static bool resolve(watch_t *w, uint16_t *address)
{
    *address = esp_zb_address_short_by_ieee(w->ieee);
    esp_zb_ieee_addr_t actual;
    return *address > 0 && *address < 0xfff8 &&
        esp_zb_ieee_address_by_short(*address, actual) == ESP_OK &&
        memcmp(actual, w->ieee, sizeof(actual)) == 0;
}

// One summary per managed slot per 15 seconds, under the existing SDK lock.
// Keep radio diagnostics independent from admin polling. No addresses or values.
typedef enum {
    CYCLE_OK, CYCLE_ADDRESS, CYCLE_TIMEOUT, CYCLE_STALE, CYCLE_STATUS,
    CYCLE_ATTRIBUTE, CYCLE_AGE, CYCLE_MISMATCH, CYCLE_DISPATCH
} cycle_result_t;

static void record_cycle(watch_t *w, cycle_result_t result)
{
    if (!w->managed || w->probe) return;
    if (result == CYCLE_OK) {
        if (w->completed < UINT8_MAX) ++w->completed;
    } else {
        if (w->failed < UINT8_MAX) ++w->failed;
        w->last_error = result;
        w->failed_phase = w->phase;
    }
    uint64_t now = millis();
    if (now < w->report_due) return;
    // a = zero-based slot. b = completed, failed, last failure, phase (low byte first).
    lh_radio_record(LH_ZB_CYCLES, (int)(w-watches),
        w->completed | (w->failed << 8) | (w->last_error << 16) | (w->failed_phase << 24));
    w->completed = w->failed = w->last_error = w->failed_phase = 0;
    w->report_due = now + 15000;
}

static void reset_observation(watch_t *w, cycle_result_t result, const char *reason)
{
    record_cycle(w, result);
    ESP_LOGW(TAG, "%s; requiring fresh baseline", reason);
    if (route_mask & (1u << (w-watches))) clear_route();
    if (w->engine) lh_engine_disconnect(w->engine, 0);
    w->waiting = false;
    w->baseline = false;
    fail_pending_bridge(w);
    w->confirm = false;
    w->wheel = 0;
    w->phase = PHASE_IDLE;
    w->due = millis() + POLL_MS;
}

static void capture(uint8_t slot, lh_command_t command, void *context)
{
    watch_t *w=context;
    if (slot == 0) {
        w->command = command;
        w->emitted = true;
    }
}

static double linear_component(uint8_t value)
{
    double c = (double)value / 255.0;
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

static bool rgb_to_xy(const uint8_t rgb[3], uint16_t *x, uint16_t *y)
{
    // Same sRGB transfer and CIE matrix as the desktop Matter transport.
    double r = linear_component(rgb[0]);
    double g = linear_component(rgb[1]);
    double b = linear_component(rgb[2]);
    double xx = 0.4124564 * r + 0.3575761 * g + 0.1804375 * b;
    double yy = 0.2126729 * r + 0.7151522 * g + 0.0721750 * b;
    double zz = 0.0193339 * r + 0.1191920 * g + 0.9503041 * b;
    double sum = xx + yy + zz;
    if (sum == 0) return false;
    *x = (uint16_t)round(65536.0 * xx / sum);
    *y = (uint16_t)round(65536.0 * yy / sum);
    return true;
}

typedef struct {
    uint16_t transition_ds;
    bool preserve_power; // Only for plain MoveToLevel
    bool exact_xy;
    uint16_t x,y;
} dispatch_options_t;

static bool valid_xy(uint16_t x,uint16_t y)
{
    return x<=65279 && y<=65279 && (uint32_t)x+y<=65536 && (x || y);
}

// Call only after returning from Rust; no synchronous reentry into its context.
static bool dispatch(watch_t *w, lh_command_t command, dispatch_options_t options)
{
    uint16_t address;
    if (!w->active || w->probe || !w->network_ready || !resolve(w,&address)) return false;
    const uint16_t transition_ds=options.transition_ds;
    esp_zb_zcl_basic_cmd_t basic = {0};
    basic.dst_addr_u.addr_short = address;
    basic.dst_endpoint = w->endpoint;
    basic.src_endpoint = LH_ZIGBEE_ENDPOINT;
    uint8_t tsn;
    switch (command.kind) {
    case LH_POWER: {
        if (command.value > 1) return false;
        esp_zb_zcl_on_off_cmd_t request = {
            .zcl_basic_cmd = basic, .address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT,
            .on_off_cmd_id = command.value ? ESP_ZB_ZCL_CMD_ON_OFF_ON_ID : ESP_ZB_ZCL_CMD_ON_OFF_OFF_ID
        };
        tsn = esp_zb_zcl_on_off_cmd_req(&request);
        break;
    }
    case LH_LEVEL: {
        if (w->profile == PROFILE_OUTLET || command.value < 1 || command.value > 254) return false;
        esp_zb_zcl_move_to_level_cmd_t request = {
            .zcl_basic_cmd = basic, .address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT,
            .level = (uint8_t)command.value, .transition_time = transition_ds,
        };
        tsn = options.preserve_power ? esp_zb_zcl_level_move_to_level_cmd_req(&request)
                                     : esp_zb_zcl_level_move_to_level_with_onoff_cmd_req(&request);
        break;
    }
    case LH_TEMPERATURE: {
        if ((w->profile != PROFILE_WHITE && w->profile != PROFILE_RGB) ||
            !w->min || command.value < w->min || command.value > w->max) return false;
        esp_zb_zcl_color_move_to_color_temperature_cmd_t request = {
            .zcl_basic_cmd = basic, .address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT,
            .color_temperature = command.value, .transition_time = transition_ds,
        };
        tsn = esp_zb_zcl_color_move_to_color_temperature_cmd_req(&request);
        break;
    }
    case LH_RGB: {
        uint16_t x, y;
        if (w->profile != PROFILE_RGB) return false;
        if (options.exact_xy) {
            // Matter supplies exact XY values. Even when equal, send once and
            // require a new observation before confirming this bridge ticket.
            x=options.x;
            y=options.y;
        } else {
            if (!rgb_to_xy(command.rgb, &x, &y)) return false;
            if (w->color_mode == COLOR_MODE_XY && w->x == x && w->y == y) return true;
        }
        esp_zb_zcl_color_move_to_color_cmd_t request = {
            .zcl_basic_cmd = basic, .address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT,
            .color_x = x, .color_y = y, .transition_time = transition_ds,
        };
        tsn = esp_zb_zcl_color_move_to_color_cmd_req(&request);
        w->expected_x = x;
        w->expected_y = y;
        break;
    }
    default:
        return false;
    }
    w->confirm = true;
    w->expected = command;
    w->due = millis() + SETTLE_MS;
    if (transition_ds>2) w->due+=(transition_ds-2)*100u;
    ESP_LOGI(TAG, "Rust command queued: kind=%u value=%u tsn=%u", command.kind, command.value, tsn);
    return true;
}

// Only called from the Zigbee task with a complete, fresh observation.
// Coalesce successive same-direction dim reports while preserving original
// gesture timestamps. Power/direction changes are serialized by readback.
static void drain(watch_t *w, uint64_t now)
{
    if (!(route_mask & (1u << (w-watches))) || !w->length) return;
    if (!w->baseline || now-w->fresh_at>MAX_AGE_MS ||
        now < w->queue[w->head].received || now-w->queue[w->head].received>WHEEL_MAX_AGE_MS) {
        clear_route();
        return;
    }
    uint16_t first=w->queue[w->head].endpoint;
    while (w->length) {
        input_t event=w->queue[w->head];
        if (w->emitted && (event.endpoint!=first || first%3==0)) break;
        w->head=(w->head+1)%QUEUE_CAPACITY;
        --w->length;
        lh_engine_event_at(w->engine,1,event.endpoint,event.kind,event.number,event.count,
                           event.received,now,capture,w);
    }
}

static void complete_observation(watch_t *w)
{
    uint64_t now = millis();
    if (now - w->cycle_started > MAX_AGE_MS) {
        reset_observation(w,CYCLE_AGE,"Observation too old");
        return;
    }
    w->phase = PHASE_IDLE;
    w->waiting = false;
    w->due = now + POLL_MS;
    if (w->confirm) {
        bool matched = false;
        switch (w->expected.kind) {
        case LH_POWER: matched = w->on == (w->expected.value != 0); break;
        case LH_LEVEL: matched = w->on && w->level == w->expected.value; break;
        case LH_TEMPERATURE:
            matched = (w->bridge_status != LH_WRITE_PENDING || w->on) &&
                w->mired == w->expected.value &&
                (w->profile == PROFILE_WHITE || w->color_mode == COLOR_MODE_CT);
            break;
        case LH_RGB:
            matched = (w->bridge_status != LH_WRITE_PENDING || w->on) &&
                w->color_mode == COLOR_MODE_XY && w->x == w->expected_x && w->y == w->expected_y;
            break;
        }
        w->confirm = false;
        if (!matched) {
            reset_observation(w,CYCLE_MISMATCH,"Command readback differs");
            return;
        }
        if (w->bridge_status == LH_WRITE_PENDING) w->bridge_status = LH_WRITE_CONFIRMED;
        ESP_LOGI(TAG, "Command readback confirmed");
    }

    record_cycle(w, CYCLE_OK);
    w->fresh_at = now;
    w->baseline = true;
    w->emitted = false;
    if (w->managed) return; // the unified Rust dispatcher owns the rules
    if (w->profile == PROFILE_RGB)
        lh_engine_observe_sunset(w->engine, 0, w->on, w->level, w->mired,
                                 w->min, w->max, now, capture, w);
    else
        lh_engine_observe_white(w->engine, 0, w->on, w->level, w->mired,
                                w->min, w->max, now, capture, w);
    // If the Rust observation generated a color command, defer a queued synthetic
    // wheel input until its readback is verified, rather than issuing two writes.
    if (!w->emitted && w->wheel) {
        uint16_t endpoint = w->wheel;
        w->wheel = 0;
        lh_engine_event(w->engine, 0, endpoint, 6, ++w->number, 1, now, capture, w);
    }
    if (!w->emitted) drain(w,now);
    if (w->emitted && !dispatch(w,w->command,(dispatch_options_t){.transition_ds=2})) reset_observation(w,CYCLE_DISPATCH,"Could not dispatch command");
}

static void send_read(watch_t *w)
{
    static uint16_t power_attrs[] = {ESP_ZB_ZCL_ATTR_ON_OFF_ON_OFF_ID};
    static uint16_t level_attrs[] = {ESP_ZB_ZCL_ATTR_LEVEL_CONTROL_CURRENT_LEVEL_ID};
    static uint16_t color_attrs[] = {
        ESP_ZB_ZCL_ATTR_COLOR_CONTROL_COLOR_TEMPERATURE_ID,
        ESP_ZB_ZCL_ATTR_COLOR_CONTROL_COLOR_TEMP_PHYSICAL_MIN_MIREDS_ID,
        ESP_ZB_ZCL_ATTR_COLOR_CONTROL_COLOR_TEMP_PHYSICAL_MAX_MIREDS_ID,
    };
    static uint16_t rgb_attrs[] = {
        ESP_ZB_ZCL_ATTR_COLOR_CONTROL_COLOR_MODE_ID,
        ESP_ZB_ZCL_ATTR_COLOR_CONTROL_COLOR_CAPABILITIES_ID,
        ESP_ZB_ZCL_ATTR_COLOR_CONTROL_CURRENT_X_ID,
        ESP_ZB_ZCL_ATTR_COLOR_CONTROL_CURRENT_Y_ID,
        ESP_ZB_ZCL_ATTR_COLOR_CONTROL_COLOR_TEMPERATURE_ID,
        ESP_ZB_ZCL_ATTR_COLOR_CONTROL_COLOR_TEMP_PHYSICAL_MIN_MIREDS_ID,
        ESP_ZB_ZCL_ATTR_COLOR_CONTROL_COLOR_TEMP_PHYSICAL_MAX_MIREDS_ID,
    };
    uint16_t address;
    if (!resolve(w,&address)) {
        reset_observation(w,CYCLE_ADDRESS,"IEEE address not currently resolved");
        return;
    }
    esp_zb_zcl_read_attr_cmd_t req = {0};
    req.zcl_basic_cmd.dst_addr_u.addr_short = address;
    req.zcl_basic_cmd.dst_endpoint = w->endpoint;
    req.zcl_basic_cmd.src_endpoint = LH_ZIGBEE_ENDPOINT;
    req.address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
    switch (w->phase) {
    case PHASE_POWER:
        req.clusterID = ESP_ZB_ZCL_CLUSTER_ID_ON_OFF;
        req.attr_number = 1;
        req.attr_field = power_attrs;
        break;
    case PHASE_LEVEL:
        req.clusterID = ESP_ZB_ZCL_CLUSTER_ID_LEVEL_CONTROL;
        req.attr_number = 1;
        req.attr_field = level_attrs;
        break;
    case PHASE_COLOR:
        req.clusterID = ESP_ZB_ZCL_CLUSTER_ID_COLOR_CONTROL;
        if (w->profile == PROFILE_RGB) {
            req.attr_number = sizeof(rgb_attrs) / sizeof(rgb_attrs[0]);
            req.attr_field = rgb_attrs;
        } else {
            req.attr_number = sizeof(color_attrs) / sizeof(color_attrs[0]);
            req.attr_field = color_attrs;
        }
        break;
    default:
        return;
    }
    w->source = address;
    w->transaction = esp_zb_zcl_read_attr_cmd_req(&req);
    w->waiting = true;
    w->deadline = millis() + TIMEOUT_MS;
}

static void tick(uint8_t index)
{
    if (index >= WATCH_COUNT) return;
    watch_t *w=&watches[index];
    if (!w->network_ready || !w->active) {
        if (w->engine) {
            lh_engine_free(w->engine);
            w->engine = NULL;
        }
        w->scheduled = false;
        return;
    }
    uint64_t now = millis();
    if (w->reconfigure) {
        if (w->engine) lh_engine_free(w->engine);
        w->engine = w->managed ? NULL : lh_engine_new(MAX_AGE_MS);
        w->reconfigure = false;
        bool outlet = w->profile == PROFILE_OUTLET;
        if (!w->managed && (!w->engine || !lh_engine_lamp(w->engine, 0, true, outlet) ||
            !lh_engine_wheel(w->engine, 0, outlet ? 0 : 1, 1, 0, 0, 0, 0))) {
            w->active = false;
            ESP_LOGE(TAG, "Could not initialize Rust dispatcher");
        }
        w->baseline = false;
        w->confirm = false;
        w->waiting = false;
        w->phase = PHASE_IDLE;
        w->wheel = 0;
        w->due = now;
    }
    if (w->active) {
        if (w->length && now-w->queue[w->head].received>WHEEL_MAX_AGE_MS) clear_route();
        if (!w->waiting && !w->confirm && w->phase==PHASE_IDLE && w->length) {
            w->emitted=false;
            drain(w,now);
            if (w->emitted && !dispatch(w,w->command,(dispatch_options_t){.transition_ds=2})) reset_observation(w,CYCLE_DISPATCH,"Could not dispatch routed command");
        }
        if (w->waiting && now >= w->deadline) {
            // Retry just the missing attribute read once per periodic cycle.
            // Never replay a command, extend freshness or retry write readback.
            if (w->managed && !w->probe && !w->confirm && !w->retried &&
                now-w->cycle_started < MAX_AGE_MS-TIMEOUT_MS) {
                w->retried = true;
                w->waiting = false; // send_read resolves identity and issues a new TSN below
            } else {
                reset_observation(w,CYCLE_TIMEOUT,"Read timeout");
            }
        }
        if (!w->waiting && w->phase == PHASE_IDLE && now >= w->due) {
            w->retried = false;
            w->cycle_started = now;
            w->level = 0;
            w->mired = w->min = w->max = 0;
            w->phase = PHASE_POWER;
        }
        if (!w->waiting && w->phase != PHASE_IDLE) send_read(w);
    }
    esp_zb_scheduler_alarm(tick, index, TICK_MS);
}

void lh_watch_network_ready(bool ready)
{
    if (!ready) clear_route();
    for (unsigned i=0; i<WATCH_COUNT; ++i) {
        watch_t *w=&watches[i];
        w->network_ready=ready;
        if (!ready) {
            fail_pending_bridge(w);
            w->active=false;
            w->waiting=false;
        }
    }
}

bool lh_watch_configure_at(unsigned position, uint16_t short_address, uint8_t endpoint, const char *profile)
{
    if (position<1 || position>BENCH_COUNT || route_mask) return false;
    for (unsigned i=0;i<WATCH_COUNT;i++) if (watches[i].active && watches[i].managed) return false;
    unsigned index=position-1;
    watch_t *w=&watches[index];
    esp_zb_ieee_addr_t ieee;
    if (!w->network_ready || esp_zb_ieee_address_by_short(short_address, ieee) != ESP_OK) return false;
    // Never allow two lanes to write to the same endpoint.
    for (unsigned i=0;i<WATCH_COUNT;++i)
        if (i!=index && watches[i].active && watches[i].endpoint==endpoint &&
            !memcmp(watches[i].ieee,ieee,sizeof(ieee))) return false;
    profile_t selected;
    if (strcmp(profile, "white") == 0) selected = PROFILE_WHITE;
    else if (strcmp(profile, "rgb") == 0) selected = PROFILE_RGB;
    else if (strcmp(profile, "level") == 0) selected = PROFILE_LEVEL;
    else if (strcmp(profile, "outlet") == 0) selected = PROFILE_OUTLET;
    else return false;
    memcpy(w->ieee, ieee, sizeof(ieee));
    w->endpoint = endpoint;
    w->profile = selected;
    w->managed=false;w->probe=false;
    w->bridge_ticket=0;w->bridge_status=LH_WRITE_UNKNOWN;
    w->queue=bench_queues[index];
    w->active = true;
    w->reconfigure = true;
    w->waiting = false;
    w->baseline = false;
    w->wheel = 0;
    w->head=w->length=0;
    if (!w->scheduled) {
        w->scheduled = true;
        esp_zb_scheduler_alarm(tick, index, TICK_MS);
    }
    return true;
}
bool lh_watch_configure(uint16_t address,uint8_t endpoint,const char *profile)
{
    return lh_watch_configure_at(1,address,endpoint,profile);
}

void lh_watch_stop(void)
{
    clear_route();
    for (unsigned i=0;i<WATCH_COUNT;++i) {
        fail_pending_bridge(&watches[i]);
        watches[i].active=false;
        watches[i].waiting=false;
        watches[i].wheel=0;
    }
}

bool lh_watch_active(void) {
    for (unsigned i=0;i<WATCH_COUNT;++i) if (watches[i].active) return true;
    return false;
}

bool lh_watch_wheel(uint16_t endpoint)
{
    if (endpoint<1 || endpoint>9 || route_mask) return false;
    watch_t *w=&watches[(endpoint-1)/3];
    if (!w->active || w->managed || !w->baseline || w->reconfigure || w->wheel ||
        w->confirm || millis()-w->fresh_at>MAX_AGE_MS ||
        (w->profile==PROFILE_OUTLET && endpoint%3!=0)) return false;
    // Synthetic input uses wheel source zero, whose configured position is 1.
    w->wheel=(endpoint-1)%3+1;
    return true;
}

bool lh_watch_route_begin(uint8_t mask)
{
    if (!mask || mask>7 || route_mask) return false;
    uint64_t now=millis();
    for (unsigned i=0;i<WATCH_COUNT;++i) {
        if (!(mask & (1u<<i))) continue;
        watch_t *w=&watches[i];
        if (!w->active || w->managed || !w->baseline || w->reconfigure || w->confirm || w->wheel ||
            now-w->fresh_at>MAX_AGE_MS || !w->engine) return false;
    }
    for (unsigned i=0;i<WATCH_COUNT;++i) {
        if (!(mask & (1u<<i))) continue;
        watch_t *w=&watches[i];
        uint16_t dim[3]={0},power[3]={0};
        dim[i]=w->profile==PROFILE_OUTLET?0:1;
        power[i]=1;
        if (!lh_engine_wheel(w->engine,1,dim[0],power[0],dim[1],power[1],dim[2],power[2])) {
            clear_route();
            return false;
        }
        w->head=w->length=0;
        w->seen_number=false;
    }
    route_mask=mask;
    return true;
}
bool lh_watch_route_alive(uint8_t mask) { return route_mask==mask && mask!=0; }
void lh_watch_route_end(void) { clear_route(); }

bool lh_watch_route_event(uint16_t endpoint,uint8_t kind,uint64_t number,uint8_t count,uint64_t received)
{
    if (!route_mask) return false;
    if (endpoint<1 || endpoint>9 || (kind!=1 && kind!=5 && kind!=6) || (kind!=1 && count==0)) return true;
    unsigned index=(endpoint-1)/3;
    if (!(route_mask & (1u<<index))) return true;
    watch_t *w=&watches[index];
    if (w->profile==PROFILE_OUTLET && endpoint%3!=0) return true;
    if (w->seen_number && number<=w->last_number) return true;
    uint64_t now=millis();
    if (!w->active || !w->baseline || now-w->fresh_at>MAX_AGE_MS ||
        now<received || now-received>WHEEL_MAX_AGE_MS || w->length==QUEUE_CAPACITY) {
        clear_route();
        return false;
    }
    w->seen_number=true;
    w->last_number=number;
    w->queue[(w->head+w->length)%QUEUE_CAPACITY]=(input_t){endpoint,kind,count,number,received};
    ++w->length;
    return true;
}

void lh_watch_status(void)
{
    for (unsigned i=0;i<WATCH_COUNT;++i) {
        watch_t *w=&watches[i];
        printf("position=%u watch=%u baseline=%u phase=%u awaiting_readback=%u queued_wheel=%u route=%u queued=%u\n",
            i+1,w->active,w->baseline,w->phase,w->confirm,w->wheel,
            !!(route_mask & (1u<<i)),w->length);
    }
}

static bool value(const esp_zb_zcl_cmd_read_attr_resp_message_t *response, uint16_t attr,
                  esp_zb_zcl_attr_type_t type, void *out, size_t size)
{
    for (const esp_zb_zcl_read_attr_resp_variable_t *v = response->variables; v; v = v->next) {
        if (v->attribute.id == attr && v->status == ESP_ZB_ZCL_STATUS_SUCCESS &&
            v->attribute.data.type == type && v->attribute.data.size == size &&
            v->attribute.data.value) {
            // SDK attribute values may not satisfy natural alignment.
            memcpy(out, v->attribute.data.value, size);
            return true;
        }
    }
    return false;
}

static bool temperature_bounds(watch_t *w, const esp_zb_zcl_cmd_read_attr_resp_message_t *response)
{
    return value(response, ESP_ZB_ZCL_ATTR_COLOR_CONTROL_COLOR_TEMP_PHYSICAL_MIN_MIREDS_ID,
                 ESP_ZB_ZCL_ATTR_TYPE_U16, &w->min, 2) &&
        value(response, ESP_ZB_ZCL_ATTR_COLOR_CONTROL_COLOR_TEMP_PHYSICAL_MAX_MIREDS_ID,
              ESP_ZB_ZCL_ATTR_TYPE_U16, &w->max, 2) &&
        w->min && w->min <= w->max && w->max <= 65279;
}

static bool temperature_reading(watch_t *w, const esp_zb_zcl_cmd_read_attr_resp_message_t *response)
{
    return value(response, ESP_ZB_ZCL_ATTR_COLOR_CONTROL_COLOR_TEMPERATURE_ID,
                 ESP_ZB_ZCL_ATTR_TYPE_U16, &w->mired, 2) &&
        w->mired >= w->min && w->mired <= w->max;
}

static bool rgb_reading(watch_t *w, const esp_zb_zcl_cmd_read_attr_resp_message_t *response)
{
    uint16_t caps;
    if (!value(response, ESP_ZB_ZCL_ATTR_COLOR_CONTROL_COLOR_CAPABILITIES_ID,
               ESP_ZB_ZCL_ATTR_TYPE_16BITMAP, &caps, 2) || !(caps & COLOR_CAP_XY) ||
        !value(response, ESP_ZB_ZCL_ATTR_COLOR_CONTROL_COLOR_MODE_ID,
               ESP_ZB_ZCL_ATTR_TYPE_8BIT_ENUM, &w->color_mode, 1) ||
        w->color_mode > COLOR_MODE_CT ||
        !value(response, ESP_ZB_ZCL_ATTR_COLOR_CONTROL_CURRENT_X_ID,
               ESP_ZB_ZCL_ATTR_TYPE_U16, &w->x, 2) ||
        !value(response, ESP_ZB_ZCL_ATTR_COLOR_CONTROL_CURRENT_Y_ID,
               ESP_ZB_ZCL_ATTR_TYPE_U16, &w->y, 2) ||
        w->x > 65279 || w->y > 65279 || (uint32_t)w->x + w->y > 65536 ||
        (w->color_mode == COLOR_MODE_XY && !(w->x || w->y))) return false;
    if (caps & COLOR_CAP_CT) {
        if (!temperature_bounds(w, response)) return false;
    }
    if (w->color_mode == COLOR_MODE_CT)
        return (caps & COLOR_CAP_CT) && temperature_reading(w, response);
    // The Rust controller uses zero to indicate that CT is not the active mode.
    return true;
}

static void read_response(watch_t *w,const esp_zb_zcl_cmd_read_attr_resp_message_t *response)
{
    if (!w->active || w->reconfigure || !w->waiting ||
        response->info.header.tsn != w->transaction ||
        response->info.src_endpoint != w->endpoint ||
        response->info.dst_endpoint != LH_ZIGBEE_ENDPOINT ||
        response->info.src_address.addr_type != ESP_ZB_ZCL_ADDR_TYPE_SHORT ||
        response->info.src_address.u.short_addr != w->source) return;

    uint16_t address;
    if (!resolve(w,&address) || address != w->source || millis() >= w->deadline) {
        reset_observation(w,CYCLE_STALE,"Stale response or changed address");
        return;
    }
    const uint16_t cluster = response->info.cluster;
    if ((w->phase == PHASE_POWER && cluster != ESP_ZB_ZCL_CLUSTER_ID_ON_OFF) ||
        (w->phase == PHASE_LEVEL && cluster != ESP_ZB_ZCL_CLUSTER_ID_LEVEL_CONTROL) ||
        (w->phase == PHASE_COLOR && cluster != ESP_ZB_ZCL_CLUSTER_ID_COLOR_CONTROL)) return;

    w->waiting = false;
    if (response->info.status != ESP_ZB_ZCL_STATUS_SUCCESS) {
        reset_observation(w,CYCLE_STATUS,"Read response failed");
        return;
    }
    switch (w->phase) {
    case PHASE_POWER: {
        uint8_t on;
        if (!value(response, ESP_ZB_ZCL_ATTR_ON_OFF_ON_OFF_ID, ESP_ZB_ZCL_ATTR_TYPE_BOOL, &on, 1) || on > 1) break;
        w->on = on != 0;
        if (w->profile == PROFILE_OUTLET) complete_observation(w);
        else w->phase = PHASE_LEVEL;
        return;
    }
    case PHASE_LEVEL:
        if (!value(response, ESP_ZB_ZCL_ATTR_LEVEL_CONTROL_CURRENT_LEVEL_ID, ESP_ZB_ZCL_ATTR_TYPE_U8, &w->level, 1) || w->level == 255) break;
        if (w->profile == PROFILE_LEVEL) complete_observation(w);
        else w->phase = PHASE_COLOR;
        return;
    case PHASE_COLOR:
        if (w->profile == PROFILE_RGB) {
            if (!rgb_reading(w, response)) break;
        } else if (!temperature_bounds(w, response) || !temperature_reading(w, response)) break;
        complete_observation(w);
        return;
    default:
        return;
    }
    reset_observation(w,CYCLE_ATTRIBUTE,"Missing or invalid attribute");
}

void lh_watch_read_response(const esp_zb_zcl_cmd_read_attr_resp_message_t *response)
{
    for (unsigned i=0;i<WATCH_COUNT;++i) read_response(&watches[i],response);
}


// Generalized lanes: the persistent topology selects stable IEEE identities;
// the Matter task only observes complete readbacks and supplies Rust commands.
bool lh_watch_managed_configure(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,uint8_t profile)
{
    if(slot>=WATCH_COUNT || !endpoint || endpoint>240 || profile<1 || profile>4 || route_mask) return false;
    watch_t *w=&watches[slot];
    static const profile_t profiles[]={PROFILE_WHITE,PROFILE_LEVEL,PROFILE_OUTLET,PROFILE_RGB};
    profile_t selected=profiles[profile-1];
    if(!w->network_ready) return false;
    if(w->active) return w->managed && !w->probe && w->profile==selected && w->endpoint==endpoint && !memcmp(w->ieee,ieee,8);
    for(unsigned i=0;i<WATCH_COUNT;i++){
        if(watches[i].active && (!watches[i].managed || watches[i].probe ||
            (i!=slot && watches[i].endpoint==endpoint && !memcmp(watches[i].ieee,ieee,8))))return false;
    }
    memcpy(w->ieee,ieee,8);
    w->endpoint=endpoint;
    w->profile=selected;
    w->report_due = 0;
    w->completed = w->failed = w->last_error = w->failed_phase = 0;
    w->probe=false;w->managed=true;w->active=true;w->reconfigure=true;
    w->bridge_ticket=0;w->bridge_status=LH_WRITE_UNKNOWN;
    w->baseline=false;w->waiting=false;w->confirm=false;w->wheel=0;w->length=0;
    w->queue=NULL;
    if(!w->scheduled){w->scheduled=true;esp_zb_scheduler_alarm(tick,slot,TICK_MS);}
    return true;
}
bool lh_watch_managed_snapshot(unsigned slot,lh_managed_reading_t *out)
{
    if(slot>=WATCH_COUNT || !out) return false;
    watch_t *w=&watches[slot];
    if(!w->active || !w->managed || !w->network_ready) return false;
    bool valid=w->baseline && millis()-w->fresh_at<=MAX_AGE_MS;
    bool busy=w->waiting||w->confirm||w->reconfigure||w->phase!=PHASE_IDLE;
    *out=(lh_managed_reading_t){.stamp=w->fresh_at,.mired=w->mired,.min=w->min,.max=w->max,
        .on=w->on,.level=w->level,.valid=valid,.busy=busy};
    return true;
}
bool lh_watch_managed_matches(unsigned slot,const uint8_t ieee[8],uint8_t endpoint)
{
    if (slot>=WATCH_COUNT || !ieee) return false;
    const watch_t *w=&watches[slot];
    return w->active && w->managed && !w->probe && w->network_ready &&
           w->endpoint==endpoint && memcmp(w->ieee,ieee,8)==0;
}
bool lh_watch_managed_bridge_snapshot(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,
                                      lh_managed_reading_t *out)
{
    if (!lh_watch_managed_matches(slot,ieee,endpoint) || !lh_watch_managed_snapshot(slot,out)) return false;
    if (out->valid && !out->busy) {
        watch_t *w=&watches[slot];
        uint16_t address;
        out->valid=resolve(w,&address) && address==w->source;
    }
    return true;
}
static bool managed_send(unsigned slot,uint64_t stamp,lh_command_t command,dispatch_options_t options)
{
    if(slot>=WATCH_COUNT)return false;
    watch_t *w=&watches[slot];
    if(!w->active || !w->managed || w->probe || !w->baseline || w->confirm || w->waiting ||
       w->phase!=PHASE_IDLE || w->fresh_at!=stamp || millis()-stamp>MAX_AGE_MS) return false;
    if(!dispatch(w,command,options)){reset_observation(w,CYCLE_DISPATCH,"Managed write rejected");return false;}
    return true;
}
bool lh_watch_managed_send(unsigned slot,uint64_t stamp,lh_command_t command)
{
    return managed_send(slot,stamp,command,(dispatch_options_t){.transition_ds=2});
}
bool lh_watch_managed_dimmable(unsigned slot)
{
    if (slot>=WATCH_COUNT) return false;
    const watch_t *w=&watches[slot];
    return w->active && w->network_ready && w->managed && !w->probe &&
           (w->profile==PROFILE_LEVEL || w->profile==PROFILE_WHITE || w->profile==PROFILE_RGB);
}

bool lh_watch_managed_white(unsigned slot)
{
    if (slot>=WATCH_COUNT) return false;
    const watch_t *w=&watches[slot];
    return w->active && w->network_ready && w->managed && !w->probe && w->profile==PROFILE_WHITE;
}

// A single ticket slot per lamp keeps all bridge writes mutually exclusive.
// Recheck the observed binding under the SDK lock even for direct watch callers.
static uint64_t bridge_begin(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,
                             uint64_t stamp,lh_command_t command,dispatch_options_t options)
{
    lh_managed_reading_t reading;
    if (!lh_watch_managed_bridge_snapshot(slot,ieee,endpoint,&reading) ||
        !reading.valid || reading.busy || reading.stamp!=stamp ||
        (options.preserve_power && !reading.on) ||
        !managed_send(slot,stamp,command,options)) return 0;
    watch_t *w=&watches[slot];
    if (++last_bridge_ticket == 0) ++last_bridge_ticket;
    w->bridge_ticket=last_bridge_ticket;
    // RGB temperature and XY commands share one ticket namespace. A
    // white-only endpoint must never recognize the RGB temperature ticket.
    w->bridge_kind=(w->profile==PROFILE_RGB && command.kind==LH_TEMPERATURE) ? LH_RGB : command.kind;
    w->bridge_status=LH_WRITE_PENDING;
    return w->bridge_ticket;
}

static uint8_t bridge_status(unsigned slot,uint64_t ticket,uint8_t kind)
{
    if (slot>=WATCH_COUNT || !ticket || watches[slot].bridge_ticket!=ticket ||
        watches[slot].bridge_kind!=kind) return LH_WRITE_UNKNOWN;
    return watches[slot].bridge_status;
}

uint64_t lh_watch_managed_power_begin(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,
                                     uint64_t stamp,bool on)
{
    return bridge_begin(slot,ieee,endpoint,stamp,(lh_command_t){.kind=LH_POWER,.value=on},
                        (dispatch_options_t){.transition_ds=2});
}
uint8_t lh_watch_managed_power_status(unsigned slot,uint64_t ticket)
{
    return bridge_status(slot,ticket,LH_POWER);
}
uint64_t lh_watch_managed_level_begin(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,
                                     uint64_t stamp,uint8_t level,uint16_t transition_ds,bool with_on_off)
{
    if (!lh_watch_managed_dimmable(slot) || transition_ds>10 || level<1 || level>254) return 0;
    return bridge_begin(slot,ieee,endpoint,stamp,(lh_command_t){.kind=LH_LEVEL,.value=level},
                        (dispatch_options_t){.transition_ds=transition_ds,.preserve_power=!with_on_off});
}
uint8_t lh_watch_managed_level_status(unsigned slot,uint64_t ticket)
{
    return bridge_status(slot,ticket,LH_LEVEL);
}
uint64_t lh_watch_managed_white_begin(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,
                                     uint64_t stamp,uint16_t mired,uint16_t transition_ds)
{
    if (!lh_watch_managed_white(slot) || transition_ds>10) return 0;
    const watch_t *w=&watches[slot];
    // Reject invalid requests before dispatch so the current baseline stays valid.
    if (!w->on || !w->min || mired<w->min || mired>w->max) return 0;
    return bridge_begin(slot,ieee,endpoint,stamp,(lh_command_t){.kind=LH_TEMPERATURE,.value=mired},
                        (dispatch_options_t){.transition_ds=transition_ds});
}
uint8_t lh_watch_managed_white_status(unsigned slot,uint64_t ticket)
{
    return bridge_status(slot,ticket,LH_TEMPERATURE);
}
bool lh_watch_managed_rgb_snapshot(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,
                                   lh_rgb_reading_t *out)
{
    lh_managed_reading_t reading;
    if (!out || !lh_watch_managed_bridge_snapshot(slot,ieee,endpoint,&reading) ||
        !reading.valid || reading.busy) return false;
    const watch_t *w=&watches[slot];
    if (w->profile!=PROFILE_RGB ||
        (w->color_mode!=COLOR_MODE_XY && w->color_mode!=COLOR_MODE_CT)) return false;
    *out=(lh_rgb_reading_t){.x=w->x,.y=w->y,.mode=w->color_mode,.reading=reading};
    return true;
}

uint64_t lh_watch_managed_rgb_begin(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,
                                   uint64_t stamp,uint8_t mode,uint16_t first,uint16_t second,
                                   uint16_t transition_ds)
{
    lh_rgb_reading_t source;
    if (transition_ds>10 || !lh_watch_managed_rgb_snapshot(slot,ieee,endpoint,&source) ||
        source.reading.stamp!=stamp || !source.reading.on) return 0;
    if (mode==COLOR_MODE_XY && valid_xy(first,second)) {
        return bridge_begin(slot,ieee,endpoint,stamp,(lh_command_t){.kind=LH_RGB},
                            (dispatch_options_t){.transition_ds=transition_ds,.exact_xy=true,.x=first,.y=second});
    }
    if (mode==COLOR_MODE_CT && !second && source.reading.min &&
        first>=source.reading.min && first<=source.reading.max) {
        return bridge_begin(slot,ieee,endpoint,stamp,
                            (lh_command_t){.kind=LH_TEMPERATURE,.value=first},
                            (dispatch_options_t){.transition_ds=transition_ds});
    }
    return 0;
}

uint8_t lh_watch_managed_rgb_status(unsigned slot,uint64_t ticket)
{
    return bridge_status(slot,ticket,LH_RGB);
}

void lh_watch_managed_stop(void)
{
    for(unsigned i=0;i<WATCH_COUNT;i++) if(watches[i].managed){
        fail_pending_bridge(&watches[i]);
        watches[i].active=false;watches[i].waiting=false;watches[i].baseline=false;
    }
}

// One temporary read-only lane, using exactly the same identity, transaction
// and complete-attribute validation as managed routing. It is not a bound
// topology slot and cannot be adopted by a managed writer while active.
#define PROBE_SLOT (WATCH_COUNT-1)
bool lh_watch_probe_begin(const uint8_t ieee[8],uint8_t endpoint,uint8_t profile){
    if(!ieee||lh_watch_active()||!lh_watch_managed_configure(PROBE_SLOT,ieee,endpoint,profile))return false;
    watches[PROBE_SLOT].probe=true;
    return true;
}
bool lh_watch_probe_snapshot(lh_managed_reading_t *out){
    return watches[PROBE_SLOT].probe&&lh_watch_managed_snapshot(PROBE_SLOT,out);
}
void lh_watch_probe_end(void){
    watch_t *w=&watches[PROBE_SLOT];
    if(w->probe){w->active=false;w->waiting=false;w->baseline=false;w->probe=false;}
}
