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

void lh_wifi_reconnect(void) { if (started && !lh_wifi_ready()) (void)esp_wifi_connect(); }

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

static int wifi_start(int argc, char **argv) {
    if (argc > 2 || started) return 1;
    wifi_band_mode_t band=WIFI_BAND_MODE_AUTO;
    if (argc==2) {
        if (!strcmp(argv[1],"5g")) band=WIFI_BAND_MODE_5G_ONLY;
        else if (!strcmp(argv[1],"2g")) band=WIFI_BAND_MODE_2G_ONLY;
        else if (strcmp(argv[1],"auto")) return 1;
    }
    char ssid[33], password[65];
    wifi_config_t cfg = {0};
    int result = 1;
    if (!lh_hidden_input("Lab Wi-Fi SSID", ssid, sizeof(ssid)) || !ssid[0] ||
        !lh_hidden_input("Lab Wi-Fi WPA2/WPA3 password", password, sizeof(password)) ||
        strlen(password) < 8) goto done;
    memcpy(cfg.sta.ssid, ssid, strlen(ssid));
    memcpy(cfg.sta.password, password, strlen(password));
    cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    cfg.sta.pmf_cfg.capable = true;
    if (!station) {
        ESP_ERROR_CHECK(esp_netif_init());
        esp_err_t event = esp_event_loop_create_default();
        if (event != ESP_OK && event != ESP_ERR_INVALID_STATE) goto done;
        station = esp_netif_create_default_wifi_sta();
        if (!station) goto done;
        wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
        init.nvs_enable = 0;
        ESP_ERROR_CHECK(esp_wifi_init(&init));
        ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, connected, NULL));
    }
    if (esp_wifi_set_storage(WIFI_STORAGE_RAM) != ESP_OK ||
        esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK ||
        esp_wifi_set_band_mode(band) != ESP_OK ||
        esp_wifi_set_config(WIFI_IF_STA, &cfg) != ESP_OK ||
        esp_wifi_start() != ESP_OK) goto done;
    started = true;
    if (esp_wifi_connect() != ESP_OK) {
        esp_wifi_stop();
        started = false;
        goto done;
    }
    puts("Wi-Fi connection requested; check wifi-status.");
    result = 0;
done:
    lh_wipe(ssid, sizeof(ssid)); lh_wipe(password, sizeof(password)); lh_wipe(&cfg, sizeof(cfg));
    if (result) puts("Wi-Fi start cancelled or failed.");
    return result;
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
