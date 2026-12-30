// The HAP server owns all characteristic updates. No HomeKit locks, network
// requests, or flash access are taken from the managed controller task.
#include "admin.h"
#include "config.h"
#include "homekit.h"
#include "homekit_setup.h"
#include <string.h>
#include "homekit_store.h"
#include "matter.h"
#include "wifi.h"
#include "esp_console.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"
#include <hap.h>
#include <mdns.h>
#include <hap_apple_chars.h>
#include <hap_apple_servs.h>
#include <hap_platform_httpd.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#include "homekit_values.h"

static int identify(hap_acc_t *acc)
{
    puts("HomeKit identify");
    return HAP_SUCCESS;
}

static bool add_endpoint(endpoint_t *e)
{
    device_t *d=&e->device;
    bool outlet=d->profile==3;
    char serial[24];
    for(int i=0;i<8;i++)snprintf(serial+i*2,3,"%02X",d->ieee[i]);
    snprintf(serial+16,8,"-%02X",d->endpoint);
    int aid=hap_get_unique_aid(serial);
    if(aid<2 || !lh_homekit_store_ok())return false;
    hap_acc_cfg_t cfg={.name=d->name,.manufacturer="LightHome",.model=outlet?"Outlet":"Light",
        .serial_num=serial,.fw_rev="1.0",.pv="1.1.0",.identify_routine=identify,
        .cid=outlet?HAP_CID_OUTLET:HAP_CID_LIGHTING};
    hap_acc_t *a=hap_acc_create(&cfg);
    hap_serv_t *s=outlet?hap_serv_outlet_create(false,false):hap_serv_lightbulb_create(false);
    if(!a || !s || hap_serv_add_char(s,hap_char_name_create(d->name))!=HAP_SUCCESS)return false;
    e->power=hap_serv_get_char_by_uuid(s,HAP_CHAR_UUID_ON);
    if(!e->power)return false;
    if(outlet){
        e->in_use=hap_serv_get_char_by_uuid(s,HAP_CHAR_UUID_OUTLET_IN_USE);
        if(!e->in_use)return false;
    }else{
        e->level=hap_char_brightness_create(100);
        if(!e->level || hap_serv_add_char(s,e->level)!=HAP_SUCCESS)return false;
    }
    hap_serv_set_priv(s,e);
    hap_serv_set_read_cb(s,read_value);
    hap_serv_set_write_cb(s,write_values);
    if(hap_acc_add_serv(a,s)!=HAP_SUCCESS)return false;
    hap_add_bridged_accessory(a,aid);
    return true;
}

static atomic_bool expired,reopen;
static void event_received(hap_event_t event,void *data)
{
    if(event==HAP_EVENT_PAIRING_MODE_TIMED_OUT)expired=true;
}

bool lh_homekit_reopen(uint64_t expected)
{
    if(phase!=ONLINE || revision!=expected || !expired || paired ||
       !lh_homekit_store_ok() || lh_admin_pending() || !lh_matter_route_busy())return false;
    reopen=true;
    return true;
}

static void update_server(void *unused)
{
    if(atomic_exchange(&reopen,false) && expired && !hap_get_paired_controller_count() &&
       lh_homekit_store_ok() && lh_wifi_ready() && lh_matter_route_busy()){
        hap_pair_setup_re_enable();
        expired=false;
    }
    poll_values(NULL);
}

static bool start_server(void)
{
    hap_cfg_t options;
    hap_register_event_handler(event_received);
    hap_set_debug_level(HAP_DEBUG_LEVEL_ASSERT);
    if(hap_get_config(&options)!=HAP_SUCCESS)return false;
    options.task_priority=2;
    options.task_stack_size=4096;
    options.max_event_notif_chars=48;
    options.disable_config_num_update=true;
    if(hap_set_config(&options)!=HAP_SUCCESS || hap_init(HAP_TRANSPORT_WIFI)!=HAP_SUCCESS ||
       !lh_homekit_store_ok())return false;
    uint8_t mac[6];
    if(esp_read_mac(mac,ESP_MAC_WIFI_STA)!=ESP_OK)return false;
    char serial[20],version[32];
    snprintf(serial,sizeof(serial),"LH%02X%02X%02X%02X%02X%02X",MAC2STR(mac));
    // HAP advances its configuration number when this composite version changes.
    snprintf(version,sizeof(version),"1.0.%llu",(unsigned long long)revision);
    hap_acc_cfg_t cfg={.name="LightHome",.manufacturer="LightHome",.model="ESP32-C5",
        .serial_num=serial,.fw_rev=version,.pv="1.1.0",.cid=HAP_CID_BRIDGE,.identify_routine=identify};
    hap_acc_t *bridge=hap_acc_create(&cfg);
    if(!bridge)return false;
    hap_add_accessory(bridge);
    for(int i=0;i<count;i++)if(!add_endpoint(&endpoints[i]))return false;
    if(!lh_homekit_store_ok() || hap_start()!=HAP_SUCCESS || !lh_homekit_store_ok())return false;
    char host[24];
    snprintf(host,sizeof(host),"lighthome-%02x%02x%02x",mac[3],mac[4],mac[5]);
    return mdns_hostname_set(host)==ESP_OK;
}

static bool load_devices(void)
{
    uint8_t *buf=malloc(LH_CONFIG_MAX);
    if(!buf)return false;
    int len=lh_config_load(buf,LH_CONFIG_MAX,&revision);
    lh_wipe(buf,LH_CONFIG_MAX);
    free(buf);
    if(len<=0)return false;
    device_t devices[16];
    count=lh_hap_devices(revision,devices,16);
    if(count<0 || count>16)return false;
    for(int i=0;i<count;i++)endpoints[i].device=devices[i];
    return true;
}

// The monitor only queues work. Keep flash, SDK callbacks and all NVS writes
// on internal stacks, and release the startup stack after registration.
static void monitor(void *arg)
{
    httpd_handle_t server=arg;
    while(lh_homekit_store_ok()){
        if(!atomic_exchange(&queued,true) && httpd_queue_work(server,update_server,NULL)!=ESP_OK)
            queued=false;
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    serving=false;
    phase=FAILED;
    // A store failure is terminal until restart. Do not allocate a cleanup
    // task when memory pressure may itself have caused the failure.
    vTaskSuspend(NULL);
}

static atomic_uint projected;
static void worker(void *unused)
{
    int state=lh_homekit_store_status();
    if(state<0)goto fail;
    phase=WAITING;
    while(!lh_wifi_ready() || !lh_matter_route_busy())vTaskDelay(pdMS_TO_TICKS(1000));
    if(!load_devices())goto fail;
    projected=count;
    // A bridge with no accessories still advertises removals. An offline
    // lamp must not block discovery. Each callback checks its own slot.
    bool trial=lh_admin_pending();
    while(!lh_admin_live_revision(revision) || !lh_wifi_ready())vTaskDelay(pdMS_TO_TICKS(1000));
    if(!state){
        phase=EMPTY;
        vTaskDelete(NULL);
        return;
    }
    while(lh_admin_pending())vTaskDelay(pdMS_TO_TICKS(1000));
    // Allow configuration migration after OTA confirmation before advertising
    // an empty list that could drop existing room and automation assignments.
    if(trial && count==0)vTaskDelay(pdMS_TO_TICKS(120000));
    while(!lh_admin_live_revision(revision) || !lh_wifi_ready())vTaskDelay(pdMS_TO_TICKS(1000));
    phase=STARTING;
    if(!start_server())goto fail;
    httpd_handle_t *server=hap_platform_httpd_get_handle();
    if(!server || !*server)goto fail;
    serving=true;
    phase=ONLINE;
    if(xTaskCreateWithCaps(monitor,"hap-monitor",4096,*server,2,NULL,
                           MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)!=pdPASS)goto fail;
    vTaskDelete(NULL);
    return;
fail:
    serving=false;
    if(phase==ONLINE || phase==STARTING)hap_stop();
    phase=FAILED;
    vTaskDelete(NULL);
}

static void launch(void)
{
    phase=CHECKING;
    if(xTaskCreate(worker,"homekit",10240,NULL,2,NULL)!=pdPASS)phase=FAILED;
}

static bool reserve_setup(void)
{
    int expected=EMPTY;
    return !lh_admin_pending() && lh_wifi_ready() && lh_matter_route_busy() &&
        atomic_compare_exchange_strong(&phase,&expected,SETUP);
}

bool lh_homekit_provision(const uint8_t record[404])
{
    if(!reserve_setup())return false;
    char id[5]={0};
    memcpy(id,record,4);
    bool ok=lh_homekit_store_provision(id,record+4,record+20);
    launch();
    return ok;
}

static int setup(int argc,char **argv)
{
    if(argc!=1 || !reserve_setup())return 1;
    bool ok=lh_homekit_setup_prompt();
    launch();
    return ok?0:1;
}

const char *lh_homekit_status(unsigned *devices,bool *connected)
{
    static const char *names[]={"checking","empty","setup","waiting","starting","online","failed"};
    int current=phase;
    *devices=projected;
    *connected=current==ONLINE && paired;
    return current==ONLINE && expired && !*connected ? "expired" : names[current];
}

static int status(int argc,char **argv)
{
    unsigned devices;
    bool connected;
    const char *name=lh_homekit_status(&devices,&connected);
    printf("HomeKit %s endpoints=%u paired=%u\n",name,devices,(unsigned)connected);
    return 0;
}

void lh_homekit_start(void)
{
    const esp_console_cmd_t init={.command="homekit-setup",.help="Provision HomeKit once (hidden input)",.func=setup};
    const esp_console_cmd_t info={.command="homekit-status",.help="HomeKit service state",.func=status};
    if(esp_console_cmd_register(&init)==ESP_OK && esp_console_cmd_register(&info)==ESP_OK)launch();
    else phase=FAILED;
}
