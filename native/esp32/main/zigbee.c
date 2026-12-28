#include "zigbee.h"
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
#include "esp_log.h"
#include "esp_zigbee_core.h"
#include "platform/esp_zigbee_platform.h"
#include "ha/esp_zigbee_ha_standard.h"
#include "zigbee_watch.h"
#include "zigbee_inventory.h"
#include "zigbee_start_policy.h"
#include "matter.h"

#define EP LH_ZIGBEE_ENDPOINT
#define TAG "lh-zigbee"
static atomic_bool started;
static atomic_bool ready;
static atomic_bool sdk_running;
static atomic_bool resume_only;
static bool formation_requested; // stack-task only while running
// Public failure codes, no network identity. Once esp_zb_init has run there
// is no supported deinit API: refuse reinitialization until a deliberate
// reboot, but keep the console and Matter lane alive on SDK errors.
static atomic_uint startup_failure;
enum {ZB_FAIL_ENDPOINT=1,ZB_FAIL_REGISTER,ZB_FAIL_CHANNEL,ZB_FAIL_START,
      ZB_FAIL_LOOP_EXIT,ZB_FAIL_INITIALIZATION,ZB_FAIL_FORMATION,ZB_FAIL_CLOSE,
      ZB_FAIL_NO_SAVED_NETWORK,ZB_FAIL_SIGNAL,ZB_FAIL_LOCAL_LEAVE,ZB_FAIL_UNEXPECTED_FORMATION};

static void unavailable(unsigned failure){
    atomic_store(&ready,false);
    formation_requested=false;
    lh_watch_network_ready(false);
    atomic_store(&startup_failure,failure);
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
        lh_watch_network_ready(true);
        atomic_store(&startup_failure,0);
        atomic_store(&ready,true);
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
    esp_zb_cfg_t config = {
        .esp_zb_role = ESP_ZB_DEVICE_TYPE_COORDINATOR,
        .install_code_policy = false, // Standard Zigbee commissioning for consumer lamps.
        .nwk_cfg.zczr_cfg = {.max_children = 16},
    };
    esp_zb_init(&config);
    esp_zb_color_dimmable_switch_cfg_t sw = ESP_ZB_DEFAULT_COLOR_DIMMABLE_SWITCH_CONFIG();
    esp_zb_ep_list_t *endpoints = esp_zb_color_dimmable_switch_ep_create(EP, &sw);
    unsigned failure=ZB_FAIL_ENDPOINT;
    if(!endpoints)goto failed;
    failure=ZB_FAIL_REGISTER;
    if(esp_zb_device_register(endpoints)!=ESP_OK)goto failed;
    esp_zb_core_action_handler_register(action);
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
esp_err_t lh_zigbee_resume(void) {return zigbee_start(true);}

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
    printf("zigbee_started=%d stack_running=%d network_ready=%d resume_only=%d startup_failure=%u\n",
        atomic_load(&started),atomic_load(&sdk_running),atomic_load(&ready),
        atomic_load(&resume_only),atomic_load(&startup_failure));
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
    return true;
}

static int join_command(int argc, char **argv)
{
    (void)argv;
    if (argc != 1 || !lock_ready()) return 1;
    esp_err_t err = esp_zb_bdb_open_network(60);
    esp_zb_lock_release();
    printf("60-second lab join window: %s\n", esp_err_to_name(err));
    return err != ESP_OK;
}

static int close_command(int argc, char **argv)
{
    (void)argv;
    if (argc != 1 || !lock_ready()) return 1;
    esp_err_t err = esp_zb_bdb_close_network();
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

// One in-flight descriptor query. The SDK owns the callback lifetime; no
// reusable heap context or secret material. If the callback never arrives,
// the stopped inventory command remains busy until board restart.
static struct {bool pending;uint16_t address;uint8_t endpoint;uint8_t ieee[8];} inspect;
static void inspect_callback(esp_zb_zdp_status_t status,esp_zb_af_simple_desc_1_1_t *desc,void *context)
{
    (void)context;
    if(!inspect.pending)return;
    inspect.pending=false;
    uint8_t ieee[8];char text[17];
    if(status!=ESP_ZB_ZDP_STATUS_SUCCESS || !desc ||
       desc->endpoint!=inspect.endpoint ||
       !inventory_identity(inspect.address,ieee,text) ||
       memcmp(ieee,inspect.ieee,sizeof(ieee)) ||
       (desc->app_input_cluster_count && !desc->app_cluster_list)) {
        puts("Zigbee inventory failed or identity changed");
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
    printf("Zigbee endpoint: ieee=%s endpoint=%u onOff=%u level=%u colorCluster=%u\n",
        text,inspect.endpoint,on,level,color);
    puts("Read actual attributes before selecting white profile; color cluster alone is not proof of color-temperature support.");
}
static void endpoints_callback(esp_zb_zdp_status_t status,uint8_t count,uint8_t *list,void *context)
{
    (void)context;
    if(!inspect.pending)return;
    inspect.pending=false;
    uint8_t ieee[8];char text[17];
    if(status!=ESP_ZB_ZDP_STATUS_SUCCESS || !count || !list ||
       !inventory_identity(inspect.address,ieee,text) ||
       memcmp(ieee,inspect.ieee,sizeof(ieee))) {
        puts("Zigbee endpoint list unavailable or identity changed");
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
    if(inspect.pending || lh_watch_active()) {
        esp_zb_lock_release();puts("Stop watches or wait for existing inventory request");return 1;
    }
    char text[17];
    if(!inventory_identity((uint16_t)address,inspect.ieee,text)) {
        esp_zb_lock_release();puts("Unknown Zigbee identity");return 1;
    }
    inspect.address=(uint16_t)address;inspect.endpoint=0;inspect.pending=true;
    esp_zb_zdo_active_ep_req_param_t req={.addr_of_interest=inspect.address};
    esp_zb_zdo_active_ep_req(&req,endpoints_callback,NULL);
    esp_zb_lock_release();
    puts("Read-only Zigbee active endpoint list requested");
    return 0;
}
static int inspect_command(int argc,char **argv)
{
    unsigned long address,endpoint;
    if(argc!=3 || !number(argv[1],1,0xfff7,&address) || !number(argv[2],1,240,&endpoint) ||
        lh_matter_route_busy() || !lock_ready())return 1;
    if(inspect.pending || lh_watch_active()) {
        esp_zb_lock_release();
        puts("Stop watches or wait for existing inventory request");
        return 1;
    }
    char text[17];
    if(!inventory_identity((uint16_t)address,inspect.ieee,text)) {
        esp_zb_lock_release();puts("Unknown Zigbee identity");return 1;
    }
    inspect.address=(uint16_t)address;inspect.endpoint=(uint8_t)endpoint;inspect.pending=true;
    esp_zb_zdo_simple_desc_req_param_t req={.addr_of_interest=inspect.address,.endpoint=inspect.endpoint};
    esp_zb_zdo_simple_desc_req(&req,inspect_callback,NULL);
    esp_zb_lock_release();
    puts("Read-only Zigbee endpoint descriptor requested");
    return 0;
}

// Probe actual attributes with the production watch reader, not just cluster
// descriptors. No routes, no lamp writes, no topology/pairing changes.
static int probe_command(int argc,char **argv){
    unsigned long address,endpoint;
    if(argc!=4||!number(argv[1],1,0xfff7,&address)||!number(argv[2],1,240,&endpoint)||lh_matter_route_busy())return 1;
    uint8_t profile=!strcmp(argv[3],"white")?1:!strcmp(argv[3],"level")?2:!strcmp(argv[3],"outlet")?3:0;
    if(!profile||!lock_ready())return 1;
    uint8_t ieee[8];char text[17],coordinator[17],pan[17];
    bool begun=!inspect.pending&&!lh_watch_active()&&network_identity(coordinator,pan)&&inventory_identity((uint16_t)address,ieee,text)&&
        lh_watch_probe_begin(ieee,(uint8_t)endpoint,profile);
    esp_zb_lock_release();
    if(!begun){puts("Stop watches or wait for existing inventory request; probe refused");return 1;}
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
    if(verified&&ended){
        printf("Zigbee probe: coordinator=%s pan=%s ieee=%s endpoint=%lu profile=%s verified=1\n",coordinator,pan,text,endpoint,argv[3]);return 0;
    }
    puts(ended?"Zigbee probe incomplete; no capability verified":"Zigbee probe cleanup unavailable; lane remains read-only. Stop watches before retrying.");
    return 1;
}

static int power_command(int argc, char **argv)
{
    // Manual, unicast lab command. Never broadcast or persist a short address.
    unsigned long address, endpoint;
    if (argc != 4 || !number(argv[1], 1, 0xfff7, &address) ||
        !number(argv[2], 1, 240, &endpoint) ||
        (strcmp(argv[3], "on") && strcmp(argv[3], "off") && strcmp(argv[3], "read")) ||
        !lock_ready()) return 1;
    if (lh_watch_active()) {
        esp_zb_lock_release();
        puts("Stop watch before manual power commands");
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
    bool ok = lh_watch_configure_at((unsigned)position,(uint16_t)address, (uint8_t)endpoint, argv[3]);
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
        {.command = "zigbee-close", .help = "Close joining now", .func = close_command},
        {.command = "zigbee-find", .help = "Find OnOff server at a just-announced short address", .hint = "0x1234", .func = find_command},
        {.command = "zigbee-identify", .help = "Resolve a bench short address to stable IEEE identity", .hint = "0x1234", .func = identify_command},
        {.command = "zigbee-network-identity", .help = "Read public coordinator and network tokens for isolated migration", .func = network_identity_command},
        {.command = "zigbee-endpoints", .help = "List active endpoints at a known bench address (stopped routing)", .hint = "0x1234", .func = endpoints_command},
        {.command = "zigbee-inspect", .help = "Read endpoint cluster descriptor (stopped routing)", .hint = "0x1234 1", .func = inspect_command},
        {.command = "zigbee-probe", .help = "Verify actual read-only profile attributes (stopped routing/watches)", .hint = "0x1234 1 white", .func = probe_command},
        {.command = "zigbee-watch", .help = "Select lamp for wheel position 1-3 (white/level/outlet)", .hint = "0x1234 1 white [position]", .func = watch_command},
        {.command = "zigbee-unwatch", .help = "Disable bench automation", .func = unwatch_command},
        {.command = "zigbee-watch-status", .help = "Inspect current observation/command state", .func = watch_status_command},
        {.command = "zigbee-wheel", .help = "Synthetic single wheel event (up/down/power)", .hint = "up", .func = wheel_command},
        {.command = "zigbee-power", .help = "Manually read/on/off a bench lamp (unicast)", .hint = "0x1234 1 read", .func = power_command},
    };
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i)
        ESP_ERROR_CHECK(esp_console_cmd_register(&commands[i]));
}

// The watch state is serialized by the vendor stack lock. These functions
// never perform network I/O; commands are emitted by the Zigbee scheduler.
static bool route_lock(void) {
    if (!atomic_load(&ready) || !esp_zb_lock_acquire(pdMS_TO_TICKS(50))) return false;
    if (!atomic_load(&ready)) { esp_zb_lock_release(); return false; }
    return true;
}
bool lh_zigbee_route_begin(uint8_t mask)
{
    if (!route_lock()) return false;
    bool ok=lh_watch_route_begin(mask);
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
    bool ok=lh_watch_managed_configure(slot,ieee,endpoint,profile);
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
void lh_zigbee_managed_stop(void){
    if(atomic_load(&sdk_running)&&esp_zb_lock_acquire(portMAX_DELAY)){
        lh_watch_managed_stop();
        esp_zb_lock_release();
    }
}
