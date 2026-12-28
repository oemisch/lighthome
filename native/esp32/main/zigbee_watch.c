// Three explicitly selected bench position lanes. Transport-only state: actual device
// behavior and color curves remain in the shared Rust controller.
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "rules.h"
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

typedef enum { PROFILE_OUTLET, PROFILE_LEVEL, PROFILE_WHITE } profile_t;
typedef enum { PHASE_IDLE, PHASE_POWER, PHASE_LEVEL, PHASE_COLOR } phase_t;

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
    bool waiting;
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
    uint64_t deadline, due, cycle_started, fresh_at, number;
    uint16_t wheel;
    lh_command_t expected, command;
    lh_engine_t *engine;
    input_t *queue;
    unsigned head, length;
    uint64_t last_number;
    bool seen_number;
} watch_t;
static watch_t watches[WATCH_COUNT];
static input_t bench_queues[BENCH_COUNT][QUEUE_CAPACITY];
static uint8_t route_mask;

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

static void reset_observation(watch_t *w, const char *reason)
{
    ESP_LOGW(TAG, "%s; requiring fresh baseline", reason);
    if (route_mask & (1u << (w-watches))) clear_route();
    if (w->engine) lh_engine_disconnect(w->engine, 0);
    w->waiting = false;
    w->baseline = false;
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

// Call only after returning from Rust; no synchronous reentry into its context.
static bool dispatch(watch_t *w, lh_command_t command)
{
    uint16_t address;
    if (!w->active || w->probe || !w->network_ready || !resolve(w,&address)) return false;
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
        if (w->profile == PROFILE_OUTLET || command.value < 2 || command.value > 254) return false;
        esp_zb_zcl_move_to_level_cmd_t request = {
            .zcl_basic_cmd = basic, .address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT,
            .level = (uint8_t)command.value, .transition_time = 2,
        };
        tsn = esp_zb_zcl_level_move_to_level_with_onoff_cmd_req(&request);
        break;
    }
    case LH_TEMPERATURE: {
        if (w->profile != PROFILE_WHITE || command.value < w->min || command.value > w->max) return false;
        esp_zb_zcl_color_move_to_color_temperature_cmd_t request = {
            .zcl_basic_cmd = basic, .address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT,
            .color_temperature = command.value, .transition_time = 2,
        };
        tsn = esp_zb_zcl_color_move_to_color_temperature_cmd_req(&request);
        break;
    }
    default:
        return false;
    }
    w->confirm = true;
    w->expected = command;
    w->due = millis() + SETTLE_MS;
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
        reset_observation(w,"Observation too old");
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
        case LH_TEMPERATURE: matched = w->mired == w->expected.value; break;
        }
        w->confirm = false;
        if (!matched) {
            reset_observation(w,"Command readback differs");
            return;
        }
        ESP_LOGI(TAG, "Command readback confirmed");
    }

    w->fresh_at = now;
    w->baseline = true;
    w->emitted = false;
    if (w->managed) return; // the unified Rust dispatcher owns the rules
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
    if (w->emitted && !dispatch(w,w->command)) reset_observation(w,"Could not dispatch command");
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
    uint16_t address;
    if (!resolve(w,&address)) {
        reset_observation(w,"IEEE address not currently resolved");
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
        req.attr_number = 3;
        req.attr_field = color_attrs;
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
            if (w->emitted && !dispatch(w,w->command)) reset_observation(w,"Could not dispatch routed command");
        }
        if (w->waiting && now >= w->deadline) {
            reset_observation(w,"Read timeout");
        }
        if (!w->waiting && w->phase == PHASE_IDLE && now >= w->due) {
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
        if (!ready) { w->active=false; w->waiting=false; }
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
    else if (strcmp(profile, "level") == 0) selected = PROFILE_LEVEL;
    else if (strcmp(profile, "outlet") == 0) selected = PROFILE_OUTLET;
    else return false;
    memcpy(w->ieee, ieee, sizeof(ieee));
    w->endpoint = endpoint;
    w->profile = selected;
    w->managed=false;w->probe=false;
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
        reset_observation(w,"Stale response or changed address");
        return;
    }
    const uint16_t cluster = response->info.cluster;
    if ((w->phase == PHASE_POWER && cluster != ESP_ZB_ZCL_CLUSTER_ID_ON_OFF) ||
        (w->phase == PHASE_LEVEL && cluster != ESP_ZB_ZCL_CLUSTER_ID_LEVEL_CONTROL) ||
        (w->phase == PHASE_COLOR && cluster != ESP_ZB_ZCL_CLUSTER_ID_COLOR_CONTROL)) return;

    w->waiting = false;
    if (response->info.status != ESP_ZB_ZCL_STATUS_SUCCESS) {
        reset_observation(w,"Read response failed");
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
        if (!value(response, ESP_ZB_ZCL_ATTR_COLOR_CONTROL_COLOR_TEMPERATURE_ID, ESP_ZB_ZCL_ATTR_TYPE_U16, &w->mired, 2) ||
            !value(response, ESP_ZB_ZCL_ATTR_COLOR_CONTROL_COLOR_TEMP_PHYSICAL_MIN_MIREDS_ID, ESP_ZB_ZCL_ATTR_TYPE_U16, &w->min, 2) ||
            !value(response, ESP_ZB_ZCL_ATTR_COLOR_CONTROL_COLOR_TEMP_PHYSICAL_MAX_MIREDS_ID, ESP_ZB_ZCL_ATTR_TYPE_U16, &w->max, 2) ||
            !w->min || w->min > w->max || w->max > 65279 ||
            w->mired < w->min || w->mired > w->max) break;
        complete_observation(w);
        return;
    default:
        return;
    }
    reset_observation(w,"Missing or invalid attribute");
}

void lh_watch_read_response(const esp_zb_zcl_cmd_read_attr_resp_message_t *response)
{
    for (unsigned i=0;i<WATCH_COUNT;++i) read_response(&watches[i],response);
}


// Generalized lanes: the persistent topology selects stable IEEE identities;
// the Matter task only observes complete readbacks and supplies Rust commands.
bool lh_watch_managed_configure(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,uint8_t profile)
{
    if(slot>=WATCH_COUNT || !endpoint || endpoint>240 || profile<1 || profile>3 || route_mask) return false;
    watch_t *w=&watches[slot];
    profile_t selected=profile==1?PROFILE_WHITE:profile==2?PROFILE_LEVEL:PROFILE_OUTLET;
    if(!w->network_ready) return false;
    if(w->active) return w->managed && !w->probe && w->profile==selected && w->endpoint==endpoint && !memcmp(w->ieee,ieee,8);
    for(unsigned i=0;i<WATCH_COUNT;i++){
        if(watches[i].active && (!watches[i].managed || watches[i].probe ||
            (i!=slot && watches[i].endpoint==endpoint && !memcmp(watches[i].ieee,ieee,8))))return false;
    }
    memcpy(w->ieee,ieee,8);
    w->endpoint=endpoint;
    w->profile=selected;
    w->probe=false;w->managed=true;w->active=true;w->reconfigure=true;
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
bool lh_watch_managed_send(unsigned slot,uint64_t stamp,lh_command_t command)
{
    if(slot>=WATCH_COUNT)return false;
    watch_t *w=&watches[slot];
    if(!w->active || !w->managed || w->probe || !w->baseline || w->confirm || w->waiting ||
       w->phase!=PHASE_IDLE || w->fresh_at!=stamp || millis()-stamp>MAX_AGE_MS) return false;
    if(!dispatch(w,command)){reset_observation(w,"Managed write rejected");return false;}
    return true;
}
void lh_watch_managed_stop(void)
{
    for(unsigned i=0;i<WATCH_COUNT;i++) if(watches[i].managed){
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
