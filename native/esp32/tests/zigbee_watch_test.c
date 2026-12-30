// Exercise production Zigbee-watch transport state against deterministic mock SDK
// callbacks, linked to the actual no_std Rust rule library.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../main/zigbee_watch.h"
#include "../main/rules.h"
#include "../main/radio_log.h"

static unsigned reports;
static int reported_slot, summary;
void lh_radio_record(lh_radio_event_t event,int slot,int data)
{
    assert(event==LH_ZB_CYCLES);
    ++reports;
    reported_slot=slot;
    summary=data;
}

void *lh_alloc(size_t size, size_t align)
{
    void *result = NULL;
    if (align < sizeof(void *)) align = sizeof(void *);
    return posix_memalign(&result, align, size) == 0 ? result : NULL;
}
void lh_free(void *ptr) { free(ptr); }
_Noreturn void lh_abort(void) { abort(); }
_Noreturn void rust_eh_personality(void) { abort(); }

static uint64_t now;
static void (*alarms[16])(uint8_t);
#define alarm_callback alarms[0]
static uint16_t short_address = 0x1234;
static bool mapped = true;
static const uint8_t ieee[8] = {1,2,3,4,5,6,7,8};
static const uint8_t ieee2[8] = {8,7,6,5,4,3,2,1};
static const uint16_t address2=0x3456;
static bool mapped2;
static uint16_t last_write_address;
static uint16_t last_write_x, last_write_y;
static uint8_t sequence;
static uint8_t last_read_sequence;
static uint16_t last_read_cluster;
static uint16_t last_read_address;
static unsigned reads, writes;
static lh_command_t last_write;

int64_t esp_timer_get_time(void) { return (int64_t)now * 1000; }
void esp_zb_scheduler_alarm(void (*cb)(uint8_t), uint8_t param, uint32_t time)
{
    assert(param < 16 && time == 100);
    alarms[param] = cb;
}
static void tick_at(unsigned slot,uint64_t advance)
{
    assert(alarms[slot]);
    now += advance;
    void (*cb)(uint8_t)=alarms[slot];
    alarms[slot]=NULL;
    cb(slot);
}
static void tick(uint64_t advance) { tick_at(0,advance); }
uint16_t esp_zb_address_short_by_ieee(esp_zb_ieee_addr_t address)
{
    if (mapped2 && !memcmp(address,ieee2,8)) return address2;
    return mapped && !memcmp(address, ieee, 8) ? short_address : 0xffff;
}
int esp_zb_ieee_address_by_short(uint16_t address, uint8_t *out)
{
    if (mapped2 && address==address2) {memcpy(out,ieee2,8);return ESP_OK;}
    if (!mapped || address != short_address) return -1;
    memcpy(out, ieee, 8);
    return ESP_OK;
}
static void assert_destination(esp_zb_zcl_basic_cmd_t basic, uint8_t mode)
{
    assert(basic.dst_addr_u.addr_short == short_address || (mapped2 && basic.dst_addr_u.addr_short == address2));
    assert(basic.dst_endpoint == 1 && basic.src_endpoint == 1);
    assert(mode == ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT);
}
uint8_t esp_zb_zcl_read_attr_cmd_req(esp_zb_zcl_read_attr_cmd_t *req)
{
    assert_destination(req->zcl_basic_cmd, req->address_mode);
    if (req->clusterID == ESP_ZB_ZCL_CLUSTER_ID_COLOR_CONTROL) {
        assert(req->attr_number == 3 || req->attr_number == 7);
        if (req->attr_number == 7) {
            assert(req->attr_field[0] == ESP_ZB_ZCL_ATTR_COLOR_CONTROL_COLOR_MODE_ID);
            assert(req->attr_field[2] == ESP_ZB_ZCL_ATTR_COLOR_CONTROL_CURRENT_X_ID);
            assert(req->attr_field[3] == ESP_ZB_ZCL_ATTR_COLOR_CONTROL_CURRENT_Y_ID);
        }
    } else assert(req->attr_number == 1);
    last_read_cluster = req->clusterID;
    last_read_address = req->zcl_basic_cmd.dst_addr_u.addr_short;
    reads++;
    return last_read_sequence = ++sequence;
}
uint8_t esp_zb_zcl_on_off_cmd_req(esp_zb_zcl_on_off_cmd_t *req)
{
    assert_destination(req->zcl_basic_cmd, req->address_mode);
    last_write_address=req->zcl_basic_cmd.dst_addr_u.addr_short;
    last_write = (lh_command_t){.kind=LH_POWER, .value=req->on_off_cmd_id};
    writes++;
    return ++sequence;
}
static uint16_t last_level_transition;
static bool last_level_with_on_off;
static uint8_t record_level(esp_zb_zcl_move_to_level_cmd_t *req,bool with_on_off)
{
    last_level_with_on_off=with_on_off;
    assert_destination(req->zcl_basic_cmd, req->address_mode);
    last_write_address=req->zcl_basic_cmd.dst_addr_u.addr_short;
    last_level_transition=req->transition_time;
    last_write = (lh_command_t){.kind=LH_LEVEL, .value=req->level};
    writes++;
    return ++sequence;
}
uint8_t esp_zb_zcl_level_move_to_level_with_onoff_cmd_req(esp_zb_zcl_move_to_level_cmd_t *req)
{
    return record_level(req,true);
}
uint8_t esp_zb_zcl_level_move_to_level_cmd_req(esp_zb_zcl_move_to_level_cmd_t *req)
{
    return record_level(req,false);
}
static uint16_t last_white_transition;
uint8_t esp_zb_zcl_color_move_to_color_temperature_cmd_req(esp_zb_zcl_color_move_to_color_temperature_cmd_t *req)
{
    assert_destination(req->zcl_basic_cmd, req->address_mode);
    last_white_transition=req->transition_time;
    last_write_address=req->zcl_basic_cmd.dst_addr_u.addr_short;
    last_write = (lh_command_t){.kind=LH_TEMPERATURE, .value=req->color_temperature};
    writes++;
    return ++sequence;
}
static uint16_t last_xy_transition;
uint8_t esp_zb_zcl_color_move_to_color_cmd_req(esp_zb_zcl_color_move_to_color_cmd_t *req)
{
    assert_destination(req->zcl_basic_cmd, req->address_mode);
    last_xy_transition=req->transition_time;
    last_write = (lh_command_t){.kind=LH_RGB};
    last_write_x = req->color_x;
    last_write_y = req->color_y;
    writes++;
    return ++sequence;
}

static void reply(uint16_t source, uint8_t tsn, esp_zb_zcl_read_attr_resp_variable_t *vars)
{
    esp_zb_zcl_cmd_read_attr_resp_message_t r = {0};
    r.info.header.tsn = tsn;
    r.info.src_address.u.short_addr = source;
    r.info.src_endpoint = r.info.dst_endpoint = 1;
    r.info.cluster = last_read_cluster;
    r.variables = vars;
    lh_watch_read_response(&r);
}
static void power(uint8_t on)
{
    assert(last_read_cluster == ESP_ZB_ZCL_CLUSTER_ID_ON_OFF);
    esp_zb_zcl_read_attr_resp_variable_t v = {.attribute={.id=0,.data={.type=ESP_ZB_ZCL_ATTR_TYPE_BOOL,.size=1,.value=&on}}};
    reply(last_read_address,last_read_sequence,&v);
}
static void level(uint8_t brightness)
{
    assert(last_read_cluster == ESP_ZB_ZCL_CLUSTER_ID_LEVEL_CONTROL);
    esp_zb_zcl_read_attr_resp_variable_t v = {.attribute={.id=0,.data={.type=ESP_ZB_ZCL_ATTR_TYPE_U8,.size=1,.value=&brightness}}};
    reply(last_read_address,last_read_sequence,&v);
}
static void color(uint16_t mired)
{
    assert(last_read_cluster == ESP_ZB_ZCL_CLUSTER_ID_COLOR_CONTROL);
    uint16_t min=220, max=490;
    esp_zb_zcl_read_attr_resp_variable_t attrs[]={
        {.attribute={.id=7,.data={.type=ESP_ZB_ZCL_ATTR_TYPE_U16,.size=2,.value=&mired}}},
        {.attribute={.id=0x400b,.data={.type=ESP_ZB_ZCL_ATTR_TYPE_U16,.size=2,.value=&min}}},
        {.attribute={.id=0x400c,.data={.type=ESP_ZB_ZCL_ATTR_TYPE_U16,.size=2,.value=&max}}},
    };
    attrs[0].next=&attrs[1];
    attrs[1].next=&attrs[2];
    reply(short_address,last_read_sequence,attrs);
}
static void observe(uint64_t advance,uint8_t on,uint8_t brightness,uint16_t mired)
{
    tick(advance);
    power(on);
    tick(100);
    level(brightness);
    tick(100);
    color(mired);
}

static void observe_rgb_power(unsigned slot, uint64_t advance, uint8_t on, uint8_t brightness,
                        uint16_t caps, uint8_t mode, uint16_t x, uint16_t y, uint16_t mired)
{
    uint16_t min=220, max=490;
    esp_zb_zcl_read_attr_resp_variable_t attrs[]={
        {.attribute={.id=8,.data={.type=ESP_ZB_ZCL_ATTR_TYPE_8BIT_ENUM,.size=1,.value=&mode}}},
        {.attribute={.id=0x400a,.data={.type=ESP_ZB_ZCL_ATTR_TYPE_16BITMAP,.size=2,.value=&caps}}},
        {.attribute={.id=3,.data={.type=ESP_ZB_ZCL_ATTR_TYPE_U16,.size=2,.value=&x}}},
        {.attribute={.id=4,.data={.type=ESP_ZB_ZCL_ATTR_TYPE_U16,.size=2,.value=&y}}},
        {.attribute={.id=7,.data={.type=ESP_ZB_ZCL_ATTR_TYPE_U16,.size=2,.value=&mired}}},
        {.attribute={.id=0x400b,.data={.type=ESP_ZB_ZCL_ATTR_TYPE_U16,.size=2,.value=&min}}},
        {.attribute={.id=0x400c,.data={.type=ESP_ZB_ZCL_ATTR_TYPE_U16,.size=2,.value=&max}}},
    };
    for (unsigned i=0; i+1<sizeof(attrs)/sizeof(attrs[0]); ++i) attrs[i].next=&attrs[i+1];
    tick_at(slot,advance); power(on);
    tick_at(slot,100); level(brightness);
    tick_at(slot,100);
    assert(last_read_cluster == ESP_ZB_ZCL_CLUSTER_ID_COLOR_CONTROL);
    reply(last_read_address,last_read_sequence,attrs);
}

static void observe_rgb(unsigned slot, uint64_t advance, uint8_t brightness,
                        uint16_t caps, uint8_t mode, uint16_t x, uint16_t y, uint16_t mired)
{
    observe_rgb_power(slot,advance,1,brightness,caps,mode,x,y,mired);
}

static void test_rgb(void)
{
    unsigned before=writes;
    assert(lh_watch_configure(short_address,1,"rgb"));
    observe_rgb(0,100,60,24,2,20000,21000,400);
    assert(writes==before); // Initial CT reading is observation-only.
    observe_rgb(0,2000,61,24,2,20000,21000,400);
    assert(writes==before+1 && last_write.kind==LH_RGB && last_xy_transition==2);
    uint16_t target_x=last_write_x, target_y=last_write_y;
    observe_rgb(0,500,61,24,1,target_x,target_y,0);
    assert(writes==before+1 && lh_watch_route_begin(1));
    lh_watch_route_end();
    observe_rgb(0,2000,220,24,1,target_x,target_y,0);
    assert(writes==before+2 && last_write.kind==LH_TEMPERATURE);
    observe_rgb(0,500,220,24,2,target_x,target_y,last_write.value);
    assert(lh_watch_route_begin(1));
    lh_watch_stop();tick(100);

    lh_managed_reading_t snapshot;
    assert(lh_watch_managed_configure(10,ieee,1,4));
    observe_rgb(10,100,80,8,1,20000,21000,0);
    assert(lh_watch_managed_snapshot(10,&snapshot) && snapshot.valid && !snapshot.busy && !snapshot.min);
    const lh_command_t red={.kind=LH_RGB,.rgb={255,0,0}};
    assert(lh_watch_managed_send(10,snapshot.stamp,red));
    assert(last_write_x==41943 && last_write_y==21627);
    observe_rgb(10,500,80,8,1,last_write_x,last_write_y,0);
    assert(lh_watch_managed_snapshot(10,&snapshot) && snapshot.valid && !snapshot.busy);
    assert(lh_watch_managed_send(10,snapshot.stamp,red) && writes==before+3);
    const lh_command_t orange={.kind=LH_RGB,.rgb={255,104,18}};
    assert(lh_watch_managed_send(10,snapshot.stamp,orange));
    // Matches stale XY coordinates, but the lamp still reports CT mode.
    observe_rgb(10,500,80,24,2,last_write_x,last_write_y,400);
    assert(lh_watch_managed_snapshot(10,&snapshot) && !snapshot.valid);
    lh_watch_managed_stop();tick_at(10,100);

    assert(lh_watch_probe_begin(ieee,1,4));
    observe_rgb(15,100,80,16,2,20000,21000,400); // CT-only devices cannot produce RGB evidence.
    assert(lh_watch_probe_snapshot(&snapshot) && !snapshot.valid);
    observe_rgb(15,2000,80,24,2,20000,21000,400);
    assert(lh_watch_probe_snapshot(&snapshot) && snapshot.valid && snapshot.mired==400);
    assert(!lh_watch_managed_send(15,snapshot.stamp,orange) && writes==before+4);
    lh_watch_probe_end();tick_at(15,100);
}

static void test_power_tickets(void)
{
    const unsigned slot=10;
    unsigned before=writes;
    lh_managed_reading_t sample;
    assert(!lh_watch_managed_matches(slot,ieee,1));
    assert(!lh_watch_managed_power_begin(slot,ieee,1,0,true));
    assert(lh_watch_managed_configure(slot,ieee,1,3));
    assert(lh_watch_managed_matches(slot,ieee,1));
    assert(!lh_watch_managed_matches(slot,ieee2,1) && !lh_watch_managed_matches(slot,ieee,2));
    assert(!lh_watch_managed_configure(slot+1,ieee,1,3)); // No second writer for one endpoint.
    assert(!lh_watch_managed_power_begin(slot,ieee,1,0,true));
    tick_at(slot,100);power(0);
    assert(lh_watch_managed_snapshot(slot,&sample)&&sample.valid&&!sample.busy);
    lh_managed_reading_t bridge;
    assert(!lh_watch_managed_bridge_snapshot(slot,ieee2,1,&bridge));
    assert(!lh_watch_managed_bridge_snapshot(slot,ieee,2,&bridge));
    assert(lh_watch_managed_bridge_snapshot(slot,ieee,1,&bridge)&&bridge.valid&&!bridge.on);
    uint16_t observed_address=short_address;
    short_address=0x3456;
    assert(lh_watch_managed_bridge_snapshot(slot,ieee,1,&bridge)&&!bridge.valid);
    short_address=observed_address;
    assert(!lh_watch_managed_power_begin(slot,ieee2,1,sample.stamp,true));
    assert(!lh_watch_managed_power_begin(slot,ieee,2,sample.stamp,true));
    assert(!lh_watch_managed_power_begin(slot,ieee,1,sample.stamp-1,true));
    assert(writes==before);

    uint64_t ticket=lh_watch_managed_power_begin(slot,ieee,1,sample.stamp,true);
    assert(ticket&&writes==before+1&&last_write.kind==LH_POWER&&last_write.value==1);
    assert(lh_watch_managed_bridge_snapshot(slot,ieee,1,&bridge)&&bridge.busy);
    assert(lh_watch_managed_power_status(slot,ticket)==LH_POWER_PENDING);
    assert(lh_watch_managed_power_status(slot+1,ticket)==LH_POWER_UNKNOWN);
    assert(!lh_watch_managed_power_begin(slot,ieee,1,sample.stamp,false));
    assert(!lh_watch_managed_send(slot,sample.stamp,(lh_command_t){.kind=LH_POWER,.value=0}));
    tick_at(slot,500);power(1);
    assert(lh_watch_managed_power_status(slot,ticket)==LH_POWER_CONFIRMED);
    assert(lh_watch_managed_snapshot(slot,&sample)&&sample.valid&&sample.on);

    uint64_t failed=lh_watch_managed_power_begin(slot,ieee,1,sample.stamp,false);
    assert(failed&&failed!=ticket&&lh_watch_managed_power_status(slot,ticket)==LH_POWER_UNKNOWN);
    tick_at(slot,500);power(1); // Exact post-write readback did not match.
    assert(lh_watch_managed_power_status(slot,failed)==LH_POWER_FAILED);
    tick_at(slot,2000);power(0); // A later matching observation cannot confirm that write.
    assert(lh_watch_managed_power_status(slot,failed)==LH_POWER_FAILED);
    assert(lh_watch_managed_snapshot(slot,&sample)&&sample.valid&&!sample.on);
    now+=5001;
    assert(!lh_watch_managed_power_begin(slot,ieee,1,sample.stamp,true));
    tick_at(slot,100);power(0);
    assert(lh_watch_managed_snapshot(slot,&sample)&&sample.valid);

    ticket=lh_watch_managed_power_begin(slot,ieee,1,sample.stamp,true);
    assert(ticket);
    tick_at(slot,500);tick_at(slot,1500); // Unanswered readback.
    assert(lh_watch_managed_power_status(slot,ticket)==LH_POWER_FAILED);
    tick_at(slot,2000);power(0);
    assert(lh_watch_managed_snapshot(slot,&sample)&&sample.valid);
    ticket=lh_watch_managed_power_begin(slot,ieee,1,sample.stamp,true);
    assert(ticket);
    lh_watch_network_ready(false);
    assert(!lh_watch_managed_matches(slot,ieee,1));
    assert(lh_watch_managed_power_status(slot,ticket)==LH_POWER_FAILED);
    assert(!lh_watch_managed_power_begin(slot,ieee,1,sample.stamp,true));
    tick_at(slot,100);
    lh_watch_network_ready(true);
    assert(lh_watch_managed_configure(slot,ieee,1,3));
    assert(lh_watch_managed_power_status(slot,ticket)==LH_POWER_UNKNOWN);
    lh_watch_managed_stop();tick_at(slot,100);

    assert(lh_watch_probe_begin(ieee,1,3));
    assert(!lh_watch_managed_matches(15,ieee,1));
    tick_at(15,100);power(0);
    assert(lh_watch_probe_snapshot(&sample)&&sample.valid);
    assert(!lh_watch_managed_power_begin(15,ieee,1,sample.stamp,true));
    assert(writes==before+4);
    lh_watch_probe_end();tick_at(15,100);
}

static void test_plain_level(void)
{
    const unsigned slot=10;
    unsigned before=writes;
    assert(lh_watch_managed_configure(slot,ieee,1,2));
    tick_at(slot,100);power(0);tick_at(slot,100);level(55);
    assert(!lh_watch_managed_level_begin(slot,ieee,1,now,120,2,false));
    assert(writes==before);

    tick_at(slot,2000);power(1);tick_at(slot,100);level(55);
    assert(!lh_watch_managed_level_begin(slot,ieee,1,now-1,120,2,false));
    assert(!lh_watch_managed_level_begin(slot,ieee2,1,now,120,2,false));
    assert(!lh_watch_managed_level_begin(slot,ieee,2,now,120,2,false));
    assert(writes==before);
    uint64_t ticket=lh_watch_managed_level_begin(slot,ieee,1,now,120,3,false);
    assert(ticket && writes==before+1 && !last_level_with_on_off);
    assert(last_level_transition==3 && last_write.value==120 && last_write.kind==LH_LEVEL);
    tick_at(slot,600);power(1);tick_at(slot,100);level(120);
    assert(lh_watch_managed_level_status(slot,ticket)==LH_WRITE_CONFIRMED);

    ticket=lh_watch_managed_level_begin(slot,ieee,1,now,90,2,false);
    assert(ticket && writes==before+2 && !last_level_with_on_off);
    tick_at(slot,500);power(0);tick_at(slot,100);level(90);
    assert(lh_watch_managed_level_status(slot,ticket)==LH_WRITE_FAILED);
    tick_at(slot,2000);power(1);tick_at(slot,100);level(90);
    const uint64_t stamp=now;
    now+=5001;
    assert(!lh_watch_managed_level_begin(slot,ieee,1,stamp,85,2,false));
    assert(writes==before+2);
    lh_watch_managed_stop();tick_at(slot,100);
}

static void test_level_tickets(void)
{
    const unsigned slot=10;
    lh_managed_reading_t sample;
    unsigned before=writes;
    assert(!lh_watch_managed_dimmable(16));
    assert(!lh_watch_managed_dimmable(slot));
    assert(lh_watch_managed_configure(slot,ieee,1,3));
    tick_at(slot,100);power(1);
    assert(!lh_watch_managed_dimmable(slot));
    assert(!lh_watch_managed_level_begin(slot,ieee,1,now,100,2,true));
    lh_watch_managed_stop();tick_at(slot,100);

    assert(lh_watch_managed_configure(slot,ieee,1,2));
    assert(lh_watch_managed_dimmable(slot));
    assert(!lh_watch_managed_level_begin(slot,ieee,1,now,100,2,true));
    tick_at(slot,100);power(0);tick_at(slot,100);level(55);
    assert(lh_watch_managed_bridge_snapshot(slot,ieee,1,&sample)&&sample.valid&&!sample.on&&sample.level==55);
    assert(!lh_watch_managed_level_begin(slot,ieee,1,sample.stamp,0,2,true));
    assert(!lh_watch_managed_level_begin(slot,ieee,1,sample.stamp,255,2,true));
    assert(!lh_watch_managed_level_begin(slot,ieee2,1,sample.stamp,42,2,true));
    assert(!lh_watch_managed_level_begin(slot,ieee,2,sample.stamp,42,2,true));
    assert(!lh_watch_managed_level_begin(slot,ieee,1,sample.stamp-1,42,2,true));
    uint16_t observed_address=short_address;
    short_address=0x3456;
    assert(!lh_watch_managed_level_begin(slot,ieee,1,sample.stamp,42,2,true));
    short_address=observed_address;
    assert(writes==before);

    assert(!lh_watch_managed_level_begin(slot,ieee,1,sample.stamp,42,11,true));
    uint64_t ticket=lh_watch_managed_level_begin(slot,ieee,1,sample.stamp,1,0,true);
    assert(last_level_transition==0 && last_level_with_on_off);
    assert(ticket && writes==before+1 && last_write.kind==LH_LEVEL && last_write.value==1);
    assert(lh_watch_managed_power_status(slot,ticket)==LH_WRITE_UNKNOWN);
    assert(lh_watch_managed_level_status(slot+1,ticket)==LH_WRITE_UNKNOWN);
    assert(!lh_watch_managed_power_begin(slot,ieee,1,sample.stamp,false));
    assert(!lh_watch_managed_level_begin(slot,ieee,1,sample.stamp,2,2,true));
    tick_at(slot,500);power(1);
    assert(lh_watch_managed_level_status(slot,ticket)==LH_WRITE_PENDING);
    tick_at(slot,100);level(1);
    assert(lh_watch_managed_level_status(slot,ticket)==LH_WRITE_CONFIRMED);

    uint64_t second=lh_watch_managed_level_begin(slot,ieee,1,now,254,10,true);
    assert(last_level_transition==10);
    assert(second && last_write.value==254 && writes==before+2);
    assert(lh_watch_managed_level_status(slot,ticket)==LH_WRITE_UNKNOWN);
    tick_at(slot,1300);power(0);tick_at(slot,100);level(254);
    assert(lh_watch_managed_level_status(slot,second)==LH_WRITE_FAILED);
    tick_at(slot,2000);power(1);tick_at(slot,100);level(254);
    assert(lh_watch_managed_level_status(slot,second)==LH_WRITE_FAILED);
    ticket=lh_watch_managed_level_begin(slot,ieee,1,now,90,2,true);
    assert(ticket);
    tick_at(slot,500);power(1);tick_at(slot,100);level(91);
    assert(lh_watch_managed_level_status(slot,ticket)==LH_WRITE_FAILED);
    tick_at(slot,2000);power(1);tick_at(slot,100);level(90);
    ticket=lh_watch_managed_level_begin(slot,ieee,1,now,75,2,true);
    assert(ticket);
    tick_at(slot,500);tick_at(slot,1500);
    assert(lh_watch_managed_level_status(slot,ticket)==LH_WRITE_FAILED);
    lh_watch_managed_stop();tick_at(slot,100);

    // White and RGB lamps require a complete color observation too.
    assert(lh_watch_managed_configure(slot,ieee,1,1));
    assert(lh_watch_managed_level_status(slot,ticket)==LH_WRITE_UNKNOWN);
    tick_at(slot,100);power(1);tick_at(slot,100);level(32);tick_at(slot,100);color(400);
    ticket=lh_watch_managed_level_begin(slot,ieee,1,now,120,2,true);
    assert(ticket);
    tick_at(slot,500);power(1);tick_at(slot,100);level(120);
    assert(lh_watch_managed_level_status(slot,ticket)==LH_WRITE_PENDING);
    tick_at(slot,100);color(400);
    assert(lh_watch_managed_level_status(slot,ticket)==LH_WRITE_CONFIRMED);
    uint64_t off=lh_watch_managed_power_begin(slot,ieee,1,now,false);
    assert(off && lh_watch_managed_level_status(slot,ticket)==LH_WRITE_UNKNOWN);
    assert(lh_watch_managed_level_status(slot,off)==LH_WRITE_UNKNOWN);
    assert(!lh_watch_managed_level_begin(slot,ieee,1,now,10,2,true));
    lh_watch_managed_stop();tick_at(slot,100);

    assert(lh_watch_managed_configure(slot,ieee,1,4));
    observe_rgb(slot,100,80,8,1,20000,21000,0);
    ticket=lh_watch_managed_level_begin(slot,ieee,1,now,200,2,true);
    assert(ticket);
    observe_rgb(slot,500,200,8,1,20000,21000,0);
    assert(lh_watch_managed_level_status(slot,ticket)==LH_WRITE_CONFIRMED);
    ticket=lh_watch_managed_level_begin(slot,ieee,1,now,199,2,true);
    assert(ticket && writes==before+8);
    lh_watch_network_ready(false);
    assert(lh_watch_managed_level_status(slot,ticket)==LH_WRITE_FAILED);
    tick_at(slot,100);
    lh_watch_network_ready(true);
    assert(lh_watch_probe_begin(ieee,1,2));
    tick_at(15,100);power(1);tick_at(15,100);level(100);
    assert(!lh_watch_managed_dimmable(15));
    assert(!lh_watch_managed_level_begin(15,ieee,1,now,120,2,true));
    assert(writes==before+8);
    lh_watch_probe_end();tick_at(15,100);
}

static void test_white_tickets(void)
{
    unsigned before=writes;
    lh_managed_reading_t sample;
    assert(!lh_watch_managed_white(16));
    assert(!lh_watch_managed_white(0));
    assert(lh_watch_managed_configure(0,ieee,1,1));
    assert(lh_watch_managed_white(0));
    assert(!lh_watch_managed_white_begin(0,ieee,1,now,300,2));
    observe(100,0,85,300);
    assert(lh_watch_managed_bridge_snapshot(0,ieee,1,&sample) && sample.valid && !sample.on &&
           sample.mired==300 && sample.min==220 && sample.max==490);
    assert(!lh_watch_managed_white_begin(0,ieee,1,now,350,2));
    observe(2000,1,85,300);
    assert(!lh_watch_managed_white_begin(0,ieee2,1,now,350,2));
    assert(!lh_watch_managed_white_begin(0,ieee,2,now,350,2));
    assert(!lh_watch_managed_white_begin(0,ieee,1,now-1,350,2));
    assert(!lh_watch_managed_white_begin(0,ieee,1,now,350,11));
    assert(!lh_watch_managed_white_begin(0,ieee,1,now,219,2));
    assert(!lh_watch_managed_white_begin(0,ieee,1,now,491,2));
    assert(writes==before);

    uint64_t first=lh_watch_managed_white_begin(0,ieee,1,now,220,10);
    assert(first && last_write.kind==LH_TEMPERATURE && last_write.value==220 && last_white_transition==10);
    assert(!lh_watch_managed_power_begin(0,ieee,1,now,false));
    assert(!lh_watch_managed_level_begin(0,ieee,1,now,100,2,true));
    assert(!lh_watch_managed_white_begin(0,ieee,1,now,400,2));
    assert(lh_watch_managed_level_status(0,first)==LH_WRITE_UNKNOWN);
    assert(lh_watch_managed_power_status(0,first)==LH_WRITE_UNKNOWN);
    unsigned prior_reads=reads;
    tick(1200);assert(reads==prior_reads);
    tick(100);power(1);tick(100);level(85);
    assert(lh_watch_managed_white_status(0,first)==LH_WRITE_PENDING);
    tick(100);color(220);
    assert(lh_watch_managed_white_status(0,first)==LH_WRITE_CONFIRMED);
    uint64_t second=lh_watch_managed_white_begin(0,ieee,1,now,490,0);
    assert(second && last_write.value==490 && last_white_transition==0);
    assert(lh_watch_managed_white_status(0,first)==LH_WRITE_UNKNOWN);
    observe(500,0,85,490);
    assert(lh_watch_managed_white_status(0,second)==LH_WRITE_FAILED);
    observe(2000,1,85,490);
    assert(lh_watch_managed_white_status(0,second)==LH_WRITE_FAILED);
    uint64_t third=lh_watch_managed_white_begin(0,ieee,1,now,350,2);
    assert(third && last_white_transition==2);
    observe(500,1,85,351);
    assert(lh_watch_managed_white_status(0,third)==LH_WRITE_FAILED);
    observe(2000,1,85,350);
    uint64_t fourth=lh_watch_managed_white_begin(0,ieee,1,now,310,2);
    assert(fourth && writes==before+4);
    lh_watch_managed_stop();tick(100);
    assert(lh_watch_managed_white_status(0,fourth)==LH_WRITE_FAILED);

    // Even an RGB device currently using CT must not impersonate a white-only endpoint.
    assert(lh_watch_managed_configure(0,ieee,1,4));
    observe_rgb(0,100,85,24,2,20000,21000,350);
    assert(!lh_watch_managed_white(0));
    assert(!lh_watch_managed_white_begin(0,ieee,1,now,400,2));
    assert(lh_watch_managed_white_status(0,fourth)==LH_WRITE_UNKNOWN);
    assert(writes==before+4);
    lh_watch_managed_stop();tick(100);
}

static void test_rgb_tickets(void)
{
    unsigned before=writes;
    lh_rgb_reading_t sample;
    assert(lh_watch_managed_configure(0,ieee,1,4));
    observe_rgb(0,100,85,24,2,20000,21000,350);
    assert(lh_watch_managed_rgb_snapshot(0,ieee,1,&sample));
    assert(sample.mode==2 && sample.reading.mired==350 && sample.reading.on);
    assert(sample.reading.min==220 && sample.reading.max==490);
    assert(!lh_watch_managed_rgb_begin(0,ieee2,1,now,1,12345,23456,2));
    assert(!lh_watch_managed_rgb_begin(0,ieee,2,now,1,12345,23456,2));
    assert(!lh_watch_managed_rgb_begin(0,ieee,1,now-1,1,12345,23456,2));
    assert(!lh_watch_managed_rgb_begin(0,ieee,1,now,0,12345,23456,2));
    assert(!lh_watch_managed_rgb_begin(0,ieee,1,now,1,0,0,2));
    assert(!lh_watch_managed_rgb_begin(0,ieee,1,now,1,65280,1,2));
    assert(!lh_watch_managed_rgb_begin(0,ieee,1,now,1,32768,32769,2));
    assert(!lh_watch_managed_rgb_begin(0,ieee,1,now,1,12345,23456,11));
    assert(!lh_watch_managed_rgb_begin(0,ieee,1,now,2,350,1,2));
    assert(!lh_watch_managed_rgb_begin(0,ieee,1,now,2,219,0,2));
    assert(!lh_watch_managed_rgb_begin(0,ieee,1,now,2,491,0,2));
    assert(writes==before);
    uint64_t xy=lh_watch_managed_rgb_begin(0,ieee,1,now,1,12345,23456,10);
    assert(xy && last_write_x==12345 && last_write_y==23456 && last_xy_transition==10);
    assert(lh_watch_managed_rgb_status(0,xy)==LH_WRITE_PENDING);
    assert(!lh_watch_managed_rgb_snapshot(0,ieee,1,&sample));
    assert(!lh_watch_managed_rgb_begin(0,ieee,1,now,2,350,0,0));
    unsigned prior_reads=reads;
    tick(1200);assert(reads==prior_reads);
    observe_rgb(0,100,85,24,1,12345,23456,350);
    assert(lh_watch_managed_rgb_status(0,xy)==LH_WRITE_CONFIRMED);
    assert(lh_watch_managed_rgb_snapshot(0,ieee,1,&sample));
    assert(sample.mode==1 && sample.x==12345 && sample.y==23456 && !sample.reading.mired);
    uint64_t ct=lh_watch_managed_rgb_begin(0,ieee,1,now,2,490,0,0);
    assert(ct && last_white_transition==0 && last_write.value==490);
    assert(lh_watch_managed_white_status(0,ct)==LH_WRITE_UNKNOWN);
    assert(lh_watch_managed_rgb_status(0,xy)==LH_WRITE_UNKNOWN);
    observe_rgb(0,500,85,24,2,12345,23456,490);
    assert(lh_watch_managed_rgb_status(0,ct)==LH_WRITE_CONFIRMED);
    xy=lh_watch_managed_rgb_begin(0,ieee,1,now,1,12345,23456,2);
    assert(xy && writes==before+3);
    observe_rgb(0,500,85,24,2,12345,23456,490);
    assert(lh_watch_managed_rgb_status(0,xy)==LH_WRITE_FAILED);
    observe_rgb(0,2000,85,8,1,12345,23456,490);
    assert(lh_watch_managed_rgb_status(0,xy)==LH_WRITE_FAILED);
    assert(lh_watch_managed_rgb_snapshot(0,ieee,1,&sample));
    assert(!sample.reading.min && !sample.reading.max && !sample.reading.mired);
    assert(!lh_watch_managed_rgb_begin(0,ieee,1,now,2,350,0,2));
    // Equal targets still require a fresh readback for the ticket.
    xy=lh_watch_managed_rgb_begin(0,ieee,1,now,1,12345,23456,0);
    assert(xy && writes==before+4 && last_xy_transition==0);
    observe_rgb(0,500,85,8,1,12345,23455,0);
    assert(lh_watch_managed_rgb_status(0,xy)==LH_WRITE_FAILED);
    observe_rgb(0,2000,85,8,1,12345,23455,0);
    xy=lh_watch_managed_rgb_begin(0,ieee,1,now,1,12345,23456,2);
    observe_rgb_power(0,500,0,85,8,1,12345,23456,0);
    assert(lh_watch_managed_rgb_status(0,xy)==LH_WRITE_FAILED);
    observe_rgb_power(0,2000,0,85,8,1,12345,23456,0);
    assert(!lh_watch_managed_rgb_begin(0,ieee,1,now,1,12345,23456,2));
    observe_rgb(0,2000,85,24,0,12345,23456,490);
    assert(!lh_watch_managed_rgb_snapshot(0,ieee,1,&sample));
    assert(!lh_watch_managed_rgb_begin(0,ieee,1,now,2,350,0,2));
    assert(writes==before+5);
    lh_watch_managed_stop();tick(100);
}

int main(void)
{
    assert(!lh_watch_configure(short_address,1,"white"));
    lh_watch_network_ready(true);
    assert(lh_watch_configure(short_address,1,"white"));
    assert(!lh_watch_wheel(1));
    observe(100,1,100,400);
    assert(writes==0); // Full initial baseline must never write.
    assert(lh_watch_wheel(1));
    assert(!lh_watch_wheel(1)); // Only one pending input.
    observe(2000,1,100,400);
    assert(writes==1 && last_write.kind==LH_LEVEL && last_write.value==113);
    assert(!lh_watch_wheel(3)); // No competing command while readback pending.
    observe(500,1,113,400);
    assert(writes==2 && last_write.kind==LH_TEMPERATURE);
    uint16_t target=last_write.value;
    assert(target>=220 && target<=490 && target!=400);
    observe(500,1,113,target);
    assert(writes==2); // Confirmed color-only change doesn't loop.
    // Failed write readback invalidates baseline; no repeated command.
    assert(lh_watch_wheel(3));
    observe(2000,1,113,target);
    assert(writes==3 && last_write.kind==LH_POWER && last_write.value==0);
    observe(500,1,113,target);
    assert(writes==3 && !lh_watch_wheel(3));
    // Network address may change, but verified IEEE identity follows it.
    short_address=0x2345;
    observe(2000,1,113,target);
    assert(last_read_address==short_address && writes==3);
    // Wrong source and transaction do not complete the first read.
    tick(2000);
    unsigned before=reads;
    uint8_t on=1;
    esp_zb_zcl_read_attr_resp_variable_t v={.attribute={.id=0,.data={.type=ESP_ZB_ZCL_ATTR_TYPE_BOOL,.size=1,.value=&on}}};
    reply(0x1234,last_read_sequence,&v);
    reply(short_address,(uint8_t)(last_read_sequence+1),&v);
    tick(100);
    assert(reads==before);
    tick(1500);
    assert(!lh_watch_wheel(3));
    assert(writes==3);
    mapped=false;
    tick(2000);
    assert(reads==before && writes==3);
    lh_watch_stop();
    tick(100);
    assert(!lh_watch_active() && !alarm_callback);
    // Two different physical identities, bound to separate dial positions.
    mapped=true; mapped2=true;
    assert(lh_watch_configure_at(1,short_address,1,"level"));
    assert(!lh_watch_configure_at(2,short_address,1,"level")); // no competing lanes
    assert(lh_watch_configure_at(2,address2,1,"level"));
    assert(!lh_watch_route_begin(3)); // requires complete baseline on both
    tick_at(0,100); power(1); tick_at(0,100); level(100);
    tick_at(1,100); power(1); tick_at(1,100); level(100);
    assert(lh_watch_route_begin(3));
    assert(!lh_watch_configure_at(3,address2,1,"level"));
    assert(!lh_watch_wheel(1)); // synthetic input cannot compete
    unsigned baseline_writes=writes;
    assert(lh_watch_route_event(7,1,1,0,now)); // unmapped position
    assert(lh_watch_route_event(4,1,2,0,now));
    assert(lh_watch_route_event(4,5,3,3,now));
    assert(lh_watch_route_event(4,5,3,3,now)); // duplicate
    assert(lh_watch_route_event(4,6,4,3,now));
    tick_at(1,100);
    assert(writes==baseline_writes+1 && last_write_address==address2);
    assert(last_write.kind==LH_LEVEL && last_write.value==138); // coalesced three notches
    // While readback is pending, queue a new turn; don't write early.
    assert(lh_watch_route_event(4,1,5,0,now));
    tick_at(1,100);
    assert(writes==baseline_writes+1);
    tick_at(1,400); power(1); tick_at(1,100); level(138);
    assert(writes==baseline_writes+2 && last_write_address==address2);
    assert(last_write.kind==LH_LEVEL && last_write.value==151);
    tick_at(1,500); power(1); tick_at(1,100); level(151);
    // Power gesture must target only position 1.
    assert(lh_watch_route_event(3,1,6,0,now));
    assert(lh_watch_route_event(3,6,7,1,now));
    tick_at(0,100);
    assert(writes==baseline_writes+3 && last_write_address==short_address);
    assert(last_write.kind==LH_POWER && last_write.value==0);
    // A mismatched actual state disarms every position, discarding queued inputs.
    assert(lh_watch_route_event(4,1,8,0,now));
    tick_at(0,500); power(1); tick_at(0,100); level(100);
    assert(!lh_watch_route_alive(3));
    tick_at(1,100);
    assert(writes==baseline_writes+3);
    assert(!lh_watch_route_event(4,6,9,1,now));
    lh_watch_stop();
    tick_at(0,100); tick_at(1,100);
    assert(!lh_watch_active());
    // Re-arm in a new baseline, then overflow/expiry/explicit stop.
    assert(lh_watch_configure_at(1,short_address,1,"level"));
    tick_at(0,100); power(1); tick_at(0,100); level(100);
    assert(lh_watch_route_begin(1));
    for (unsigned i=0;i<32;++i) assert(lh_watch_route_event(1,1,i,0,now));
    assert(!lh_watch_route_event(1,1,32,0,now));
    assert(!lh_watch_route_alive(1));
    tick_at(0,100);
    assert(writes==baseline_writes+3);
    assert(lh_watch_route_begin(1));
    assert(lh_watch_route_event(1,1,100,0,now));
    lh_watch_route_end();
    tick_at(0,100);
    assert(writes==baseline_writes+3);
    assert(lh_watch_route_begin(1));
    assert(lh_watch_route_event(1,1,100,0,now));
    tick_at(0,3001);
    assert(!lh_watch_route_alive(1));
    assert(writes==baseline_writes+3);
    lh_watch_stop();tick_at(0,100);
    // A managed slot beyond the original three supports stable address lookup,
    // a confirmed baseline and guarded write, without a local bench engine.
    lh_managed_reading_t snapshot;
    assert(lh_watch_managed_configure(10,ieee,1,2));
    tick_at(10,100);power(1);tick_at(10,100);level(100);
    assert(lh_watch_managed_snapshot(10,&snapshot) && snapshot.valid && !snapshot.busy);
    uint64_t stamp=snapshot.stamp;
    assert(!lh_watch_managed_send(10,stamp-1,(lh_command_t){.kind=LH_LEVEL,.value=125}));
    assert(lh_watch_managed_send(10,stamp,(lh_command_t){.kind=LH_LEVEL,.value=125}));
    assert(lh_watch_managed_snapshot(10,&snapshot) && snapshot.busy);
    assert(!lh_watch_managed_send(10,stamp,(lh_command_t){.kind=LH_POWER,.value=0}));
    tick_at(10,500);power(1);tick_at(10,100);level(125);
    assert(lh_watch_managed_snapshot(10,&snapshot) && snapshot.valid && !snapshot.busy && snapshot.level==125);
    assert(snapshot.stamp>stamp);
    assert(lh_watch_managed_send(10,snapshot.stamp,(lh_command_t){.kind=LH_LEVEL,.value=150}));
    tick_at(10,500);power(1);tick_at(10,100);level(125);
    assert(lh_watch_managed_snapshot(10,&snapshot) && !snapshot.valid);
    lh_watch_managed_stop();tick_at(10,100);
    assert(!lh_watch_active());
    // Actual read-only inventory uses the same validated baseline but cannot
    // be adopted by a writer or generate any command, even through the ABI.
    unsigned probe_writes=writes;
    assert(lh_watch_probe_begin(ieee,1,1));
    assert(!lh_watch_probe_begin(ieee,1,1));
    assert(!lh_watch_managed_configure(15,ieee,1,1));
    assert(!lh_watch_managed_configure(0,ieee2,1,2));
    tick_at(15,100);power(1);tick_at(15,100);level(100);
    assert(lh_watch_probe_snapshot(&snapshot)&&!snapshot.valid);
    tick_at(15,100);color(400);
    assert(lh_watch_probe_snapshot(&snapshot)&&snapshot.valid&&!snapshot.busy);
    assert(!lh_watch_managed_send(15,snapshot.stamp,(lh_command_t){.kind=LH_POWER,.value=0}));
    assert(writes==probe_writes);
    lh_watch_probe_end();tick_at(15,100);assert(!lh_watch_active());
    assert(lh_watch_probe_begin(ieee,1,2));
    tick_at(15,100);power(1);tick_at(15,100);mapped=false;level(100);
    assert(lh_watch_probe_snapshot(&snapshot)&&!snapshot.valid&&writes==probe_writes);
    lh_watch_probe_end();tick_at(15,100);mapped=true;
    assert(lh_watch_managed_configure(15,ieee,1,2));
    assert(!lh_watch_managed_configure(15,ieee,1,1)); // no silent profile takeover
    lh_watch_managed_stop();tick_at(15,100);
    unsigned previous=reports;
    assert(lh_watch_managed_configure(10,ieee,1,2));
    tick_at(10,100);power(1);tick_at(10,100);level(100);
    assert(reports==previous+1 && reported_slot==10 && summary==1);
    tick_at(10,2000);power(1);tick_at(10,100);tick_at(10,1500);
    assert(reports==previous+1);
    tick_at(10,1500); // The retry also timed out.
    tick_at(10,15000);power(1);tick_at(10,100);level(110);
    assert(reports==previous+2 && reported_slot==10 && summary==0x02020101);
    lh_watch_managed_stop();tick_at(10,100);
    assert(lh_watch_managed_configure(10,ieee,1,2));
    mapped=false;tick_at(10,100);mapped=true;
    assert(reports==previous+3 && reported_slot==10 && summary==0x01010100);
    lh_watch_managed_stop();tick_at(10,100);
    unsigned original_writes=writes;
    assert(lh_watch_managed_configure(10,ieee,1,2));
    tick_at(10,100);
    uint8_t old_tsn=last_read_sequence;
    unsigned first=reads;
    tick_at(10,1500);
    assert(reads==first+1 && old_tsn!=last_read_sequence);
    reply(short_address,old_tsn,&v);
    assert(lh_watch_managed_snapshot(10,&snapshot) && !snapshot.valid && snapshot.busy);
    power(1);tick_at(10,100);level(100);
    assert(lh_watch_managed_snapshot(10,&snapshot) && snapshot.valid && !snapshot.busy);
    assert(writes==original_writes);
    lh_watch_managed_stop();tick_at(10,100);
    test_rgb();
    test_power_tickets();
    test_plain_level();
    test_level_tickets();
    test_white_tickets();
    test_rgb_tickets();
    puts("Managed Zigbee RGB tickets: exact XY, optional CT, power, mode and readback passed");
    puts("Managed Zigbee white tickets: physical range, active power, transition, binding and readback passed");
    puts("Managed Zigbee brightness tickets: plain and with-on/off, dimmer, white, RGB, exclusive writes and readback passed");
    puts("Managed Zigbee OnOff ticket: verified binding, exclusive write, exact readback, timeout, mismatch and disconnect passed");
    puts("Zigbee RGB uses confirmed color modes, XY writes, CT transition and read-only inventory");
    puts("Zigbee read-only probe: full baseline, identity change, no writer takeover or commands passed");
    puts("Managed Zigbee lane: guarded writes, readback and failed confirmation passed");
    puts("Zigbee watch mock: identity, baseline, Rust dim/color, readback, timeout, stop, multi-position routing, duplicate, burst, overflow and expiry passed");
    return 0;
}
