#include "radio_log.h"
#include "wifi.h"
#include "zigbee.h"
#define LAB_RESUME_KEY "zb_resume"
#include "esp_heap_caps.h"
#include "matter.h"
#include "thread_route.h"
#include "wifi_recovery_policy.h"
#include <stdio.h>
#include <string.h>
#include <stdatomic.h>
#include "esp_console.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/nd6.h"
#include "lwip/tcpip.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#define LAB_WIFI_NS "lh_wifi_lab"
#define LAB_WIFI_KEY "station_v1"
#define RECOVERY_POLL_MS 250u
_Static_assert(sizeof(lh_wifi_credentials_t)==99,"station_v1 layout");

static esp_netif_t *station;
static atomic_bool started, associated, ip_ready;
static atomic_uint station_scope, disconnect_reason, disconnect_events;
static SemaphoreHandle_t station_lock;
static TaskHandle_t recovery_task;
// All driver lifecycle operations and the recovery state are serialized here.
static bool driver_running;
static uint8_t requested_band, active_band;
static esp_err_t last_connect_error;
static unsigned timeouts;
static atomic_uchar last_channel;
static uint8_t configured_hint;
static lh_wifi_recovery_t recovery;
static unsigned attempt_events, connection_attempts, recovery_restarts, recovery_errors;
static lh_ip6_recovery_t ip6_recovery;
static lh_router_refresh_t router_refresh;
static atomic_bool missing_route;
void lh_wifi_missing_route(void) { atomic_store(&missing_route,true); }
static atomic_uint solicit_runs;

// The first RA (for example from a Thread border router) can end lwIP's
// solicitation burst before the other routers have supplied all IPv6 prefixes.
// Resolve by current interface index on the TCP/IP thread, never retain a
// netif pointer across a station stop.
static void solicit_router(void *ctx) {
    unsigned index=(unsigned)(uintptr_t)ctx;
    if (!lh_wifi_ready() || index!=station_scope || !index || index>UINT8_MAX) return;
    struct netif *iface=netif_get_by_index((u8_t)index);
    if (iface && netif_is_up(iface) && netif_is_link_up(iface)) {
        nd6_restart_netif(iface);
        lh_radio_record(LH_ROUTER_REFRESH,index,0);
        atomic_fetch_add(&solicit_runs,1);
    }
}

static void connected(void *arg, esp_event_base_t base, int32_t event, void *data) {
    (void)arg; (void)base;
    switch (event) {
    case WIFI_EVENT_STA_START: lh_radio_record(LH_STA_START,0,0); break;
    case WIFI_EVENT_STA_STOP: lh_radio_record(LH_STA_STOP,0,0); break;
    case WIFI_EVENT_STA_BEACON_TIMEOUT: lh_radio_record(LH_BEACON_TIMEOUT,0,0); break;
    case WIFI_EVENT_STA_CONNECTED: {
        const wifi_event_sta_connected_t *e=data;
        if(e) {
            last_channel=e->channel;
            lh_radio_record(LH_ASSOCIATED,e->channel,e->authmode);
        }
        break;
    }
    case WIFI_EVENT_STA_DISCONNECTED: {
        const wifi_event_sta_disconnected_t *e=data;
        if(e) lh_radio_record(LH_DISCONNECTED,e->reason,e->rssi);
        break;
    }
    case WIFI_EVENT_HOME_CHANNEL_CHANGE: {
        const wifi_event_home_channel_change_t *e=data;
        if(e) lh_radio_record(LH_CHANNEL,e->old_chan,e->new_chan);
        break;
    }
    case WIFI_EVENT_SCAN_DONE: {
        const wifi_event_sta_scan_done_t *e=data;
        if(e) lh_radio_record(LH_SCAN,e->status,e->number);
        break;
    }
    case WIFI_EVENT_STA_AUTHMODE_CHANGE: {
        const wifi_event_sta_authmode_change_t *e=data;
        if(e) lh_radio_record(LH_AUTHMODE,e->old_mode,e->new_mode);
        break;
    }
    default: break;
    }
    if (event==WIFI_EVENT_STA_CONNECTED) {
        if (started) {
            disconnect_reason=0;
            associated=true;
        }
    } else if (event==WIFI_EVENT_STA_DISCONNECTED || event==WIFI_EVENT_STA_STOP) {
        associated=false;
        ip_ready=false;
        if (event==WIFI_EVENT_STA_DISCONNECTED && started) {
            if (data) disconnect_reason=((const wifi_event_sta_disconnected_t *)data)->reason;
            atomic_fetch_add(&disconnect_events,1);
        }
    } else {
        return;
    }
    xTaskNotifyGive(recovery_task);
}

bool lh_wifi_ready(void) {
    return started && associated && ip_ready;
}

void lh_wifi_reconnect(void) {
    // Managed Matter may also request recovery. The worker keeps the same
    // cadence and prevents parallel esp_wifi_connect() calls.
    if (started) xTaskNotifyGive(recovery_task);
}

unsigned lh_wifi_scope(void) {
    return station_scope;
}

// Resolve the current station on the TCP/IP thread. Never retain its pointer
// or advertise tentative addresses. The caller supplies capacity in addresses.
typedef struct {
    uint8_t *addresses;
    size_t capacity, count;
    unsigned scope, generation;
} bridge_snapshot_t;

static void bridge_snapshot(void *arg) {
    bridge_snapshot_t *out=arg;
    if (!lh_wifi_ready() || !out->scope || out->scope>UINT8_MAX ||
        station_scope!=out->scope || disconnect_events!=out->generation) return;
    struct netif *iface=netif_get_by_index((uint8_t)out->scope);
    if (!iface || !netif_is_up(iface)) return;
    for (int i=0; i<LWIP_IPV6_NUM_ADDRESSES; ++i) {
        if (!ip6_addr_ispreferred(netif_ip6_addr_state(iface,i))) continue;
        if (out->count==out->capacity) {out->count=0; return;}
        memcpy(out->addresses+16*out->count++, netif_ip6_addr(iface,i)->addr,16);
    }
}

size_t lh_bridge_snapshot(uint8_t *addresses,size_t capacity,unsigned *scope,unsigned *generation) {
    bridge_snapshot_t out={.addresses=addresses,.capacity=capacity,
                           .scope=station_scope,.generation=disconnect_events};
    if (!lh_wifi_ready() || tcpip_callback_wait(bridge_snapshot,&out)!=ERR_OK ||
        !lh_wifi_ready() || station_scope!=out.scope || disconnect_events!=out.generation) return 0;
    *scope=out.scope;
    *generation=out.generation;
    return out.count;
}

static esp_err_t start_radio(void) {
    if (driver_running) {
        esp_err_t err=esp_wifi_stop();
        if (err!=ESP_OK) return err;
        driver_running=false;
    }
    esp_err_t err=esp_wifi_start();
    if (err!=ESP_OK) return err;
    driver_running=true;
    // Station configuration survives stop/start while the driver remains
    // initialized; ESP-IDF requires band selection after each start.
    err=esp_wifi_set_band_mode(active_band==1 ? WIFI_BAND_MODE_5G_ONLY :
                               active_band==2 ? WIFI_BAND_MODE_2G_ONLY : WIFI_BAND_MODE_AUTO);
    if (err!=ESP_OK && esp_wifi_stop()==ESP_OK) driver_running=false;
    return err;
}

static void check_link_local(uint64_t now) {
    esp_ip6_addr_t address;
    // ESP-IDF re-adds the same netif on a station restart, which can assign
    // a new lwIP index. Publish it before reporting IPv6 readiness again.
    station_scope=esp_netif_get_netif_impl_index(station);
    ip_ready=esp_netif_is_netif_up(station) &&
             esp_netif_get_ip6_linklocal(station,&address)==ESP_OK;
    if (ip_ready && lh_router_due(&router_refresh,now,atomic_exchange(&missing_route,false))) {
        if (tcpip_try_callback(solicit_router,(void *)(uintptr_t)station_scope)!=ERR_OK)
            ++recovery_errors;
    }
    lh_ip6_action_t action=lh_ip6_next(&ip6_recovery,now,associated,ip_ready);
    if (action==LH_IP6_CREATE) {
        esp_err_t err=esp_netif_create_ip6_linklocal(station);
        lh_radio_record(LH_IP6_REQUEST,err,ip6_recovery.attempts);
        if (err!=ESP_OK) ++recovery_errors;
    } else if (action==LH_IP6_REASSOCIATE && associated) {
        // The address can become usable at the deadline. The normal Wi-Fi
        // disconnect event and retry worker own the subsequent reconnect.
        if (esp_netif_is_netif_up(station) &&
            esp_netif_get_ip6_linklocal(station,&address)==ESP_OK) return;
        esp_err_t err=esp_wifi_disconnect();
        uint64_t waited=now-ip6_recovery.missing_since_ms;
        lh_radio_record(LH_IP6_RECOVER,err,waited>INT32_MAX?INT32_MAX:(int)waited);
        if (err!=ESP_OK) ++recovery_errors;
    }
}

static esp_err_t select_scan(void) {
    uint8_t hint=lh_wifi_reconnect_hint(last_channel,active_band,recovery.failures);
    if (configured_hint==hint) return ESP_OK;
    wifi_config_t cfg={0};
    esp_err_t err=esp_wifi_get_config(WIFI_IF_STA,&cfg);
    if (err==ESP_OK) {
        cfg.sta.channel=hint;
        cfg.sta.scan_method=hint?WIFI_FAST_SCAN:WIFI_ALL_CHANNEL_SCAN;
        cfg.sta.failure_retry_cnt=hint?0:1;
        err=esp_wifi_set_config(WIFI_IF_STA,&cfg);
        if (err==ESP_OK) configured_hint=hint;
    }
    lh_wipe(&cfg,sizeof(cfg));
    lh_radio_record(LH_SCAN_HINT,err,hint);
    return err;
}

static void recover_station(void *arg) {
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE,started?pdMS_TO_TICKS(RECOVERY_POLL_MS):portMAX_DELAY);
        if (!started || xSemaphoreTake(station_lock,0)!=pdTRUE) continue;
        if (!started) {
            xSemaphoreGive(station_lock);
            continue;
        }
        uint64_t now=esp_timer_get_time()/1000u;
        unsigned events=disconnect_events;
        lh_wifi_recovery_action_t action=lh_wifi_recovery_next(&recovery,now,associated,
                                                              events!=attempt_events);
        if (associated) {
            check_link_local(now);
        } else {
            ip_ready=false;
            (void)lh_ip6_next(&ip6_recovery,now,false,false);
            router_refresh=(lh_router_refresh_t){0};
            atomic_store(&missing_route,false);
        }
        static bool had_link,had_global;
        static unsigned known_routes;
        esp_ip6_addr_t address;
        bool link=lh_wifi_ready();
        bool global=link && esp_netif_get_ip6_global(station,&address)==ESP_OK;
        unsigned routes=lh_thread_route_count();
        if (link!=had_link) lh_radio_record(LH_LINK_LOCAL,link,station_scope);
        if (global!=had_global) lh_radio_record(LH_GLOBAL_IP,global,0);
        if (routes!=known_routes) lh_radio_record(LH_ROUTES,routes,0);
        had_link=link; had_global=global; known_routes=routes;
        switch (action) {
        case LH_WIFI_CONNECT:
            attempt_events=events;
            ++connection_attempts;
            last_connect_error=select_scan();
            if (last_connect_error==ESP_OK) last_connect_error=esp_wifi_connect();
            lh_radio_record(LH_CONNECT,last_connect_error,active_band);
            lh_radio_record(LH_HEAP,heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT),
                            heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT));
            lh_wifi_recovery_connect_result(&recovery,now,last_connect_error==ESP_OK);
            break;
        case LH_WIFI_CANCEL_CONNECT:
            ++timeouts;
            lh_wifi_scan_stalled(&recovery,active_band,configured_hint,lh_zigbee_started());
            // A station can associate just as the attempt deadline expires.
            if (!associated) {
                wifi_ap_record_t ap;
                if (esp_wifi_sta_get_ap_info(&ap)!=ESP_OK) lh_radio_record(LH_CANCEL,esp_wifi_disconnect(),connection_attempts);
            }
            break;
        case LH_WIFI_STOP_DRIVER: {
            // The association event can still be queued. Check the driver
            // before stopping and never restart an active association.
            wifi_ap_record_t ap;
            if (associated) break;
            if (esp_wifi_sta_get_ap_info(&ap)==ESP_OK) {
                disconnect_reason=0;
                associated=true;
                break;
            }
            esp_err_t err=esp_wifi_stop();
            if (err==ESP_OK) {
                driver_running=false;
                ++recovery_restarts;
                active_band=lh_wifi_next_band(requested_band,active_band);
            } else {
                ++recovery_errors;
                ESP_LOGW("lh_wifi","Station recovery stop failed: %s",esp_err_to_name(err));
            }
            lh_radio_record(LH_DRIVER_STOP,err,recovery_restarts);
            lh_wifi_recovery_stop_result(&recovery,esp_timer_get_time()/1000u,err==ESP_OK);
            break;
        }
        case LH_WIFI_START_DRIVER: {
            esp_err_t err=start_radio();
            if (err!=ESP_OK) {
                ++recovery_errors;
                ESP_LOGW("lh_wifi","Station recovery start failed: %s",esp_err_to_name(err));
            }
            lh_radio_record(LH_DRIVER_START,err,active_band);
            lh_wifi_recovery_start_result(&recovery,esp_timer_get_time()/1000u,err==ESP_OK);
            break;
        }
        case LH_WIFI_WAIT:
            break;
        }
        xSemaphoreGive(station_lock);
    }
}

static int wifi_status(int argc, char **argv) {
    (void)argv;
    if (argc != 1) return 1;
    if (!station_lock || xSemaphoreTake(station_lock,pdMS_TO_TICKS(50))!=pdTRUE) {
        puts("wifi_status_busy=1");
        return 1;
    }
    esp_netif_ip_info_t info;
    if(station && esp_netif_get_ip_info(station,&info)==ESP_OK && info.ip.addr)
        printf("station_ipv4=" IPSTR "\n",IP2STR(&info.ip));
    esp_ip6_addr_t global;
    wifi_ap_record_t ap;
    bool ap_available=associated && esp_wifi_sta_get_ap_info(&ap)==ESP_OK;
    printf("wifi_started=%d ipv6_linklocal=%d ipv6_global=%d interface=%u associated=%d disconnect_reason=%u thread_routes=%u channel=%u rssi=%d"
           " driver_running=%d recovery_phase=%u connect_attempts=%u driver_restarts=%u recovery_errors=%u band_policy=%u active_band=%u connect_error=%d timeouts=%u router_refreshes=%u\n",
           started, lh_wifi_ready(), started && esp_netif_get_ip6_global(station, &global) == ESP_OK,
           lh_wifi_scope(), associated, atomic_load(&disconnect_reason), lh_thread_route_count(),
           ap_available?ap.primary:0, ap_available?ap.rssi:0, driver_running,
           (unsigned)recovery.phase, connection_attempts, recovery_restarts, recovery_errors,
           requested_band, active_band, (int)last_connect_error, timeouts, atomic_load(&solicit_runs));
    xSemaphoreGive(station_lock);
    return 0;
}

bool lh_wifi_prompt(lh_wifi_credentials_t *credentials,uint8_t band) {
    memset(credentials,0,sizeof(*credentials));
    credentials->band=band;
    if (band>2 || !lh_hidden_input("Lab Wi-Fi SSID",credentials->ssid,sizeof(credentials->ssid)) ||
        !credentials->ssid[0] || !lh_hidden_input("Lab Wi-Fi WPA2/WPA3 password",credentials->password,sizeof(credentials->password)) ||
        strlen(credentials->password)<8) {lh_wipe(credentials,sizeof(*credentials));return false;}
    return true;
}
// Explicit boot provisioning can copy the already connected, RAM-only
// station configuration. It never echoes credentials or writes Wi-Fi NVS.
bool lh_wifi_capture(lh_wifi_credentials_t *credentials) {
    wifi_config_t cfg={0};
    memset(credentials,0,sizeof(*credentials));
    if (!station_lock || xSemaphoreTake(station_lock,pdMS_TO_TICKS(50))!=pdTRUE) return false;
    bool ok=lh_wifi_ready()&&esp_wifi_get_config(WIFI_IF_STA,&cfg)==ESP_OK;
    if(ok){
        size_t ssid=strnlen((const char*)cfg.sta.ssid,sizeof(cfg.sta.ssid));
        size_t password=strnlen((const char*)cfg.sta.password,sizeof(cfg.sta.password));
        ok=ssid>0&&password>=8;
        if(ok){
            memcpy(credentials->ssid,cfg.sta.ssid,ssid);
            memcpy(credentials->password,cfg.sta.password,password);
            credentials->band=requested_band;
        }
    }
    lh_wipe(&cfg,sizeof(cfg));
    xSemaphoreGive(station_lock);
    return ok;
}
bool lh_wifi_start_saved(const lh_wifi_credentials_t *credentials) {
    if (started || credentials->band>2 || !credentials->ssid[0] ||
        !memchr(credentials->ssid,0,sizeof(credentials->ssid)) ||
        !memchr(credentials->password,0,sizeof(credentials->password)) ||
        strlen(credentials->password)<8) return false;
    if (!recovery_task || xSemaphoreTake(station_lock,portMAX_DELAY)!=pdTRUE) return false;
    if (started) {
        xSemaphoreGive(station_lock);
        return false;
    }
    requested_band=active_band=credentials->band;
    last_channel=0;
    configured_hint=0;
    wifi_config_t cfg={0};
    bool ok=false;
    memcpy(cfg.sta.ssid,credentials->ssid,strlen(credentials->ssid));
    memcpy(cfg.sta.password,credentials->password,strlen(credentials->password));
    // A mesh can advertise the same SSID on several APs and bands.
    cfg.sta.scan_method=WIFI_ALL_CHANNEL_SCAN;
    cfg.sta.sort_method=WIFI_CONNECT_AP_BY_SIGNAL;
    cfg.sta.failure_retry_cnt=1;
    cfg.sta.threshold.authmode=WIFI_AUTH_WPA2_PSK;
    // Prefer a separate band for Zigbee only when signal levels are close.
    if (!requested_band) cfg.sta.threshold.rssi_5g_adjustment=6;
    cfg.sta.pmf_cfg.capable=true;
    cfg.sta.sae_pwe_h2e=WPA3_SAE_PWE_BOTH;
    if (!station) {
        esp_err_t err=esp_netif_init();
        if (err!=ESP_OK && err!=ESP_ERR_INVALID_STATE) goto done;
        err=esp_event_loop_create_default();
        if (err!=ESP_OK && err!=ESP_ERR_INVALID_STATE) goto done;
        station=esp_netif_create_default_wifi_sta();
        if (!station) goto done;
        wifi_init_config_t init=WIFI_INIT_CONFIG_DEFAULT();
        init.nvs_enable=0;
        if (esp_wifi_init(&init)!=ESP_OK) {esp_netif_destroy_default_wifi(station);station=NULL;goto done;}
        if (esp_event_handler_register(WIFI_EVENT,ESP_EVENT_ANY_ID,connected,NULL)!=ESP_OK) {
            esp_wifi_deinit();esp_netif_destroy_default_wifi(station);station=NULL;goto done;
        }
    }
    esp_err_t err=esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err==ESP_OK) err=esp_wifi_set_mode(WIFI_MODE_STA);
    if (err==ESP_OK) err=esp_wifi_set_config(WIFI_IF_STA,&cfg);
    if (err==ESP_OK) err=start_radio();
    if (err!=ESP_OK) {
        ESP_LOGE("lh_wifi","Station startup failed: %s",esp_err_to_name(err));
        goto done;
    }
    disconnect_reason=0;
    station_scope=esp_netif_get_netif_impl_index(station);
    recovery=(lh_wifi_recovery_t){0};
    ip6_recovery=(lh_ip6_recovery_t){0};
    router_refresh=(lh_router_refresh_t){0};
    atomic_store(&missing_route,false);
    started=true;
    ok=true;
done:
    lh_wipe(&cfg,sizeof(cfg));
    if (!ok && station && !started) {
        (void)esp_event_handler_unregister(WIFI_EVENT,ESP_EVENT_ANY_ID,connected);
        if (driver_running) {
            (void)esp_wifi_stop();
            driver_running=false;
        }
        (void)esp_wifi_deinit();
        esp_netif_destroy_default_wifi(station);
        station=NULL;
        station_scope=0;
    }
    xSemaphoreGive(station_lock);
    if (ok) xTaskNotifyGive(recovery_task);
    return ok;
}
static int wifi_start(int argc,char **argv) {
    if (argc>2 || started) return 1;
    uint8_t band=0;
    if (argc==2) {
        if (!strcmp(argv[1],"5g")) band=1;
        else if (!strcmp(argv[1],"2g")) band=2;
        else if (strcmp(argv[1],"auto")) return 1;
    }
    lh_wifi_credentials_t credentials;
    bool ok=lh_wifi_prompt(&credentials,band)&&lh_wifi_start_saved(&credentials);
    lh_wipe(&credentials,sizeof(credentials));
    puts(ok?"Wi-Fi connection requested; check wifi-status.":"Wi-Fi start cancelled or failed.");
    return !ok;
}

static int wifi_retry(int argc, char **argv) {
    (void)argv;
    if (argc != 1 || !started || lh_matter_route_busy()) return 1;
    if (lh_wifi_ready()) {puts("Wi-Fi already ready.");return 0;}
    lh_wifi_reconnect();
    puts("Wi-Fi retry requested using existing RAM configuration; check wifi-status.");
    return 0;
}

static int wifi_stop(int argc, char **argv) {
    (void)argv;
    if (argc != 1 || !started || lh_matter_route_busy()) return 1;
    if (xSemaphoreTake(station_lock,portMAX_DELAY)!=pdTRUE) return 1;
    if (!started || (driver_running && esp_wifi_stop()!=ESP_OK)) {
        xSemaphoreGive(station_lock);
        return 1;
    }
    driver_running=false;
    started=false;
    associated=false;
    ip_ready=false;
    // Deinitialize the station to release its RAM-only configuration.
    esp_err_t err=esp_wifi_deinit();
    if (err==ESP_OK) {
        ESP_ERROR_CHECK(esp_event_handler_unregister(WIFI_EVENT,ESP_EVENT_ANY_ID,connected));
        esp_netif_destroy_default_wifi(station);
        station=NULL;
        station_scope=0;
        disconnect_reason=0;
    }
    xSemaphoreGive(station_lock);
    return err!=ESP_OK;
}

// Test-only, explicitly saved station configuration. Never stores Matter or
// Zigbee state, and never enables the driver's persistent credential storage.
static esp_err_t lab_wifi_load(lh_wifi_credentials_t *credentials) {
    nvs_handle_t handle;
    esp_err_t err=nvs_open(LAB_WIFI_NS,NVS_READONLY,&handle);
    if (err!=ESP_OK) return err;
    size_t size=sizeof(*credentials);
    err=nvs_get_blob(handle,LAB_WIFI_KEY,credentials,&size);
    nvs_close(handle);
    if (err==ESP_OK && size!=sizeof(*credentials)) return ESP_ERR_INVALID_SIZE;
    return err;
}

bool lh_wifi_lab_saved(void) {
    lh_wifi_credentials_t credentials={0};
    bool saved=lab_wifi_load(&credentials)==ESP_OK && credentials.ssid[0];
    lh_wipe(&credentials,sizeof(credentials));
    return saved;
}

static int lab_wifi_save(int argc, char **argv) {
    (void)argv;
    if (argc!=1) return 1;
    lh_wifi_credentials_t credentials={0};
    if (!lh_wifi_capture(&credentials)) {
        puts("Connect to Wi-Fi before saving lab credentials.");
        return 1;
    }
    nvs_handle_t handle;
    esp_err_t err=nvs_open(LAB_WIFI_NS,NVS_READWRITE,&handle);
    if (err==ESP_OK) {
        err=nvs_set_blob(handle,LAB_WIFI_KEY,&credentials,sizeof(credentials));
        if (err==ESP_OK) err=nvs_commit(handle);
        nvs_close(handle);
    }
    lh_wipe(&credentials,sizeof(credentials));
    puts(err==ESP_OK?"lab_wifi_saved=1 (unencrypted)":"Could not save lab Wi-Fi credentials.");
    return err!=ESP_OK;
}

static int lab_wifi_status(int argc, char **argv) {
    (void)argv;
    if (argc!=1) return 1;
    lh_wifi_credentials_t credentials={0};
    esp_err_t err=lab_wifi_load(&credentials);
    lh_wipe(&credentials,sizeof(credentials));
    printf("lab_wifi_saved=%d\n",err==ESP_OK?1:err==ESP_ERR_NVS_NOT_FOUND?0:-1);
    return err!=ESP_OK && err!=ESP_ERR_NVS_NOT_FOUND;
}

static int lab_wifi_forget(int argc, char **argv) {
    (void)argv;
    if (argc!=1) return 1;
    nvs_handle_t handle;
    esp_err_t err=nvs_open(LAB_WIFI_NS,NVS_READWRITE,&handle);
    if (err==ESP_OK) {
        err=nvs_erase_key(handle,LAB_RESUME_KEY);
        if (err==ESP_OK || err==ESP_ERR_NVS_NOT_FOUND)
            err=nvs_erase_key(handle,LAB_WIFI_KEY);
        if (err==ESP_ERR_NVS_NOT_FOUND) err=ESP_OK;
        if (err==ESP_OK) err=nvs_commit(handle);
        nvs_close(handle);
    }
    puts(err==ESP_OK?"lab_wifi_saved=0":"Could not remove lab Wi-Fi credentials.");
    return err!=ESP_OK;
}

static bool lab_resume_enabled(void) {
    nvs_handle_t handle;
    if (nvs_open(LAB_WIFI_NS,NVS_READONLY,&handle)!=ESP_OK) return false;
    uint8_t enabled=0;
    esp_err_t err=nvs_get_u8(handle,LAB_RESUME_KEY,&enabled);
    nvs_close(handle);
    return err==ESP_OK && enabled==1;
}

static int lab_resume(int argc,char **argv) {
    if (argc==1) {
        printf("lab_zigbee_resume=%d\n",lab_resume_enabled());
        return 0;
    }
    if (argc!=2 || (strcmp(argv[1],"on") && strcmp(argv[1],"off"))) return 1;
    bool enable=!strcmp(argv[1],"on");
    if (enable) {
        lh_wifi_credentials_t credentials={0};
        bool saved=lab_wifi_load(&credentials)==ESP_OK;
        lh_wipe(&credentials,sizeof(credentials));
        if (!saved || !lh_zigbee_confirm_closed()) return 1;
    }
    nvs_handle_t handle;
    esp_err_t err=nvs_open(LAB_WIFI_NS,NVS_READWRITE,&handle);
    if (err==ESP_OK) {
        err=nvs_set_u8(handle,LAB_RESUME_KEY,enable);
        if (err==ESP_OK) err=nvs_commit(handle);
        nvs_close(handle);
    }
    if (err!=ESP_OK || lab_resume_enabled()!=enable) return 1;
    printf("lab_zigbee_resume=%d\n",enable);
    return 0;
}

void lh_wifi_lab_autostart(void) {
    lh_wifi_credentials_t credentials={0};
    bool saved=lab_wifi_load(&credentials)==ESP_OK;
    bool running=saved && lh_wifi_start_saved(&credentials);
    lh_wipe(&credentials,sizeof(credentials));
    if (saved && !running) puts("Saved lab Wi-Fi could not start.");
    if (!running || !lab_resume_enabled()) return;
    for (unsigned attempt=0;attempt<3;attempt++) {
        esp_err_t err=lh_zigbee_resume();
        if (err==ESP_OK || err==ESP_ERR_INVALID_STATE) return;
        if (attempt<2) vTaskDelay(pdMS_TO_TICKS(1000u << attempt));
    }
    puts("Lab Zigbee resume unavailable after retries.");
}

static int lab_wifi_band(int argc, char **argv) {
    uint8_t band=0;
    if (argc!=2 || lh_matter_route_busy()) return 1;
    if (!strcmp(argv[1],"5g")) band=1;
    else if (!strcmp(argv[1],"2g")) band=2;
    else if (strcmp(argv[1],"auto")) return 1;
    lh_wifi_credentials_t credentials={0};
    bool ok=lab_wifi_load(&credentials)==ESP_OK && (!started || wifi_stop(1,NULL)==0);
    if (ok) {
        uint8_t saved_band=credentials.band;
        credentials.band=band;
        ok=lh_wifi_start_saved(&credentials);
        if (!ok) {
            credentials.band=saved_band;
            (void)lh_wifi_start_saved(&credentials);
        }
    }
    lh_wipe(&credentials,sizeof(credentials));
    puts(ok?"Lab Wi-Fi band test started; saved record unchanged.":"Could not start lab Wi-Fi band test.");
    return !ok;
}

static int lab_wifi_scan(int argc, char **argv) {
    (void)argv;
    if (argc!=1 || !started || associated || lh_matter_route_busy()) return 1;
    lh_wifi_credentials_t credentials={0};
    esp_err_t err=lab_wifi_load(&credentials);
    if (err!=ESP_OK || !credentials.ssid[0] ||
        !memchr(credentials.ssid,0,sizeof(credentials.ssid))) {
        lh_wipe(&credentials,sizeof(credentials));
        return 1;
    }
    // Exclude the recovery worker while scanning. A failed/in-flight attempt
    // can block explicit scans. Cancel it only if no association is active.
    if (xSemaphoreTake(station_lock,portMAX_DELAY)!=pdTRUE) {
        lh_wipe(&credentials,sizeof(credentials));
        return 1;
    }
    wifi_ap_record_t active_ap;
    if (started && driver_running && !associated && recovery.phase==LH_WIFI_CONNECTING &&
        esp_wifi_sta_get_ap_info(&active_ap)!=ESP_OK && esp_wifi_disconnect()==ESP_OK) {
        recovery.phase=LH_WIFI_WAITING;
        recovery.due_ms=esp_timer_get_time()/1000u+2000;
    }
    wifi_scan_config_t scan={.ssid=(uint8_t *)credentials.ssid,.scan_type=WIFI_SCAN_TYPE_ACTIVE};
    err=ESP_ERR_WIFI_STATE;
    for (unsigned attempt=0;attempt<10 && started && driver_running && !associated && err==ESP_ERR_WIFI_STATE;attempt++) {
        if (attempt) vTaskDelay(pdMS_TO_TICKS(350));
        if (!associated) err=esp_wifi_scan_start(&scan,true);
    }
    lh_wipe(&credentials,sizeof(credentials));
    if (err==ESP_OK) {
        uint16_t count=0;
        err=esp_wifi_scan_get_ap_num(&count);
        if (err==ESP_OK) {
            printf("Lab Wi-Fi scan: matching APs=%u\n",(unsigned)count);
            for (unsigned i=0;i<count && i<12;i++) {
                wifi_ap_record_t record;
                if (esp_wifi_scan_get_ap_record(&record)!=ESP_OK) break;
                printf("Lab Wi-Fi AP: channel=%u rssi=%d authmode=%d\n",
                       (unsigned)record.primary,record.rssi,record.authmode);
            }
        }
        (void)esp_wifi_clear_ap_list();
    }
    xSemaphoreGive(station_lock);
    if (err!=ESP_OK) printf("Lab Wi-Fi scan unavailable: %s\n",esp_err_to_name(err));
    lh_wifi_reconnect();
    return err!=ESP_OK;
}

// Exercise the normal disconnect event path without changing NVS or the AP.
static int lab_drop(int argc, char **argv) {
    (void)argv;
    if (argc!=1 || !station_lock || xSemaphoreTake(station_lock,0)!=pdTRUE) return 1;
    bool ok=lh_wifi_ready() && esp_wifi_disconnect()==ESP_OK;
    lh_radio_record(LH_LAB_DROP,ok,0);
    xSemaphoreGive(station_lock);
    if (ok) puts("Station disconnect requested. Automatic recovery remains enabled.");
    return !ok;
}

void lh_wifi_register_console(void) {
    station_lock=xSemaphoreCreateMutex();
    if (!station_lock || xTaskCreate(recover_station,"lh-wifi-recover",4096,NULL,4,&recovery_task)!=pdPASS)
        ESP_LOGE("lh_wifi","Could not start station recovery worker");
    const esp_console_cmd_t cmds[] = {
        {.command="wifi-start", .help="Connect to lab Wi-Fi [5g|2g|auto] (hidden prompts, RAM only)", .func=wifi_start},
        {.command="wifi-status", .help="Check Wi-Fi and IPv6 readiness", .func=wifi_status},
        {.command="wifi-reconnect", .help="Retry idle station using existing RAM configuration", .func=wifi_retry},
        {.command="wifi-stop", .help="Stop Wi-Fi", .func=wifi_stop},
        {.command="zigbee-lab-resume", .help="Show or set saved network resume (on closes joining, off disables)", .func=lab_resume},
        {.command="wifi-lab-save", .help="Save connected lab Wi-Fi for reboot (plaintext NVS)", .func=lab_wifi_save},
        {.command="wifi-lab-status", .help="Check for a saved lab Wi-Fi record without revealing it", .func=lab_wifi_status},
        {.command="wifi-lab-forget", .help="Remove saved lab Wi-Fi; leave the active connection up", .func=lab_wifi_forget},
        {.command="wifi-lab-drop", .help="Disconnect this station once to test recovery", .func=lab_drop},
        {.command="wifi-lab-band", .help="Try saved lab Wi-Fi in 5g, 2g or auto without replacing the saved record", .func=lab_wifi_band},
        {.command="wifi-lab-scan", .help="Scan for the saved lab network while disconnected (no SSID or BSSID output)", .func=lab_wifi_scan},
    };
    for (size_t i=0; i<sizeof(cmds)/sizeof(cmds[0]); ++i) ESP_ERROR_CHECK(esp_console_cmd_register(&cmds[i]));
}
