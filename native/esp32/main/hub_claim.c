#include "hub_claim.h"
#include <string.h>
#ifdef ESP_PLATFORM
#include "mbedtls/constant_time.h"
#include "mbedtls/sha256.h"
#else
#include <openssl/crypto.h>
#include <openssl/sha.h>
#endif

bool lh_claim_consume(lh_claim_window_t *w, const lh_hub_grant_t *grant,
                      const char *header, int64_t now, bool (*commit)(void))
{
    if (!w || !grant || !commit || !w->remaining || !grant->size ||
        grant->size > sizeof(grant->archive)) return false;
    if (now < 0 || now >= w->deadline_us) {
        w->remaining = 0;
        return false;
    }
    --w->remaining;
    if (!header || strlen(header) != 71 || memcmp(header, "Bearer ", 7)) return false;
    const unsigned char *token = (const unsigned char *)header + 7;
    if (strspn(header + 7, "0123456789abcdef") != 64) return false;
    uint8_t digest[32];
#ifdef ESP_PLATFORM
    if (mbedtls_sha256(token, 64, digest, 0) ||
        mbedtls_ct_memcmp(digest, grant->verifier, sizeof digest)) return false;
#else
    if (!SHA256(token, 64, digest) ||
        CRYPTO_memcmp(digest, grant->verifier, sizeof digest)) return false;
#endif
    // Fail closed on ambiguous storage errors and lost HTTP responses.
    w->remaining = 0;
    return commit();
}

#ifdef ESP_PLATFORM
#include "esp_https_server.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/platform_util.h"
#include "vault.h"
#include "wifi.h"
#include <stdatomic.h>

static atomic_flag busy = ATOMIC_FLAG_INIT;
static atomic_bool finished;
static lh_claim_window_t window;
static const lh_hub_grant_t *active;

static esp_err_t redeem(httpd_req_t *r)
{
    char header[72] = {0};
    bool valid = !strcmp(r->uri, "/setup/claim") && !r->content_len &&
        httpd_req_get_hdr_value_str(r, "Authorization", header, sizeof header) == ESP_OK;
    bool ok = lh_claim_consume(&window, active, valid ? header : NULL,
                               esp_timer_get_time(), lh_claim_mark_used);
    mbedtls_platform_zeroize(header, sizeof header);
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    httpd_resp_set_hdr(r, "Connection", "close");
    if (ok) {
        httpd_resp_set_type(r, "application/x-pkcs12");
        httpd_resp_send(r, (const char *)active->archive, active->size);
    } else {
        httpd_resp_set_status(r, "403 Forbidden");
        httpd_resp_send(r, NULL, 0);
    }
    if (!window.remaining) atomic_store(&finished, true);
    return ESP_FAIL;
}

bool lh_claim_lab_run(const lh_hub_grant_t *grant, const uint8_t *cert, size_t cert_len,
                      const uint8_t *key, size_t key_len, uint16_t port)
{
    if (!grant || !cert || !key || !cert_len || !key_len || port < 49152 ||
        !lh_wifi_ready() || atomic_flag_test_and_set(&busy)) return false;
    bool started = false;
    if (!lh_claim_unused()) goto done;
    httpd_ssl_config_t s = HTTPD_SSL_CONFIG_DEFAULT();
    s.port_secure = port;
    s.session_tickets = false;
    s.tls_handshake_timeout_ms = 3000;
    s.httpd.max_open_sockets = 1;
    s.httpd.recv_wait_timeout = 2;
    s.httpd.send_wait_timeout = 2;
    s.httpd.ctrl_port = port;
    s.servercert = cert;
    s.servercert_len = cert_len;
    s.prvtkey_pem = key;
    s.prvtkey_len = key_len;
    esp_log_level_set("httpd_uri", ESP_LOG_NONE);
    esp_log_level_set("httpd_parse", ESP_LOG_NONE);
    esp_log_level_set("httpd_txrx", ESP_LOG_NONE);
    httpd_handle_t server = NULL;
    if (httpd_ssl_start(&server, &s) != ESP_OK) goto done;
    window = (lh_claim_window_t){esp_timer_get_time() + 120000000, 5};
    active = grant;
    atomic_store(&finished, false);
    const httpd_uri_t claim = {.uri="/setup/claim", .method=HTTP_POST, .handler=redeem};
    started = httpd_register_uri_handler(server, &claim) == ESP_OK;
    while (started && !atomic_load(&finished) && esp_timer_get_time() < window.deadline_us)
        vTaskDelay(pdMS_TO_TICKS(100));
    // Never return the caller's buffers to it while the worker may still use them.
    while (httpd_ssl_stop(server) != ESP_OK) vTaskDelay(pdMS_TO_TICKS(100));
    active = NULL;
done:
    atomic_flag_clear(&busy);
    return started;
}
#endif
