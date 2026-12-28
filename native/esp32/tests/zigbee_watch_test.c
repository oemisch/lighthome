// Exercise production Zigbee-watch transport state against deterministic mock SDK
// callbacks, linked to the actual no_std Rust rule library.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../main/zigbee_watch.h"
#include "../main/rules.h"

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
    assert(req->attr_number == (req->clusterID == 0x300 ? 3 : 1));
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
uint8_t esp_zb_zcl_level_move_to_level_with_onoff_cmd_req(esp_zb_zcl_move_to_level_cmd_t *req)
{
    assert_destination(req->zcl_basic_cmd, req->address_mode);
    last_write_address=req->zcl_basic_cmd.dst_addr_u.addr_short;
    last_write = (lh_command_t){.kind=LH_LEVEL, .value=req->level};
    writes++;
    return ++sequence;
}
uint8_t esp_zb_zcl_color_move_to_color_temperature_cmd_req(esp_zb_zcl_color_move_to_color_temperature_cmd_t *req)
{
    assert_destination(req->zcl_basic_cmd, req->address_mode);
    last_write_address=req->zcl_basic_cmd.dst_addr_u.addr_short;
    last_write = (lh_command_t){.kind=LH_TEMPERATURE, .value=req->color_temperature};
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
    puts("Zigbee read-only probe: full baseline, identity change, no writer takeover or commands passed");
    puts("Managed Zigbee lane: guarded writes, readback and failed confirmation passed");
    puts("Zigbee watch mock: identity, baseline, Rust dim/color, readback, timeout, stop, multi-position routing, duplicate, burst, overflow and expiry passed");
    return 0;
}
