#include "../main/homekit_values.h"
#include <assert.h>
#include <stdio.h>
static int64_t now;
static bool healthy=true;
static uint8_t accepted=1;
static int writes,reads;
static int16_t on,percent;
static hap_char_t power,level,in_use;
int64_t esp_timer_get_time(void){return now;}
bool lh_homekit_store_ok(void){return healthy;}
bool lh_admin_live_slot(uint64_t rev,unsigned slot){return rev==7 && slot==2;}
int hap_get_paired_controller_count(void){return 1;}
int hap_char_update_val(hap_char_t *hc,hap_val_t *v){
    *hc=hc==&level?(size_t)v->i:(size_t)v->b;
    return HAP_SUCCESS;
}
uint8_t lh_hap_observe(const device_t *d,uint8_t *state,uint8_t *brightness){
    assert(d->slot==2);
    ++reads;*state=1;*brightness=42;return 1;
}
uint8_t lh_hap_write(const device_t *d,int16_t state,int16_t brightness){
    assert(d->slot==2);
    ++writes;on=state;percent=brightness;return accepted;
}
int main(void){
    endpoint_t *e=endpoints;
    e->power=&power;e->level=&level;e->device.slot=2;
    count=1;phase=ONLINE;serving=true;revision=7;
    hap_status_t a,b;
    hap_write_data_t changes[]={{.hc=&level,.val.i=63,.status=&a},{.hc=&power,.val.b=true,.status=&b}};
    assert(write_values(changes,2,e,NULL)==HAP_SUCCESS && !a && !b);
    assert(writes==1 && on==1 && percent==63 && power && level==63);
    assert(read_value(&level,&a,e,NULL)==HAP_SUCCESS && !reads);
    now=301000;queued=true;poll_values(NULL);
    assert(paired && !queued && reads==1 && level==42);
    accepted=2;
    assert(write_values(changes,2,e,NULL)==HAP_FAIL && a==HAP_STATUS_RES_BUSY && a==b && level==42);
    accepted=1;healthy=false;
    assert(write_values(changes,2,e,NULL)==HAP_FAIL && a==HAP_STATUS_COMM_ERR && writes==2);
    healthy=true;revision=8;
    assert(write_values(changes,2,e,NULL)==HAP_FAIL && writes==2);
    assert(read_value(&level,&a,e,NULL)==HAP_FAIL && reads==1);
    revision=7;changes[0].val.i=101;
    assert(write_values(changes,1,e,NULL)==HAP_FAIL && a==HAP_STATUS_VAL_INVALID && writes==2);
    e->level=NULL;e->in_use=&in_use;
    assert(write_values(changes,1,e,NULL)==HAP_FAIL && writes==2);
    assert(write_values(changes+1,1,e,NULL)==HAP_SUCCESS && writes==3 && percent==-1 && in_use);
    serving=false;
    assert(write_values(changes+1,1,e,NULL)==HAP_FAIL && writes==3);
    puts("HomeKit SDK callbacks, coalescing, busy state, revision and storage gates passed");
}
