#include "wifi.h"
#include "matter.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <stdatomic.h>
#include "esp_console.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static esp_netif_t *station;
static atomic_bool started, associated;

void lh_wipe(void *ptr, size_t len) {
    volatile unsigned char *p = ptr;
    while (len--) *p++ = 0;
}

bool lh_hidden_input(const char *prompt, char *out, size_t capacity) {
    if (!capacity) return false;
    lh_wipe(out, capacity);
    printf("%s (hidden; Ctrl-C cancels): ", prompt);
    fflush(stdout);
    size_t pos = 0;
    bool valid = true;
    for (;;) {
        unsigned char c;
        int n = read(STDIN_FILENO, &c, 1);
        if (n != 1) {
            if (n < 0 && errno != EAGAIN && errno != EINTR) { valid = false; break; }
            vTaskDelay(1);
            continue;
        }
        if (c == 3 || c == 4) { valid = false; break; }
        if (c == '\n' || c == '\r') break;
        if (c == 8 || c == 127) { if (pos) out[--pos] = 0; continue; }
        if (c < 32 || pos >= capacity - 1) { valid = false; continue; }
        out[pos++] = (char)c;
    }
    puts("");
    if (!valid) lh_wipe(out, capacity);
    return valid;
}

static void connected(void *arg, esp_event_base_t base, int32_t event, void *data) {
    (void)arg; (void)base; (void)data;
    if (event==WIFI_EVENT_STA_CONNECTED) {
        esp_netif_create_ip6_linklocal(station);
        atomic_store(&associated,true);
    } else if (event==WIFI_EVENT_STA_DISCONNECTED || event==WIFI_EVENT_STA_STOP) {
        atomic_store(&associated,false);
    }
}

bool lh_wifi_ready(void) {
    esp_ip6_addr_t address;
    return started && associated && esp_netif_is_netif_up(station) &&
           esp_netif_get_ip6_linklocal(station, &address) == ESP_OK;
}

void lh_wifi_reconnect(void) {
    if (!started) return;
    if (!associated) (void)esp_wifi_connect();
    else if (!lh_wifi_ready()) (void)esp_netif_create_ip6_linklocal(station);
}

unsigned lh_wifi_scope(void) {
    return station ? esp_netif_get_netif_impl_index(station) : 0;
}

static int wifi_status(int argc, char **argv) {
    (void)argv;
    if (argc != 1) return 1;
    esp_ip6_addr_t global;
    printf("wifi_started=%d ipv6_linklocal=%d ipv6_global=%d interface=%u\n",
           started, lh_wifi_ready(), started && esp_netif_get_ip6_global(station, &global) == ESP_OK,
           lh_wifi_scope());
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
    wifi_config_t cfg={0};wifi_band_mode_t band;
    memset(credentials,0,sizeof(*credentials));
    bool ok=lh_wifi_ready()&&esp_wifi_get_config(WIFI_IF_STA,&cfg)==ESP_OK&&
            esp_wifi_get_band_mode(&band)==ESP_OK;
    if(ok){
        size_t ssid=strnlen((const char*)cfg.sta.ssid,sizeof(cfg.sta.ssid));
        size_t password=strnlen((const char*)cfg.sta.password,sizeof(cfg.sta.password));
        ok=ssid>0&&password>=8;
        if(ok){
            memcpy(credentials->ssid,cfg.sta.ssid,ssid);
            memcpy(credentials->password,cfg.sta.password,password);
            credentials->band=band==WIFI_BAND_MODE_5G_ONLY?1:band==WIFI_BAND_MODE_2G_ONLY?2:0;
        }
    }
    lh_wipe(&cfg,sizeof(cfg));
    return ok;
}
bool lh_wifi_start_saved(const lh_wifi_credentials_t *credentials) {
    if (started || credentials->band>2 || !credentials->ssid[0] ||
        !memchr(credentials->ssid,0,sizeof(credentials->ssid)) ||
        !memchr(credentials->password,0,sizeof(credentials->password)) ||
        strlen(credentials->password)<8) return false;
    wifi_band_mode_t band=credentials->band==1?WIFI_BAND_MODE_5G_ONLY:
                          credentials->band==2?WIFI_BAND_MODE_2G_ONLY:WIFI_BAND_MODE_AUTO;
    wifi_config_t cfg={0};
    bool ok=false;
    memcpy(cfg.sta.ssid,credentials->ssid,strlen(credentials->ssid));
    memcpy(cfg.sta.password,credentials->password,strlen(credentials->password));
    cfg.sta.threshold.authmode=WIFI_AUTH_WPA2_PSK;
    cfg.sta.pmf_cfg.capable=true;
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
    if (esp_wifi_set_storage(WIFI_STORAGE_RAM)!=ESP_OK ||
        esp_wifi_set_mode(WIFI_MODE_STA)!=ESP_OK || esp_wifi_set_band_mode(band)!=ESP_OK ||
        esp_wifi_set_config(WIFI_IF_STA,&cfg)!=ESP_OK || esp_wifi_start()!=ESP_OK) goto done;
    started=true;
    // Keep driver running even if the AP is down: the controller retries.
    (void)esp_wifi_connect();
    ok=true;
done:
    lh_wipe(&cfg,sizeof(cfg));
    if (!ok && station && !started) {
        (void)esp_event_handler_unregister(WIFI_EVENT,ESP_EVENT_ANY_ID,connected);
        (void)esp_wifi_deinit();esp_netif_destroy_default_wifi(station);station=NULL;
    }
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

static int wifi_stop(int argc, char **argv) {
    (void)argv;
    if (argc != 1 || !started || lh_matter_route_busy()) return 1;
    esp_wifi_disconnect();
    if (esp_wifi_stop() != ESP_OK) return 1;
    started = false;associated=false;
    // Deinitialize the station to release its RAM-only configuration.
    if (esp_wifi_deinit() != ESP_OK) return 1;
    ESP_ERROR_CHECK(esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, connected));
    esp_netif_destroy_default_wifi(station);
    station = NULL;
    return 0;
}

void lh_wifi_register_console(void) {
    const esp_console_cmd_t cmds[] = {
        {.command="wifi-start", .help="Connect to lab Wi-Fi [5g|2g|auto] (hidden prompts, RAM only)", .func=wifi_start},
        {.command="wifi-status", .help="Check Wi-Fi and IPv6 readiness", .func=wifi_status},
        {.command="wifi-stop", .help="Stop Wi-Fi", .func=wifi_stop},
    };
    for (size_t i=0; i<sizeof(cmds)/sizeof(cmds[0]); ++i) ESP_ERROR_CHECK(esp_console_cmd_register(&cmds[i]));
}
