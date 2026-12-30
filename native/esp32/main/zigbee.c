#include "radio_log.h"
#include "zigbee.h"
#include "config.h"
#include "wifi.h"
// Bench-only coordinator. No automatic pairing, device writes or network reset.
// Uses the ESP Zigbee SDK 1.x supported application and ZCL APIs.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdatomic.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_console.h"
#include "esp_coexist.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_partition.h"
#include "esp_zigbee_core.h"
#include "aps/esp_zigbee_aps.h"
#include "platform/esp_zigbee_platform.h"
#include "ha/esp_zigbee_ha_standard.h"
#include "zigbee_watch.h"
#include "motion_sink.h"
#include "zigbee_inventory.h"
#include "zigbee_binding.h"
#include "zigbee_start_policy.h"
#include "matter.h"

#define EP LH_ZIGBEE_ENDPOINT
#define TAG "lh-zigbee"
static atomic_bool started;
static atomic_bool ready;
static atomic_bool sdk_running;
static atomic_bool resume_only;
static lh_join_window_t join_window;
static bool motion_indication(esp_zb_apsde_data_ind_t ind);
static bool motion_armed;
static void air_stop(void);
static void air_install(void);
static bool source_probe;
static int64_t source_until_us; // one just-probed endpoint, consumed by a single bind step
static lh_group_request_t pending_group;
static void group_response(const esp_zb_zcl_groups_operate_group_resp_message_t *response);
static bool remote_probe; // guarded by the Zigbee lock
static atomic_bool remote_cleanup;
static void finish_remote_probe(void);
static bool formation_requested; // stack-task only while running
// Public failure codes, no network identity. Once esp_zb_init has run there
// is no supported deinit API: refuse reinitialization until a deliberate
// reboot, but keep the console and Matter lane alive on SDK errors.
static atomic_uint startup_failure;
enum {ZB_FAIL_ENDPOINT=1,ZB_FAIL_REGISTER,ZB_FAIL_CHANNEL,ZB_FAIL_START,
      ZB_FAIL_LOOP_EXIT,ZB_FAIL_INITIALIZATION,ZB_FAIL_FORMATION,ZB_FAIL_CLOSE,
      ZB_FAIL_NO_SAVED_NETWORK,ZB_FAIL_SIGNAL,ZB_FAIL_LOCAL_LEAVE,ZB_FAIL_UNEXPECTED_FORMATION,
      ZB_FAIL_PARTITIONS,ZB_FAIL_COEX};

static void unavailable(unsigned failure){
    motion_armed=false;air_stop();
    atomic_store(&ready,false);
    formation_requested=false;
    lh_watch_network_ready(false);
    atomic_store(&startup_failure,failure);
    lh_radio_record(LH_ZB_FAILURE,failure,atomic_load(&resume_only));
}

static void begin_bdb(uint8_t mode,unsigned failure){
    esp_err_t err=esp_zb_bdb_start_top_level_commissioning(mode);
    if(err!=ESP_OK){
        unavailable(failure);
        ESP_LOGE(TAG,"Coordinator commissioning failed: %s",esp_err_to_name(err));
    }
}

static void finish_network(void)
{
    formation_requested=false;
    esp_err_t err = esp_zb_bdb_close_network();
    if (err == ESP_OK) {
        source_until_us=0;
        motion_armed=false;air_stop();
        join_window=(lh_join_window_t){0};
        lh_watch_network_ready(true);
        atomic_store(&startup_failure,0);
        atomic_store(&ready,true);
        lh_radio_record(LH_ZIGBEE_READY,esp_zb_get_current_channel(),0);
        ESP_LOGI(TAG, "Coordinator ready (joining closed)");
    } else {
        unavailable(ZB_FAIL_CLOSE);
        ESP_LOGE(TAG, "Could not close joining: %s", esp_err_to_name(err));
    }
}

void esp_zb_app_signal_handler(esp_zb_app_signal_t *signal)
{
    uint32_t *id = signal->p_app_signal;
    if (!id) return;
    if (signal->esp_err_status != ESP_OK) {
        ESP_LOGW(TAG, "Signal %lu failed: %s", (unsigned long)*id, esp_err_to_name(signal->esp_err_status));
        if(*id==ESP_ZB_ZDO_SIGNAL_SKIP_STARTUP||*id==ESP_ZB_BDB_SIGNAL_DEVICE_FIRST_START||
           *id==ESP_ZB_BDB_SIGNAL_DEVICE_REBOOT||*id==ESP_ZB_BDB_SIGNAL_FORMATION||
           *id==ESP_ZB_ZDO_SIGNAL_LEAVE)unavailable(ZB_FAIL_SIGNAL);
        return;
    }

    switch (*id) {
    case ESP_ZB_ZDO_SIGNAL_SKIP_STARTUP:
        // The build option only links the arbiter. The coordinator needs
        // runtime arbitration before enabling continuous 802.15.4 reception.
        if (esp_coex_wifi_i154_enable() != ESP_OK) {
            unavailable(ZB_FAIL_COEX);
            ESP_LOGE(TAG, "Wi-Fi and Zigbee coexistence initialization failed");
            return;
        }
        begin_bdb(ESP_ZB_BDB_MODE_INITIALIZATION,ZB_FAIL_INITIALIZATION);
        break;
    case ESP_ZB_BDB_SIGNAL_DEVICE_FIRST_START:
    case ESP_ZB_BDB_SIGNAL_DEVICE_REBOOT:
        switch(lh_zb_boot_action(atomic_load(&resume_only),esp_zb_bdb_is_factory_new())){
        case LH_ZB_REFUSE:
            unavailable(ZB_FAIL_NO_SAVED_NETWORK);
            ESP_LOGW(TAG,"No saved Zigbee network; automatic formation disabled");
            break;
        case LH_ZB_FORM:
            formation_requested=true;
            begin_bdb(ESP_ZB_BDB_MODE_NETWORK_FORMATION,ZB_FAIL_FORMATION);
            break;
        case LH_ZB_RESTORE:
            finish_network();
            break;
        }
        break;
    case ESP_ZB_BDB_SIGNAL_FORMATION:
        // An unexpected formation signal is not permission to control a new
        // network. Close joining but leave the lane unavailable for review.
        if(!lh_zb_formation_allowed(atomic_load(&resume_only),formation_requested)){
            unavailable(ZB_FAIL_UNEXPECTED_FORMATION);
            esp_err_t err=esp_zb_bdb_close_network();
            ESP_LOGE(TAG,"Unexpected formation; lane disabled, close status: %s",esp_err_to_name(err));
            break;
        }
        formation_requested=false;
        finish_network();
        break;
    case ESP_ZB_ZDO_SIGNAL_DEVICE_ANNCE: {
        const esp_zb_zdo_signal_device_annce_params_t *device = esp_zb_app_signal_get_params(id);
        if (device) lh_join_observe(&join_window,esp_timer_get_time(),device->device_short_addr,device->ieee_addr);
        if (device) ESP_LOGI(TAG, "Bench node announced; short address 0x%04x", device->device_short_addr);
        break;
    }
    case ESP_ZB_ZDO_SIGNAL_LEAVE:
        unavailable(ZB_FAIL_LOCAL_LEAVE);
        break;
    default:
        break;
    }
}

static esp_err_t action(esp_zb_core_action_callback_id_t callback, const void *message)
{
    if (callback == ESP_ZB_CORE_CMD_OPERATE_GROUP_RESP_CB_ID && message) {
        group_response(message);
        return ESP_OK;
    }
    if (callback == ESP_ZB_CORE_CMD_READ_ATTR_RESP_CB_ID && message) {
        const esp_zb_zcl_cmd_read_attr_resp_message_t *response = message;
        if (lh_watch_active()) {
            lh_watch_read_response(response);
            return ESP_OK;
        }
        if (response->info.status != ESP_ZB_ZCL_STATUS_SUCCESS) {
            ESP_LOGW(TAG, "Read response status=%u", response->info.status);
            return ESP_OK;
        }
        if (response->info.cluster == ESP_ZB_ZCL_CLUSTER_ID_ON_OFF) {
            for (const esp_zb_zcl_read_attr_resp_variable_t *v = response->variables; v; v = v->next) {
                if (v->status == ESP_ZB_ZCL_STATUS_SUCCESS &&
                    v->attribute.id == ESP_ZB_ZCL_ATTR_ON_OFF_ON_OFF_ID &&
                    v->attribute.data.type == ESP_ZB_ZCL_ATTR_TYPE_BOOL &&
                    v->attribute.data.value && v->attribute.data.size == 1) {
                    const uint8_t on = *(const uint8_t *)v->attribute.data.value;
                    if (on <= 1) ESP_LOGI(TAG, "OnOff readback: %u", on);
                }
            }
        }
    }
    return ESP_OK;
}

static void zigbee_task(void *arg)
{
    (void)arg;
    // Reserve the coordinator slot immediately, defer radio activity only.
    // The console, station recovery and Matter tasks continue independently.
    for (unsigned elapsed=0;lh_zb_wait_station(atomic_load(&resume_only),lh_wifi_ready(),elapsed);elapsed+=250)
        vTaskDelay(pdMS_TO_TICKS(250));
    esp_zb_cfg_t config = {
        .esp_zb_role = ESP_ZB_DEVICE_TYPE_COORDINATOR,
        .install_code_policy = false, // Standard Zigbee commissioning for consumer lamps.
        .nwk_cfg.zczr_cfg = {.max_children = 16},
    };
    esp_zb_init(&config);
    esp_zb_color_dimmable_switch_cfg_t sw = ESP_ZB_DEFAULT_COLOR_DIMMABLE_SWITCH_CONFIG();
    esp_zb_ep_list_t *endpoints = esp_zb_ep_list_create();
    unsigned failure=ZB_FAIL_ENDPOINT;
    if(!endpoints)goto failed;
    // The standard color switch client lacks a Groups client in SDK 1.x.
    esp_zb_cluster_list_t *clusters=esp_zb_color_dimmable_switch_clusters_create(&sw);
    if(!clusters)goto failed;
    if(!esp_zb_cluster_list_get_cluster(clusters,ESP_ZB_ZCL_CLUSTER_ID_GROUPS,ESP_ZB_ZCL_CLUSTER_CLIENT_ROLE)){
        esp_zb_attribute_list_t *groups=esp_zb_zcl_attr_list_create(ESP_ZB_ZCL_CLUSTER_ID_GROUPS);
        if(!groups || esp_zb_cluster_list_add_groups_cluster(clusters,groups,ESP_ZB_ZCL_CLUSTER_CLIENT_ROLE)!=ESP_OK)
            goto failed;
    }
    esp_zb_endpoint_config_t endpoint={.endpoint=EP,.app_profile_id=ESP_ZB_AF_HA_PROFILE_ID,
        .app_device_id=ESP_ZB_HA_COLOR_DIMMER_SWITCH_DEVICE_ID};
    if(esp_zb_ep_list_add_ep(endpoints,clusters,endpoint)!=ESP_OK)goto failed;
    // Dedicated local On/Off receiver. No lamp writes or application
    // callbacks are attached. Motion inspection remains opt-in.
    esp_zb_on_off_cluster_cfg_t receiver={0};
    esp_zb_cluster_list_t *sink=esp_zb_zcl_cluster_list_create();
    esp_zb_attribute_list_t *onoff=esp_zb_on_off_cluster_create(&receiver);
    esp_zb_endpoint_config_t gateway={.endpoint=LH_MOTION_SINK_EP,.app_profile_id=ESP_ZB_AF_HA_PROFILE_ID,
        .app_device_id=ESP_ZB_HA_HOME_GATEWAY_DEVICE_ID};
    if(!sink || !onoff || esp_zb_cluster_list_add_on_off_cluster(sink,onoff,ESP_ZB_ZCL_CLUSTER_SERVER_ROLE)!=ESP_OK ||
       esp_zb_ep_list_add_ep(endpoints,sink,gateway)!=ESP_OK)goto failed;
    failure=ZB_FAIL_REGISTER;
    if(esp_zb_device_register(endpoints)!=ESP_OK)goto failed;
    esp_zb_core_action_handler_register(action);
    esp_zb_aps_data_indication_handler_register(motion_indication);
    air_install();
    failure=ZB_FAIL_CHANNEL;
    if(esp_zb_set_primary_network_channel_set(ESP_ZB_TRANSCEIVER_ALL_CHANNELS_MASK)!=ESP_OK)goto failed;
    failure=ZB_FAIL_START;
    if(esp_zb_start(false)!=ESP_OK)goto failed;
    atomic_store(&sdk_running,true);
    esp_zb_stack_main_loop();
    failure=ZB_FAIL_LOOP_EXIT;
failed:
    atomic_store(&sdk_running,false);
    unavailable(failure);
    ESP_LOGE(TAG,"Coordinator unavailable (stage %u); deliberate reboot required",failure);
    vTaskDelete(NULL);
}

static esp_err_t zigbee_start(bool resume)
{
    if (atomic_exchange(&started, true)) return ESP_ERR_INVALID_STATE;
    atomic_store(&resume_only,resume);
    atomic_store(&startup_failure,0);
    // The pinned SDK asserts if either DATA_FAT lookup fails.
    if (!esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_FAT, "zb_storage") ||
        !esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_FAT, "zb_fct")) {
        atomic_store(&startup_failure,ZB_FAIL_PARTITIONS);
        atomic_store(&started,false);
        ESP_LOGE(TAG,"Zigbee requires data/fat partitions zb_storage and zb_fct");
        return ESP_ERR_NOT_FOUND;
    }
    esp_zb_platform_config_t platform = {
        .radio_config = {.radio_mode = ZB_RADIO_MODE_NATIVE},
        .host_config = {.host_connection_mode = ZB_HOST_CONNECTION_MODE_NONE},
    };
    esp_err_t status = esp_zb_platform_config(&platform);
    if (status != ESP_OK) {
        atomic_store(&started, false);
        return status;
    }
    if (xTaskCreate(zigbee_task, "zigbee", 8192, NULL, 5, NULL) != pdPASS) {
        atomic_store(&started, false);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t lh_zigbee_start(void) {return zigbee_start(false);}
esp_err_t lh_zigbee_resume(void) {
    esp_err_t result=zigbee_start(true);
    lh_radio_record(LH_ZB_RESUME,result,atomic_load(&startup_failure));
    return result;
}
bool lh_zigbee_started(void) {return atomic_load(&started);}

static int start_command(int argc, char **argv)
{
    (void)argv;
    if (argc != 1) return 1;
    esp_err_t err = lh_zigbee_start();
    printf("zigbee-start: %s\n", esp_err_to_name(err));
    return err != ESP_OK;
}

static int status_command(int argc,char **argv){
    (void)argv;if(argc!=1)return 1;
    unsigned channel=0;
    if (atomic_load(&ready) && esp_zb_lock_acquire(0)) {
        channel=esp_zb_get_current_channel();
        esp_zb_lock_release();
    }
    printf("zigbee_started=%d stack_running=%d network_ready=%d resume_only=%d startup_failure=%u channel=%u\n",
        atomic_load(&started),atomic_load(&sdk_running),atomic_load(&ready),
        atomic_load(&resume_only),atomic_load(&startup_failure),channel);
    return 0;
}

static bool lock_ready(void)
{
    if (!atomic_load(&ready)) {
        puts("Coordinator not ready");
        return false;
    }
    if (!esp_zb_lock_acquire(pdMS_TO_TICKS(1000))) {
        puts("Zigbee stack busy");
        return false;
    }
    if (!atomic_load(&ready)) {
        esp_zb_lock_release();
        return false;
    }
    if(atomic_exchange(&remote_cleanup,false))finish_remote_probe();
    return true;
}

// The SDK enforces the deadline even if the maintenance host disconnects.
// Do not replace an in-progress window or extend it on a retried request.
static esp_err_t open_join_locked(uint64_t revision) {
    if(remote_probe || lh_join_remaining(&join_window,esp_timer_get_time()) || esp_zb_bdb_is_factory_new())
        return ESP_ERR_INVALID_STATE;
    source_until_us=0;
    esp_err_t err=esp_zb_bdb_open_network(60);
    if(err==ESP_OK)join_window=(lh_join_window_t){
        .revision=revision,.until_us=esp_timer_get_time()+60000000LL};
    return err;
}
static int join_command(int argc, char **argv)
{
    (void)argv;
    if (argc != 1 || !lock_ready()) return 1;
    esp_err_t err=open_join_locked(0);
    esp_zb_lock_release();
    printf("60-second lab join window: %s\n", esp_err_to_name(err));
    return err != ESP_OK;
}

bool lh_zigbee_confirm_closed(void) {
    if (!lock_ready()) return false;
    bool ok=!esp_zb_bdb_is_factory_new() && esp_zb_bdb_close_network()==ESP_OK;
    if(ok)join_window.until_us=0;
    esp_zb_lock_release();
    return ok;
}

static int close_command(int argc, char **argv)
{
    (void)argv;
    if (argc != 1 || !lock_ready()) return 1;
    esp_err_t err = esp_zb_bdb_close_network();
    if(err==ESP_OK)join_window.until_us=0;
    esp_zb_lock_release();
    printf("close join window: %s\n", esp_err_to_name(err));
    return err != ESP_OK;
}

static bool number(const char *s, unsigned long min, unsigned long max, unsigned long *out)
{
    char *end;
    errno = 0;
    unsigned long n = strtoul(s, &end, 0);
    if (errno || end == s || *end != '\0' || n < min || n > max) return false;
    *out = n;
    return true;
}

static void match_callback(esp_zb_zdp_status_t status, uint16_t address, uint8_t endpoint, void *ctx)
{
    (void)ctx;
    if (status == ESP_ZB_ZDP_STATUS_SUCCESS)
        ESP_LOGI(TAG, "OnOff endpoint: 0x%04x %u", address, endpoint);
    else ESP_LOGW(TAG, "Match descriptor failed: %u", status);
}

static int find_command(int argc, char **argv)
{
    unsigned long address;
    if (argc != 2 || !number(argv[1], 1, 0xfff7, &address) || !lock_ready()) return 1;
    esp_zb_zdo_match_desc_req_param_t request = {
        .dst_nwk_addr = (uint16_t)address,
        .addr_of_interest = (uint16_t)address,
    };
    esp_zb_zdo_find_on_off_light(&request, match_callback, NULL);
    esp_zb_lock_release();
    return 0;
}

// Inventory is read-only. Check both directions of the SDK address table
// rather than treating a mutable short address as the durable identity.
static bool inventory_identity(uint16_t short_address,uint8_t ieee[8],char text[17])
{
    return esp_zb_ieee_address_by_short(short_address,ieee)==ESP_OK &&
        esp_zb_address_short_by_ieee(ieee)==short_address &&
        lh_zigbee_inventory_identity(ieee,text);
}

static int identify_command(int argc,char **argv)
{
    unsigned long address;
    if(argc!=2 || !number(argv[1],1,0xfff7,&address) || !lock_ready())return 1;
    uint8_t ieee[8];char text[17];
    bool ok=inventory_identity((uint16_t)address,ieee,text);
    esp_zb_lock_release();
    if(ok)printf("Zigbee identity: short=0x%04lx ieee=%s\n",address,text);
    else puts("No consistent identity in local Zigbee address table");
    return !ok;
}

// Public identity tokens bind local inventory observations to this exact
// coordinator/network. Only print them on an explicit inventory request.
static bool network_identity(char coordinator[17],char pan[17]){
    uint8_t ieee[8],extended_pan[8];
    esp_zb_get_long_address(ieee);esp_zb_get_extended_pan_id(extended_pan);
    return lh_zigbee_inventory_identity(ieee,coordinator)&&lh_zigbee_inventory_identity(extended_pan,pan);
}
static int network_identity_command(int argc,char **argv){
    (void)argv;if(argc!=1||lh_matter_route_busy()||!lock_ready())return 1;
    char coordinator[17],pan[17];bool ok=network_identity(coordinator,pan);
    esp_zb_lock_release();
    if(ok)printf("Zigbee network: coordinator=%s pan=%s\n",coordinator,pan);
    return !ok;
}

static int join_result_command(int argc,char **argv){
    (void)argv;
    if(argc!=1 || !lock_ready())return 1;
    uint8_t ieee[8];char text[17];
    if(join_window.ambiguous)puts("join_result=ambiguous");
    else if(!join_window.address)puts("join_result=empty");
    else if(!inventory_identity(join_window.address,ieee,text) || memcmp(ieee,join_window.ieee,8))
        puts("join_result=unresolved");
    else printf("join_result=one short=0x%04x ieee=%s\n",join_window.address,text);
    esp_zb_lock_release();
    return 0;
}

// Queries and callbacks run under the SDK lock. The context is an opaque
// sequence number, never a pointer to a temporary buffer.
static struct {lh_inventory_query_t query;uint16_t address;uint8_t endpoint;uint8_t ieee[8];} inspect;
static lh_inventory_endpoints_t remote_endpoints;
static bool remote_answer;
static void finish_remote_probe(void){
    // Invalidate any late callback and stop only the isolated read lane.
    inspect.query.until_us=0;
    lh_watch_probe_end();
    source_probe=false;
    pending_group=(lh_group_request_t){0};
    remote_probe=false;
}
static bool inspecting(void){return lh_inventory_busy(&inspect.query,esp_timer_get_time());}
// Only the authenticated dispatcher may invoke this interface. Resume never
// forms a replacement network. No status read opens or closes admission.
bool lh_zigbee_admin(uint8_t op,uint64_t revision,lh_zigbee_status_t *out){
    if(!out || !revision || op<19 || op>22)return false;
    *out=(lh_zigbee_status_t){0};
    if(op==20 && lh_zigbee_resume()!=ESP_OK)return false;
    out->started=atomic_load(&started);
    out->failure=atomic_load(&startup_failure);
    if(!atomic_load(&ready))return op==19 || op==20;
    if(!lock_ready())return false;
    bool ok=false;
    if(!atomic_load(&sdk_running) || esp_zb_bdb_is_factory_new())goto done;
    out->channel=esp_zb_get_current_channel();
    if(out->channel<11 || out->channel>26)goto done;
    out->ready=true;
    if(op==21){
        char owner[17],pan[17];
        if(inspecting() || !network_identity(owner,pan) || open_join_locked(revision)!=ESP_OK)goto done;
    }else if(op==22){
        if(esp_zb_bdb_close_network()!=ESP_OK)goto done;
        join_window.until_us=0;
    }
    out->remaining_ms=lh_join_remaining(&join_window,esp_timer_get_time());
    uint8_t ieee[8];char text[17];
    bool resolved=join_window.address && inventory_identity(join_window.address,ieee,text);
    out->result=lh_join_result(&join_window,revision,resolved?ieee:NULL);
    ok=true;
done:
    esp_zb_lock_release();
    return ok;
}

static void inspect_callback(esp_zb_zdp_status_t status,esp_zb_af_simple_desc_1_1_t *desc,void *context)
{
    if(!lh_inventory_finish(&inspect.query,esp_timer_get_time(),(uintptr_t)context))return;
    uint8_t ieee[8];char text[17];
    if(status!=ESP_ZB_ZDP_STATUS_SUCCESS || !desc ||
       desc->endpoint!=inspect.endpoint ||
       !inventory_identity(inspect.address,ieee,text) ||
       memcmp(ieee,inspect.ieee,sizeof(ieee)) ||
       (desc->app_input_cluster_count && !desc->app_cluster_list)) {
        puts("Zigbee inventory failed or identity changed");
        return;
    }
    if(source_probe){
        remote_answer=lh_source_descriptor(&remote_endpoints,inspect.endpoint,desc->app_cluster_list,
            desc->app_input_cluster_count,desc->app_output_cluster_count,
            desc->app_profile_id==ESP_ZB_AF_HA_PROFILE_ID || desc->app_profile_id==ESP_ZB_AF_ZLL_PROFILE_ID);
        return;
    }
    bool on=false,level=false,color=false;
    for(unsigned i=0;i<desc->app_input_cluster_count;i++) {
        // Vendor descriptor is packed; memcpy avoids unaligned access.
        uint16_t cluster;
        memcpy(&cluster,(const uint8_t *)desc->app_cluster_list+2*i,sizeof(cluster));
        on|=cluster==ESP_ZB_ZCL_CLUSTER_ID_ON_OFF;
        level|=cluster==ESP_ZB_ZCL_CLUSTER_ID_LEVEL_CONTROL;
        color|=cluster==ESP_ZB_ZCL_CLUSTER_ID_COLOR_CONTROL;
    }
    if(remote_probe){
        remote_answer=lh_inventory_descriptor(&remote_endpoints,inspect.endpoint,on,level,color);
        return;
    }
    printf("Zigbee endpoint: ieee=%s endpoint=%u onOff=%u level=%u colorCluster=%u\n",
        text,inspect.endpoint,on,level,color);
    puts("Read actual attributes before selecting white profile; color cluster alone is not proof of color-temperature support.");
}
static void endpoints_callback(esp_zb_zdp_status_t status,uint8_t count,uint8_t *list,void *context)
{
    if(!lh_inventory_finish(&inspect.query,esp_timer_get_time(),(uintptr_t)context))return;
    uint8_t ieee[8];char text[17];
    if(status!=ESP_ZB_ZDP_STATUS_SUCCESS || !count || !list ||
       !inventory_identity(inspect.address,ieee,text) ||
       memcmp(ieee,inspect.ieee,sizeof(ieee))) {
        puts("Zigbee endpoint list unavailable or identity changed");
        return;
    }
    if(remote_probe){
        remote_answer=lh_inventory_endpoints(&remote_endpoints,list,count);
        return;
    }
    printf("Zigbee active endpoints: ieee=%s",text);
    for(unsigned i=0;i<count;i++)if(list[i]>=1 && list[i]<=240)printf(" %u",list[i]);
    puts("");
}
static int endpoints_command(int argc,char **argv)
{
    unsigned long address;
    if(argc!=2 || !number(argv[1],1,0xfff7,&address) ||
        lh_matter_route_busy() || !lock_ready())return 1;
    if(remote_probe || inspecting() || lh_watch_active()) {
        esp_zb_lock_release();puts("Stop watches or wait for existing inventory request");return 1;
    }
    char text[17];
    if(!inventory_identity((uint16_t)address,inspect.ieee,text)) {
        esp_zb_lock_release();puts("Unknown Zigbee identity");return 1;
    }
    inspect.address=(uint16_t)address;inspect.endpoint=0;uintptr_t token=lh_inventory_begin(&inspect.query,esp_timer_get_time());
    if(!token){esp_zb_lock_release();return 1;}
    esp_zb_zdo_active_ep_req_param_t req={.addr_of_interest=inspect.address};
    esp_zb_zdo_active_ep_req(&req,endpoints_callback,(void *)token);
    esp_zb_lock_release();
    puts("Read-only Zigbee active endpoint list requested");
    return 0;
}
static int inspect_command(int argc,char **argv)
{
    unsigned long address,endpoint;
    if(argc!=3 || !number(argv[1],1,0xfff7,&address) || !number(argv[2],1,240,&endpoint) ||
        lh_matter_route_busy() || !lock_ready())return 1;
    if(remote_probe || inspecting() || lh_watch_active()) {
        esp_zb_lock_release();
        puts("Stop watches or wait for existing inventory request");
        return 1;
    }
    char text[17];
    if(!inventory_identity((uint16_t)address,inspect.ieee,text)) {
        esp_zb_lock_release();puts("Unknown Zigbee identity");return 1;
    }
    inspect.address=(uint16_t)address;inspect.endpoint=(uint8_t)endpoint;uintptr_t token=lh_inventory_begin(&inspect.query,esp_timer_get_time());
    if(!token){esp_zb_lock_release();return 1;}
    esp_zb_zdo_simple_desc_req_param_t req={.addr_of_interest=inspect.address,.endpoint=inspect.endpoint};
    esp_zb_zdo_simple_desc_req(&req,inspect_callback,(void *)token);
    esp_zb_lock_release();
    puts("Read-only Zigbee endpoint descriptor requested");
    return 0;
}

// Called without the Zigbee lock. The SDK worker owns the reads and the
// caller confirms the identity before using any completed result.
static bool await_probe(uint8_t ieee[8],const char *coordinator,const char *pan,bool *cleaned){
    bool verified=false,ended=false;
    for(unsigned attempt=0;attempt<100;attempt++){
        vTaskDelay(pdMS_TO_TICKS(100));
        if(!atomic_load(&sdk_running))break;
        if(!esp_zb_lock_acquire(pdMS_TO_TICKS(50)))continue;
        lh_managed_reading_t reading={0};
        bool available=atomic_load(&ready)&&lh_watch_probe_snapshot(&reading);
        if(available&&reading.valid&&!reading.busy){
            // Confirm the same stable identity is still resolved at the end;
            // never turn a stale short-address read into migration evidence.
            uint16_t current=esp_zb_address_short_by_ieee(ieee);
            uint8_t actual[8];char observed[17],actual_coordinator[17],actual_pan[17];
            verified=current>0&&current<0xfff8&&inventory_identity(current,actual,observed)&&!memcmp(ieee,actual,8)&&
                network_identity(actual_coordinator,actual_pan)&&!strcmp(coordinator,actual_coordinator)&&!strcmp(pan,actual_pan);
        }
        if(!available||verified){lh_watch_probe_end();ended=true;}
        esp_zb_lock_release();
        if(ended)break;
    }
    if(!ended&&atomic_load(&sdk_running)&&esp_zb_lock_acquire(pdMS_TO_TICKS(1000))){
        lh_watch_probe_end();esp_zb_lock_release();ended=true;
    }
    *cleaned=ended;
    return verified && ended;
}

// The SDK lock protects the static callback destination. No callback retains
// a pointer to the admin connection or its stack. Every step rechecks the
// closed admission result, bidirectional address mapping and network.
static bool same_admission(uint64_t revision,const lh_zigbee_probe_t *result){
    uint8_t ieee[8];char text[17],owner[17],pan[17];
    return remote_probe && !join_window.until_us && join_window.address==inspect.address &&
        inventory_identity(inspect.address,ieee,text) && !memcmp(ieee,inspect.ieee,8) &&
        lh_join_result(&join_window,revision,ieee)==LH_JOIN_ONE &&
        network_identity(owner,pan) && !strcmp(owner,result->coordinator) && !strcmp(pan,result->pan);
}

// Enter and return with the SDK lock held except on lock loss.
static bool query_remote(uint64_t revision,const lh_zigbee_probe_t *result,uint8_t ep,
                         int64_t deadline,bool *locked){
    if(!same_admission(revision,result) || lh_watch_active() || esp_timer_get_time()>=deadline)return false;
    uintptr_t token=lh_inventory_begin(&inspect.query,esp_timer_get_time());
    if(!token)return false;
    remote_answer=false;
    inspect.endpoint=ep;
    if(ep){
        esp_zb_zdo_simple_desc_req_param_t req={.addr_of_interest=inspect.address,.endpoint=ep};
        esp_zb_zdo_simple_desc_req(&req,inspect_callback,(void *)token);
    }else{
        esp_zb_zdo_active_ep_req_param_t req={.addr_of_interest=inspect.address};
        esp_zb_zdo_active_ep_req(&req,endpoints_callback,(void *)token);
    }
    while(inspecting() && esp_timer_get_time()<deadline){
        esp_zb_lock_release();
        vTaskDelay(pdMS_TO_TICKS(40));
        *locked=lock_ready();
        if(!*locked)return false;
    }
    return remote_answer && inspect.query.token==token && same_admission(revision,result);
}

// Include the prior resolved announcement even across configuration
// revisions so the host cannot mistake an old result for a new admission.
bool lh_zigbee_inventory_preflight(lh_zigbee_probe_t *result){
    if(!result || !lock_ready())return false;
    uint8_t ieee[8];
    *result=(lh_zigbee_probe_t){0};
    bool ok=!remote_probe && !inspecting() && !lh_watch_active() &&
        !esp_zb_bdb_is_factory_new() && !lh_join_remaining(&join_window,esp_timer_get_time()) &&
        !join_window.ambiguous && network_identity(result->coordinator,result->pan);
    if(ok && join_window.address){
        ok=inventory_identity(join_window.address,ieee,result->ieee) &&
           !memcmp(ieee,join_window.ieee,8) && strcmp(result->ieee,result->coordinator);
    }
    esp_zb_lock_release();
    return ok;
}

static void release_remote(bool locked){
    if(!locked && atomic_load(&sdk_running))locked=esp_zb_lock_acquire(pdMS_TO_TICKS(1000));
    if(locked){
        finish_remote_probe();
        esp_zb_lock_release();
    }else{
        // Defer cleanup when the stack temporarily owns the lock.
        atomic_store(&remote_cleanup,true);
    }
}

static bool admin_probe(uint64_t revision,lh_zigbee_probe_t *result,bool source){
    if(!revision || !result || !lock_ready())return false;
    bool locked=true,ok=false;
    source_until_us=0;
    if(remote_probe || inspecting() || lh_watch_active() || !join_window.address ||
       lh_join_remaining(&join_window,esp_timer_get_time()) ||
       !inventory_identity(join_window.address,inspect.ieee,result->ieee) ||
       lh_join_result(&join_window,revision,inspect.ieee)!=LH_JOIN_ONE ||
       !network_identity(result->coordinator,result->pan) || !strcmp(result->ieee,result->coordinator) ||
       esp_zb_bdb_close_network()!=ESP_OK){
        esp_zb_lock_release();return false;
    }
    join_window.until_us=0;
    remote_probe=true;
    source_probe=source;
    inspect.address=join_window.address;
    remote_endpoints=(lh_inventory_endpoints_t){0};
    int64_t deadline=esp_timer_get_time()+35000000LL;
    if(!query_remote(revision,result,0,deadline,&locked))goto done;
    for(unsigned i=0;i<remote_endpoints.count;i++){
        if(!query_remote(revision,result,remote_endpoints.list[i],deadline,&locked))goto done;
    }
    result->endpoint=remote_endpoints.selected;
    result->profile=remote_endpoints.profile;
    if(!result->endpoint)goto done;
    if(source){
        source_until_us=esp_timer_get_time()+5000000LL;
        ok=true;
        goto done;
    }
    for(;;){
        if(!same_admission(revision,result) || !lh_watch_probe_begin(inspect.ieee,result->endpoint,result->profile))break;
        esp_zb_lock_release();
        bool cleaned=false;
        bool verified=await_probe(inspect.ieee,result->coordinator,result->pan,&cleaned);
        locked=lock_ready();
        if(!locked || !cleaned || !same_admission(revision,result))break;
        if(verified){ok=true;break;}
        if(result->profile!=4)break;
        result->profile=1; // color cluster without confirmed XY: verify CT independently
    }
done:
    release_remote(locked);
    return ok;
}

bool lh_zigbee_admin_probe(uint64_t revision,lh_zigbee_probe_t *result){
    return admin_probe(revision,result,false);
}

bool lh_zigbee_source_probe(uint64_t revision,lh_zigbee_probe_t *result){
    return admin_probe(revision,result,true);
}

static void bind_response(esp_zb_zdp_status_t status,void *context){
    if(remote_probe && !pending_group.group &&
       lh_inventory_finish(&inspect.query,esp_timer_get_time(),(uintptr_t)context))
        remote_answer=status==ESP_ZB_ZDP_STATUS_SUCCESS;
}

static void group_response(const esp_zb_zcl_groups_operate_group_resp_message_t *response){
    const esp_zb_zcl_cmd_info_t *info=&response->info;
    if(!remote_probe || info->cluster!=ESP_ZB_ZCL_CLUSTER_ID_GROUPS ||
       info->command.id!=ESP_ZB_ZCL_CMD_GROUPS_ADD_GROUP || info->command.is_common ||
       info->command.direction!=ESP_ZB_ZCL_CMD_DIRECTION_TO_CLI || info->dst_endpoint!=EP ||
       info->src_address.addr_type!=ESP_ZB_ZCL_ADDR_TYPE_SHORT)return;
    if(lh_group_response(&pending_group,&inspect.query,esp_timer_get_time(),
        info->src_address.u.short_addr,info->src_endpoint,response->group_id,info->header.tsn))
        remote_answer=info->status==ESP_ZB_ZCL_STATUS_SUCCESS;
}

static bool same_target(uint16_t address,const uint8_t target[8]){
    uint8_t actual[8];char text[17];
    return address && address<0xfff8 && inventory_identity(address,actual,text) && !memcmp(actual,target,8);
}

#include "zigbee_motion.h"

// The dispatcher has just probed the sender and validated the enabled
// destination against the saved topology. One call issues at most one write.
// A timeout has an unknown outcome and must not trigger an automatic retry.
bool lh_zigbee_bind_step(uint64_t revision,const lh_zigbee_probe_t *source,
                         const uint8_t target[8],uint8_t endpoint,uint16_t group,uint16_t cluster,int64_t plan_until_us){
    if(!revision || !source || !target || !endpoint || endpoint>240 ||
       !source->endpoint || source->endpoint>240 || !(source->profile&1))return false;
    bool add=cluster==ESP_ZB_ZCL_CLUSTER_ID_GROUPS;
    if(add){
        if(!group || group>0xfff7)return false;
    }else{
        // The pinned SDK only supports 64-bit destinations for ZDO Bind.
        if(group || !(cluster==ESP_ZB_ZCL_CLUSTER_ID_ON_OFF ||
           (cluster==ESP_ZB_ZCL_CLUSTER_ID_LEVEL_CONTROL && (source->profile&2)) ||
           (cluster==ESP_ZB_ZCL_CLUSTER_ID_COLOR_CONTROL && (source->profile&4))))return false;
    }
    if(!lock_ready())return false;
    int64_t expiry=source_until_us;
    source_until_us=0;
    uint8_t target_ieee[8];
    memcpy(target_ieee,target,8);
    uint16_t address=esp_zb_address_short_by_ieee(target_ieee);
    char text[17];
    if(remote_probe || inspecting() || lh_watch_active() || esp_zb_bdb_is_factory_new() ||
       esp_timer_get_time()>=expiry || !same_target(address,target) || address==join_window.address ||
       !lh_zigbee_inventory_identity(join_window.ieee,text) || strcmp(text,source->ieee) ||
       source->endpoint!=remote_endpoints.selected || source->profile!=remote_endpoints.profile){
        esp_zb_lock_release();
        return false;
    }
    remote_probe=true;
    remote_answer=false;
    bool locked=true,ok=false;
    if(!same_admission(revision,source))goto done;
    uintptr_t token=lh_inventory_begin(&inspect.query,esp_timer_get_time());
    if(!token)goto done;
    // Lock acquisition and address resolution may outlive either deadline.
    int64_t send_at=esp_timer_get_time();
    if(send_at>=plan_until_us || send_at>=expiry)goto done;
    if(add){
        esp_zb_zcl_groups_add_group_cmd_t req={
            .zcl_basic_cmd={.dst_addr_u.addr_short=address,.dst_endpoint=endpoint,.src_endpoint=EP},
            .address_mode=ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT,.group_id=group};
        pending_group=(lh_group_request_t){.address=address,.group=group,.endpoint=endpoint,.token=token};
        pending_group.tsn=esp_zb_zcl_groups_add_group_cmd_req(&req);
    }else{
        esp_zb_zdo_bind_req_param_t req={.req_dst_addr=inspect.address,.src_endp=source->endpoint,
            .cluster_id=cluster,.dst_addr_mode=ESP_ZB_ZDO_BIND_DST_ADDR_MODE_64_BIT_EXTENDED,
            .dst_endp=endpoint};
        memcpy(req.src_address,inspect.ieee,8);
        memcpy(req.dst_address_u.addr_long,target,8);
        esp_zb_zdo_device_bind_req(&req,bind_response,(void *)token);
    }
    while(inspecting()){
        esp_zb_lock_release();
        vTaskDelay(pdMS_TO_TICKS(40));
        locked=lock_ready();
        if(!locked || !same_admission(revision,source) || !same_target(address,target) ||
           lh_watch_active())goto done;
    }
    ok=remote_answer && inspect.query.token==token && same_admission(revision,source) &&
        same_target(address,target);
done:
    release_remote(locked);
    return ok;
}

// Probe actual attributes with the production watch reader, not just cluster
// descriptors. No routes, no lamp writes, no topology/pairing changes.
static int probe_command(int argc,char **argv){
    unsigned long address,endpoint;
    if(argc!=4||!number(argv[1],1,0xfff7,&address)||!number(argv[2],1,240,&endpoint)||lh_matter_route_busy())return 1;
    uint8_t profile=!strcmp(argv[3],"white")?1:!strcmp(argv[3],"level")?2:!strcmp(argv[3],"outlet")?3:!strcmp(argv[3],"rgb")?4:0;
    if(!profile||!lock_ready())return 1;
    uint8_t ieee[8];char text[17],coordinator[17],pan[17];
    bool begun=!remote_probe&&!inspecting()&&!lh_watch_active()&&network_identity(coordinator,pan)&&inventory_identity((uint16_t)address,ieee,text)&&
        lh_watch_probe_begin(ieee,(uint8_t)endpoint,profile);
    esp_zb_lock_release();
    if(!begun){puts("Stop watches or wait for existing inventory request; probe refused");return 1;}
    bool ended=false;
    bool verified=await_probe(ieee,coordinator,pan,&ended);
    if(verified&&ended){
        printf("Zigbee probe: coordinator=%s pan=%s ieee=%s endpoint=%lu profile=%s verified=1\n",coordinator,pan,text,endpoint,argv[3]);return 0;
    }
    puts(ended?"Zigbee probe incomplete; no capability verified":"Zigbee probe cleanup unavailable; lane remains read-only. Stop watches before retrying.");
    return 1;
}

// Re-probe the actual device before proposing an additive configuration.
// Never accept an IEEE address supplied by the console as proof of identity.
static int stage_command(int argc,char **argv){
    unsigned long address,endpoint;
    if(argc!=6 || !*argv[1] || !number(argv[3],1,0xfff7,&address) ||
       !number(argv[4],1,240,&endpoint) || lh_matter_route_busy())return 1;
    for(const char *p=argv[1];*p;p++)if(*p<'0'||*p>'9')return 1;
    errno=0;uint64_t revision=strtoull(argv[1],NULL,10);
    if(errno || revision==UINT64_MAX || !lock_ready())return 1;
    uint8_t ieee[8];char text[17];
    bool ok=!join_window.ambiguous && join_window.address==address &&
        join_window.until_us<=esp_timer_get_time() &&
        inventory_identity((uint16_t)address,ieee,text) && !memcmp(ieee,join_window.ieee,8);
    esp_zb_lock_release();
    if(!ok){puts("No unambiguous closed admission window");return 1;}
    char *args[]={"zigbee-probe",argv[3],argv[4],argv[5]};
    if(probe_command(4,args))return 1;
    if(!lock_ready())return 1;
    uint8_t current[8];char actual[17];
    ok=inventory_identity((uint16_t)address,current,actual) && !memcmp(current,ieee,8);
    esp_zb_lock_release();
    if(!ok)return 1;
    uint8_t profile=!strcmp(argv[5],"white")?1:!strcmp(argv[5],"level")?2:!strcmp(argv[5],"outlet")?3:4;
    return !lh_config_stage_zigbee(revision,text,(uint8_t)endpoint,profile,argv[2]);
}

static int power_command(int argc, char **argv)
{
    // Manual, unicast lab command. Never broadcast or persist a short address.
    unsigned long address, endpoint;
    if (argc != 4 || !number(argv[1], 1, 0xfff7, &address) ||
        !number(argv[2], 1, 240, &endpoint) ||
        (strcmp(argv[3], "on") && strcmp(argv[3], "off") && strcmp(argv[3], "read")) ||
        !lock_ready()) return 1;
    if (remote_probe || lh_watch_active()) {
        esp_zb_lock_release();
        puts("Stop watch or finish inventory before manual power commands");
        return 1;
    }
    if (strcmp(argv[3], "read") == 0) {
        uint16_t attr = ESP_ZB_ZCL_ATTR_ON_OFF_ON_OFF_ID;
        esp_zb_zcl_read_attr_cmd_t request = {0};
        request.zcl_basic_cmd.dst_addr_u.addr_short = (uint16_t)address;
        request.zcl_basic_cmd.dst_endpoint = (uint8_t)endpoint;
        request.zcl_basic_cmd.src_endpoint = EP;
        request.address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
        request.clusterID = ESP_ZB_ZCL_CLUSTER_ID_ON_OFF;
        request.attr_number = 1;
        request.attr_field = &attr;
        uint8_t tsn = esp_zb_zcl_read_attr_cmd_req(&request);
        printf("Read queued; transaction %u\n", tsn);
    } else {
        esp_zb_zcl_on_off_cmd_t request = {0};
        request.zcl_basic_cmd.dst_addr_u.addr_short = (uint16_t)address;
        request.zcl_basic_cmd.dst_endpoint = (uint8_t)endpoint;
        request.zcl_basic_cmd.src_endpoint = EP;
        request.address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
        request.on_off_cmd_id = strcmp(argv[3], "on") == 0 ?
            ESP_ZB_ZCL_CMD_ON_OFF_ON_ID : ESP_ZB_ZCL_CMD_ON_OFF_OFF_ID;
        uint8_t tsn = esp_zb_zcl_on_off_cmd_req(&request);
        printf("Command queued; transaction %u (run read to confirm)\n", tsn);
    }
    esp_zb_lock_release();
    return 0;
}

static int watch_command(int argc, char **argv)
{
    if(lh_matter_route_busy()) return 1;
    unsigned long address, endpoint, position=1;
    if ((argc != 4 && argc != 5) || !number(argv[1], 1, 0xfff7, &address) ||
        !number(argv[2], 1, 240, &endpoint) ||
        (argc==5 && !number(argv[4],1,3,&position)) || !lock_ready()) return 1;
    bool ok = !remote_probe && lh_watch_configure_at((unsigned)position,(uint16_t)address, (uint8_t)endpoint, argv[3]);
    esp_zb_lock_release();
    puts(ok ? "Watch requested; waiting for a full baseline" : "Unknown address or profile");
    return !ok;
}

static int unwatch_command(int argc, char **argv)
{
    (void)argv;
    if (argc != 1 || lh_matter_route_busy() || !lock_ready()) return 1;
    lh_watch_stop();
    esp_zb_lock_release();
    puts("Watch stopped");
    return 0;
}

static int watch_status_command(int argc, char **argv)
{
    (void)argv;
    if (argc != 1 || !lock_ready()) return 1;
    lh_watch_status();
    esp_zb_lock_release();
    return 0;
}

static int wheel_command(int argc, char **argv)
{
    if (argc != 2 || lh_matter_route_busy()) return 1;
    uint16_t endpoint = !strcmp(argv[1], "up") ? 1 :
        !strcmp(argv[1], "down") ? 2 : !strcmp(argv[1], "power") ? 3 : 0;
    if (!endpoint || !lock_ready()) return 1;
    bool ok = lh_watch_wheel(endpoint);
    esp_zb_lock_release();
    puts(ok ? "Synthetic wheel event queued; next full observation will drive Rust rules" :
        "Watch not ready, prior command pending or unsupported input");
    return !ok;
}

void lh_zigbee_register_console(void)
{
    const esp_console_cmd_t commands[] = {
        {.command = "zigbee-start", .help = "Start isolated bench coordinator", .func = start_command},
        {.command = "zigbee-status", .help = "Inspect coordinator startup and network readiness (no secrets)", .func = status_command},
        {.command = "zigbee-join", .help = "Allow test device joins for 60 seconds", .func = join_command},
        {.command = "zigbee-join-result", .help = "Check announcements in last explicit admission window", .func = join_result_command},
        {.command = "zigbee-close", .help = "Close joining now", .func = close_command},
        {.command = "zigbee-find", .help = "Find OnOff server at a just-announced short address", .hint = "0x1234", .func = find_command},
        {.command = "zigbee-identify", .help = "Resolve a bench short address to stable IEEE identity", .hint = "0x1234", .func = identify_command},
        {.command = "zigbee-network-identity", .help = "Read public coordinator and network tokens for isolated migration", .func = network_identity_command},
        {.command = "zigbee-endpoints", .help = "List active endpoints at a known bench address (stopped routing)", .hint = "0x1234", .func = endpoints_command},
        {.command = "zigbee-inspect", .help = "Read endpoint cluster descriptor (stopped routing)", .hint = "0x1234 1", .func = inspect_command},
        {.command = "zigbee-plan", .help = "Recheck and stage one lamp: REVISION ROLE SHORT ENDPOINT PROFILE", .func = stage_command},
        {.command = "zigbee-probe", .help = "Verify actual read-only profile attributes (stopped routing/watches)", .hint = "0x1234 1 white", .func = probe_command},
        {.command = "zigbee-watch", .help = "Select lamp for wheel position 1-3 (white/rgb/level/outlet)", .hint = "0x1234 1 white [position]", .func = watch_command},
        {.command = "zigbee-unwatch", .help = "Disable bench automation", .func = unwatch_command},
        {.command = "zigbee-watch-status", .help = "Inspect current observation/command state", .func = watch_status_command},
        {.command = "zigbee-wheel", .help = "Synthetic single wheel event (up/down/power)", .hint = "up", .func = wheel_command},
        {.command = "zigbee-power", .help = "Manually read/on/off a bench lamp (unicast)", .hint = "0x1234 1 read", .func = power_command},
    };
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i)
        ESP_ERROR_CHECK(esp_console_cmd_register(&commands[i]));
}

// The watch state and Zigbee SDK calls are serialized by the vendor lock.
typedef enum { ROUTE_UNAVAILABLE, ROUTE_LOCKED, ROUTE_BUSY } route_lock_result_t;
static route_lock_result_t route_lock_result(void)
{
    if (!atomic_load(&ready)) return ROUTE_UNAVAILABLE;
    if (!esp_zb_lock_acquire(pdMS_TO_TICKS(50))) return ROUTE_BUSY;
    if (!atomic_load(&ready)) {
        esp_zb_lock_release();
        return ROUTE_UNAVAILABLE;
    }
    return ROUTE_LOCKED;
}
static bool route_lock(void)
{
    return route_lock_result()==ROUTE_LOCKED;
}
bool lh_zigbee_route_begin(uint8_t mask)
{
    if (!route_lock()) return false;
    bool ok=!remote_probe && lh_watch_route_begin(mask);
    esp_zb_lock_release();
    return ok;
}
bool lh_zigbee_route_alive(uint8_t mask)
{
    if (!route_lock()) return false;
    bool ok=lh_watch_route_alive(mask);
    esp_zb_lock_release();
    return ok;
}
bool lh_zigbee_route_batch(const lh_route_input_t *inputs,size_t count)
{
    if (!inputs || count>32 || !route_lock()) return false;
    bool ok=true;
    for (size_t i=0;i<count && ok;++i) {
        const lh_route_input_t *e=&inputs[i];
        ok=lh_watch_route_event(e->endpoint,e->kind,e->number,e->count,e->received);
    }
    if (!ok) lh_watch_route_end();
    esp_zb_lock_release();
    return ok;
}
void lh_zigbee_route_end(void)
{
    // Begin succeeded only after the stack was running; it has no stop API.
    // Wait for the lock so no queued action survives job teardown.
    if (atomic_load(&sdk_running)&&esp_zb_lock_acquire(portMAX_DELAY)) {
        lh_watch_route_end();
        esp_zb_lock_release();
    }
}

bool lh_zigbee_managed_configure(unsigned slot,const uint8_t *ieee,uint8_t endpoint,uint8_t profile){
    if(!route_lock())return false;
    bool ok=!remote_probe && lh_watch_managed_configure(slot,ieee,endpoint,profile);
    esp_zb_lock_release();return ok;
}
bool lh_zigbee_managed_snapshot(unsigned slot,lh_managed_reading_t *out){
    if(!route_lock())return false;
    bool ok=lh_watch_managed_snapshot(slot,out);
    esp_zb_lock_release();return ok;
}
bool lh_zigbee_managed_send(unsigned slot,uint64_t stamp,lh_command_t cmd){
    if(!route_lock())return false;
    bool ok=lh_watch_managed_send(slot,stamp,cmd);
    esp_zb_lock_release();return ok;
}

// Keep the snapshot lock until the caller consumes it, so another writer
// cannot intervene between choosing and queuing an explicit toggle target.
static uint8_t bridge_lock_snapshot(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,
                                    lh_managed_reading_t *reading)
{
    if (!ieee) return LH_ZIGBEE_BRIDGE_UNAVAILABLE;
    route_lock_result_t locked=route_lock_result();
    if (locked==ROUTE_BUSY) return LH_ZIGBEE_BRIDGE_RETRY;
    if (locked!=ROUTE_LOCKED) return LH_ZIGBEE_BRIDGE_UNAVAILABLE;
    uint8_t result=LH_ZIGBEE_BRIDGE_UNAVAILABLE;
    if (lh_watch_managed_bridge_snapshot(slot,ieee,endpoint,reading)) {
        if (reading->valid && !reading->busy) return LH_ZIGBEE_BRIDGE_OK;
        result=LH_ZIGBEE_BRIDGE_RETRY;
    }
    esp_zb_lock_release();
    return result;
}

uint8_t lh_zigbee_bridge_observe(uint32_t slot,const uint8_t *ieee,uint8_t endpoint,bool rgb,uint16_t out[8])
{
    if (!out || !ieee || !atomic_load(&ready)) return LH_ZIGBEE_BRIDGE_UNAVAILABLE;
    if (!esp_zb_lock_acquire(0)) return LH_ZIGBEE_BRIDGE_RETRY;
    uint8_t status=LH_ZIGBEE_BRIDGE_UNAVAILABLE;
    lh_managed_reading_t r;
    lh_rgb_reading_t color={0};
    if (atomic_load(&ready) && lh_watch_managed_bridge_snapshot(slot,ieee,endpoint,&r)) {
        if (r.busy && r.valid) status=LH_ZIGBEE_BRIDGE_RETRY;
        else if (r.valid && (!rgb || lh_watch_managed_rgb_snapshot(slot,ieee,endpoint,&color))) {
            out[0]=r.on; out[1]=r.level; out[2]=color.mode;
            out[3]=color.x; out[4]=color.y; out[5]=r.mired; out[6]=r.min; out[7]=r.max;
            status=LH_ZIGBEE_BRIDGE_OK;
        }
    }
    esp_zb_lock_release();
    return status;
}

uint8_t lh_zigbee_bridge_power_read(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,uint8_t *on)
{
    if (!on) return LH_ZIGBEE_BRIDGE_UNAVAILABLE;
    lh_managed_reading_t reading;
    uint8_t result=bridge_lock_snapshot(slot,ieee,endpoint,&reading);
    if (result==LH_ZIGBEE_BRIDGE_OK) {
        *on=reading.on;
        esp_zb_lock_release();
    }
    return result;
}

uint8_t lh_zigbee_bridge_power_begin(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,
                                     uint8_t operation,uint64_t *ticket,uint8_t *requested_on)
{
    if (!ticket || !requested_on || operation>LH_ZIGBEE_BRIDGE_TOGGLE) return LH_ZIGBEE_BRIDGE_UNAVAILABLE;
    lh_managed_reading_t reading;
    uint8_t result=bridge_lock_snapshot(slot,ieee,endpoint,&reading);
    if (result!=LH_ZIGBEE_BRIDGE_OK) return result;
    bool on=operation==LH_ZIGBEE_BRIDGE_TOGGLE ? !reading.on : operation==LH_ZIGBEE_BRIDGE_SET_ON;
    uint64_t queued=lh_watch_managed_power_begin(slot,ieee,endpoint,reading.stamp,on);
    if (queued) {
        *ticket=queued;
        *requested_on=on;
    }
    esp_zb_lock_release();
    return queued ? LH_ZIGBEE_BRIDGE_OK : LH_ZIGBEE_BRIDGE_WRITE_REJECTED;
}

uint8_t lh_zigbee_bridge_level_read(uint32_t slot,const uint8_t *ieee,uint8_t endpoint,uint8_t *level)
{
    if (!level) return LH_ZIGBEE_BRIDGE_UNAVAILABLE;
    lh_managed_reading_t reading;
    uint8_t result=bridge_lock_snapshot(slot,ieee,endpoint,&reading);
    if (result!=LH_ZIGBEE_BRIDGE_OK) return result;
    if (!lh_watch_managed_dimmable(slot) || reading.level<1 || reading.level>254)
        result=LH_ZIGBEE_BRIDGE_UNAVAILABLE;
    else *level=reading.level;
    esp_zb_lock_release();
    return result;
}

uint8_t lh_zigbee_bridge_level_begin(uint32_t slot,const uint8_t *ieee,uint8_t endpoint,
                                     uint8_t level,uint16_t transition_ds,uint8_t with_on_off,uint64_t *ticket)
{
    if (!ticket || level<1 || level>254 || transition_ds>10 || with_on_off>1) return LH_ZIGBEE_BRIDGE_UNAVAILABLE;
    lh_managed_reading_t reading;
    uint8_t result=bridge_lock_snapshot(slot,ieee,endpoint,&reading);
    if (result!=LH_ZIGBEE_BRIDGE_OK) return result;
    if (!lh_watch_managed_dimmable(slot)) {
        esp_zb_lock_release();
        return LH_ZIGBEE_BRIDGE_UNAVAILABLE;
    }
    // Decide and queue against the same fresh, idle observation under the SDK lock.
    if (!with_on_off && !reading.on) {
        esp_zb_lock_release();
        return LH_ZIGBEE_BRIDGE_IGNORED_OFF;
    }
    uint64_t queued=lh_watch_managed_level_begin(slot,ieee,endpoint,reading.stamp,level,transition_ds,with_on_off);
    if (queued) *ticket=queued;
    esp_zb_lock_release();
    return queued ? LH_ZIGBEE_BRIDGE_OK : LH_ZIGBEE_BRIDGE_WRITE_REJECTED;
}

uint8_t lh_zigbee_bridge_white_read(uint32_t slot,const uint8_t *ieee,uint8_t endpoint,
                                    uint16_t *mired,uint16_t *minimum,uint16_t *maximum,uint8_t *on)
{
    if (!mired || !minimum || !maximum || !on) return LH_ZIGBEE_BRIDGE_UNAVAILABLE;
    lh_managed_reading_t reading;
    uint8_t result=bridge_lock_snapshot(slot,ieee,endpoint,&reading);
    if (result!=LH_ZIGBEE_BRIDGE_OK) return result;
    // The white observation already validated all three attributes together.
    if (!lh_watch_managed_white(slot)) result=LH_ZIGBEE_BRIDGE_UNAVAILABLE;
    else {
        *mired=reading.mired;
        *minimum=reading.min;
        *maximum=reading.max;
        *on=reading.on;
    }
    esp_zb_lock_release();
    return result;
}

uint8_t lh_zigbee_bridge_white_begin(uint32_t slot,const uint8_t *ieee,uint8_t endpoint,
                                     uint16_t mired,uint16_t transition_ds,uint64_t *ticket)
{
    if (!ticket) return LH_ZIGBEE_BRIDGE_UNAVAILABLE;
    lh_managed_reading_t reading;
    uint8_t result=bridge_lock_snapshot(slot,ieee,endpoint,&reading);
    if (result!=LH_ZIGBEE_BRIDGE_OK) return result;
    if (!lh_watch_managed_white(slot)) {
        esp_zb_lock_release();
        return LH_ZIGBEE_BRIDGE_UNAVAILABLE;
    }
    uint64_t queued=lh_watch_managed_white_begin(slot,ieee,endpoint,reading.stamp,mired,transition_ds);
    if (queued) *ticket=queued;
    esp_zb_lock_release();
    return queued ? LH_ZIGBEE_BRIDGE_OK : LH_ZIGBEE_BRIDGE_WRITE_REJECTED;
}

uint8_t lh_zigbee_bridge_rgb_read(uint32_t slot,const uint8_t *ieee,uint8_t endpoint,
                                  uint16_t *x,uint16_t *y,uint16_t *mired,uint16_t *minimum,
                                  uint16_t *maximum,uint8_t *mode,uint8_t *on)
{
    if (!x || !y || !mired || !minimum || !maximum || !mode || !on) return LH_ZIGBEE_BRIDGE_UNAVAILABLE;
    lh_managed_reading_t reading;
    uint8_t result=bridge_lock_snapshot(slot,ieee,endpoint,&reading);
    if (result!=LH_ZIGBEE_BRIDGE_OK) return result;
    lh_rgb_reading_t rgb;
    if (!lh_watch_managed_rgb_snapshot(slot,ieee,endpoint,&rgb)) result=LH_ZIGBEE_BRIDGE_UNAVAILABLE;
    else {
        *x=rgb.x;
        *y=rgb.y;
        *mired=rgb.reading.mired;
        *minimum=rgb.reading.min;
        *maximum=rgb.reading.max;
        *mode=rgb.mode;
        *on=rgb.reading.on;
    }
    esp_zb_lock_release();
    return result;
}

uint8_t lh_zigbee_bridge_rgb_begin(uint32_t slot,const uint8_t *ieee,uint8_t endpoint,
                                   uint8_t mode,uint16_t first,uint16_t second,
                                   uint16_t transition_ds,uint64_t *ticket)
{
    if (!ticket) return LH_ZIGBEE_BRIDGE_UNAVAILABLE;
    lh_managed_reading_t reading;
    uint8_t result=bridge_lock_snapshot(slot,ieee,endpoint,&reading);
    if (result!=LH_ZIGBEE_BRIDGE_OK) return result;
    uint64_t queued=lh_watch_managed_rgb_begin(slot,ieee,endpoint,reading.stamp,mode,first,second,transition_ds);
    if (queued) *ticket=queued;
    esp_zb_lock_release();
    return queued ? LH_ZIGBEE_BRIDGE_OK : LH_ZIGBEE_BRIDGE_WRITE_REJECTED;
}

static uint8_t bridge_ticket_status(unsigned slot,const uint8_t *ieee,uint8_t endpoint,
                                    uint64_t ticket,uint8_t (*lookup)(unsigned,uint64_t))
{
    if (!ieee || !ticket) return LH_ZIGBEE_BRIDGE_TICKET_UNKNOWN;
    route_lock_result_t locked=route_lock_result();
    if (locked==ROUTE_BUSY) return LH_ZIGBEE_BRIDGE_TICKET_LOCK_BUSY;
    if (locked!=ROUTE_LOCKED) return LH_ZIGBEE_BRIDGE_TICKET_UNKNOWN;
    uint8_t status=LH_ZIGBEE_BRIDGE_TICKET_UNKNOWN;
    if (lh_watch_managed_matches(slot,ieee,endpoint)) {
        switch (lookup(slot,ticket)) {
        case LH_WRITE_PENDING: status=LH_ZIGBEE_BRIDGE_TICKET_PENDING; break;
        case LH_WRITE_CONFIRMED: status=LH_ZIGBEE_BRIDGE_TICKET_CONFIRMED; break;
        case LH_WRITE_FAILED: status=LH_ZIGBEE_BRIDGE_TICKET_FAILED; break;
        }
    }
    esp_zb_lock_release();
    return status;
}

uint8_t lh_zigbee_bridge_power_status(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,uint64_t ticket)
{
    return bridge_ticket_status(slot,ieee,endpoint,ticket,lh_watch_managed_power_status);
}
uint8_t lh_zigbee_bridge_level_status(uint32_t slot,const uint8_t *ieee,uint8_t endpoint,uint64_t ticket)
{
    return bridge_ticket_status(slot,ieee,endpoint,ticket,lh_watch_managed_level_status);
}
uint8_t lh_zigbee_bridge_white_status(uint32_t slot,const uint8_t *ieee,uint8_t endpoint,uint64_t ticket)
{
    return bridge_ticket_status(slot,ieee,endpoint,ticket,lh_watch_managed_white_status);
}

uint8_t lh_zigbee_bridge_rgb_status(uint32_t slot,const uint8_t *ieee,uint8_t endpoint,uint64_t ticket)
{
    return bridge_ticket_status(slot,ieee,endpoint,ticket,lh_watch_managed_rgb_status);
}

void lh_zigbee_managed_stop(void){
    if(atomic_load(&sdk_running)&&esp_zb_lock_acquire(portMAX_DELAY)){
        motion_route_stop();
        lh_watch_managed_stop();
        esp_zb_lock_release();
    }
}
