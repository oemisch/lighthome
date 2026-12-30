#include "radio_log.h"
#include "esp_timer.h"
#include "esp_console.h"
#include "freertos/FreeRTOS.h"
#include <stdio.h>
#include <inttypes.h>

#define CAPACITY 96u
typedef struct { uint32_t ms; int a,b; lh_radio_event_t event; } entry_t;
static entry_t ring[CAPACITY];
static uint32_t count;
static portMUX_TYPE lock=portMUX_INITIALIZER_UNLOCKED;
static const char *const names[]={
    "sta_start","sta_stop","associated","disconnected","beacon_timeout",
    "channel","scan","connect","cancel","driver_stop","driver_start",
    "link_local","global_ip","routes","router_refresh","lab_drop",
    "zigbee_ready","case_start","case_result","lamp_read","transport",
    "authmode","heap","scan_hint","zb_resume","zb_failure","bridge_start","bridge_sample","bridge_result",
    "discovery","ip6_request","ip6_recover","peer_route","auto_color","auto_sample","auto_value","level_probe",
    "wheel_discovery","wheel_case_start","wheel_case_result","wheel_subscribe","case_close","wheel_command","wheel_readback","hub_command","hub_readback","case_status","zb_cycles","zb_neighbor","case_wait"
};
_Static_assert(sizeof(names)/sizeof(*names)==LH_EVENT_COUNT,"missing radio event");

void lh_radio_record(lh_radio_event_t event,int a,int b) {
    if ((unsigned)event>=LH_EVENT_COUNT) return;
    portENTER_CRITICAL(&lock);
    ring[count++ % CAPACITY]=(entry_t){(uint32_t)(esp_timer_get_time()/1000),a,b,event};
    portEXIT_CRITICAL(&lock);
}

void lh_radio_matter(int kind,int result,int elapsed_ms) {
    if (kind==22) lh_radio_record(LH_CASE_WAIT,result,elapsed_ms);
    if (kind==21) lh_radio_record(LH_CASE_STATUS,result,elapsed_ms);
    if (kind==19) lh_radio_record(LH_HUB_COMMAND,result,elapsed_ms);
    if (kind==20) lh_radio_record(LH_HUB_READBACK,result,elapsed_ms);
    if (kind==17) lh_radio_record(LH_WHEEL_COMMAND,result,elapsed_ms);
    if (kind==18) lh_radio_record(LH_WHEEL_READBACK,result,elapsed_ms);
    if (kind==16) lh_radio_record(LH_CASE_CLOSE,result,elapsed_ms);
    if (kind>=12 && kind<=15) lh_radio_record(LH_WHEEL_DISCOVERY+(kind-12),result,elapsed_ms);
    if (kind>=8 && kind<=11) lh_radio_record(LH_AUTO_COLOR+(kind-8),result,elapsed_ms);
    if (kind==7) lh_radio_record(LH_PEER_ROUTE,result,elapsed_ms);
    if (kind>=0 && kind<=2) lh_radio_record(LH_CASE_START+kind,result,elapsed_ms);
    if (kind>=3 && kind<=6) lh_radio_record(LH_BRIDGE_START+(kind-3),result,elapsed_ms);
}

static int dump(int argc,char **argv) {
    (void)argv;
    if (argc!=1) return 1;
    portENTER_CRITICAL(&lock);
    uint32_t end=count;
    portEXIT_CRITICAL(&lock);
    for (uint32_t i=end>CAPACITY?end-CAPACITY:0;i<end;i++) {
        portENTER_CRITICAL(&lock);
        entry_t e=ring[i%CAPACITY];
        bool valid=count-i<=CAPACITY;
        portEXIT_CRITICAL(&lock);
        if (valid) printf("radio_event seq=%" PRIu32 " ms=%" PRIu32 " event=%s a=%d b=%d\n",
                          i+1,e.ms,names[e.event],e.a,e.b);
    }
    return 0;
}

void lh_radio_register(void) {
    const esp_console_cmd_t cmd={.command="radio-log",.help="Recent numeric Wi-Fi, IPv6 and Matter events",.func=dump};
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}

// Machine-readable copy of the same typed ring used by radio-log.
bool lh_radio_json(char *buf,size_t capacity){
    portENTER_CRITICAL(&lock);
    uint32_t end=count;
    portEXIT_CRITICAL(&lock);
    size_t used=0;
    for(uint32_t i=end>CAPACITY?end-CAPACITY:0;i<end;i++){
        portENTER_CRITICAL(&lock);
        entry_t e=ring[i%CAPACITY];
        bool valid=count-i<=CAPACITY;
        portEXIT_CRITICAL(&lock);
        if(!valid)continue;
        int n=snprintf(buf+used,capacity-used,"%s[%" PRIu32 ",\"%s\",%d,%d]",used?",":"",e.ms,names[e.event],e.a,e.b);
        if(n<0 || (size_t)n>=capacity-used)return false;
        used+=(size_t)n;
    }
    if(!capacity)return false;
    buf[used]=0;
    return true;
}
