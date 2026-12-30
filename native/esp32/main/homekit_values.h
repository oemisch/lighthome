#pragma once
// Shared with the host callback tests using the pinned SDK declarations.
#include "homekit_store.h"
#include "matter.h"
#include "esp_timer.h"
#include <hap.h>
#include <stdatomic.h>

typedef struct {
    uint16_t aid;
    uint8_t slot, endpoint, profile, ieee[8];
    char name[41];
} device_t;
_Static_assert(sizeof(device_t)==54,"Rust HomeKit projection");
extern int32_t lh_hap_devices(uint64_t revision,device_t *out,size_t cap);
extern uint8_t lh_hap_observe(const device_t *,uint8_t *on,uint8_t *percent);
extern uint8_t lh_hap_write(const device_t *,int16_t on,int16_t percent);

typedef struct {
    device_t device;
    hap_char_t *power,*level,*in_use;
    int64_t settle_until;
} endpoint_t;
static endpoint_t endpoints[16];
static uint64_t revision;
static int count;
static atomic_bool queued,serving,paired;
enum phase { CHECKING, EMPTY, SETUP, WAITING, STARTING, ONLINE, FAILED };
static atomic_int phase=CHECKING;

static bool live(const endpoint_t *e)
{
    return serving && lh_homekit_store_ok() && lh_admin_live_slot(revision,e->device.slot);
}

static hap_status_t status_for(uint8_t result)
{
    return result==1 ? HAP_STATUS_SUCCESS :
           result==2 ? HAP_STATUS_RES_BUSY : HAP_STATUS_COMM_ERR;
}

static hap_status_t refresh(endpoint_t *e)
{
    if(!live(e))return HAP_STATUS_COMM_ERR;
    if(esp_timer_get_time()<e->settle_until)return HAP_STATUS_SUCCESS;
    uint8_t on,percent;
    uint8_t result=lh_hap_observe(&e->device,&on,&percent);
    if(result!=1)return status_for(result);
    hap_val_t power={.b=on},level={.i=percent};
    hap_char_update_val(e->power,&power);
    if(e->level)hap_char_update_val(e->level,&level);
    if(e->in_use)hap_char_update_val(e->in_use,&power);
    return HAP_STATUS_SUCCESS;
}

static int read_value(hap_char_t *hc,hap_status_t *status,void *context,void *request)
{
    endpoint_t *e=context;
    *status=(hc==e->power || hc==e->level || hc==e->in_use) ? refresh(e) : HAP_STATUS_SUCCESS;
    return *status==HAP_STATUS_SUCCESS ? HAP_SUCCESS : HAP_FAIL;
}

static int write_values(hap_write_data_t data[],int n,void *context,void *request)
{
    endpoint_t *e=context;
    int on=-1,percent=-1;
    hap_status_t status=HAP_STATUS_SUCCESS;
    for(int i=0;i<n;i++){
        if(data[i].hc==e->power && on<0)on=data[i].val.b;
        else if(e->level && data[i].hc==e->level && percent<0 &&
                data[i].val.i>=0 && data[i].val.i<=100)percent=data[i].val.i;
        else status=HAP_STATUS_VAL_INVALID;
    }
    if(status==HAP_STATUS_SUCCESS)
        status=live(e)?status_for(lh_hap_write(&e->device,on,percent)):HAP_STATUS_COMM_ERR;
    for(int i=0;i<n;i++)*data[i].status=status;
    if(status!=HAP_STATUS_SUCCESS)return HAP_FAIL;
    // The controller accepted the request. Reconcile against reported state
    // after the transition, including when a physical command supersedes it.
    e->settle_until=esp_timer_get_time()+300000;
    hap_val_t power={.b=on!=0 && percent!=0};
    hap_char_update_val(e->power,&power);
    if(e->in_use)hap_char_update_val(e->in_use,&power);
    if(percent>0 && on!=0){
        hap_val_t level={.i=percent};
        hap_char_update_val(e->level,&level);
    }
    return HAP_SUCCESS;
}

static void poll_values(void *unused)
{
    paired=hap_get_paired_controller_count()>0;
    for(int i=0;i<count;i++)refresh(&endpoints[i]);
    queued=false;
}
