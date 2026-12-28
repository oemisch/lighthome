#include "mobile_https.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dcl.h"
#include "esp_console.h"
#include "esp_https_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "mbedtls/oid.h"
#include "mbedtls/pk.h"
#include "mbedtls/x509_crt.h"
#include "sdkconfig.h"
#include "wifi.h"

#if !CONFIG_ESP_HTTPS_SERVER_ENABLE || !CONFIG_MBEDTLS_HAVE_TIME_DATE
#error "Mobile administration requires HTTPS server and certificate time validation"
#endif
#if !CONFIG_LOG_DYNAMIC_LEVEL_CONTROL || CONFIG_HTTPD_LOG_PURGE_DATA
#error "Mobile administration requires redacted HTTP logs"
#endif

#define MOBILE_PORT 8443
#define DER_LIMIT 1536

typedef struct {
    uint8_t bytes[DER_LIMIT];
    size_t size;
} mobile_der_t;

typedef struct {
    mobile_der_t server_cert;
    mobile_der_t server_key;
    mobile_der_t admin_ca;
} mobile_credentials_t;

// Accessed only by the USB console task. No listener is started at boot.
static httpd_handle_t mobile_server;
static atomic_bool accepting_requests;

static int hex_nibble(char value)
{
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

static bool prompt_der(const char *prompt, char *line, mobile_der_t *der)
{
    const size_t capacity = sizeof(der->bytes) * 2 + 1;
    if (!lh_hidden_input(prompt, line, capacity)) return false;
    size_t length = strlen(line);
    bool valid = length > 0 && length % 2 == 0;
    for (size_t offset = 0; valid && offset < length; offset += 2) {
        int high = hex_nibble(line[offset]);
        int low = hex_nibble(line[offset + 1]);
        valid = high >= 0 && low >= 0;
        if (valid) der->bytes[offset / 2] = (uint8_t)(high * 16 + low);
    }
    lh_wipe(line, capacity);
    der->size = valid ? length / 2 : 0;
    return valid;
}

static int key_rng(void *context, unsigned char *out, size_t length)
{
    (void)context;
    esp_fill_random(out, length);
    return 0;
}

static bool current_certificate(mbedtls_x509_crt *certificate, const mobile_der_t *der)
{
    return mbedtls_x509_crt_parse_der(certificate, der->bytes, der->size) == 0 &&
           certificate->raw.len == der->size &&
           !mbedtls_x509_time_is_future(&certificate->valid_from) &&
           !mbedtls_x509_time_is_past(&certificate->valid_to);
}

static bool valid_credentials(const mobile_credentials_t *credentials)
{
    mbedtls_x509_crt server, ca;
    mbedtls_pk_context key;
    mbedtls_x509_crt_init(&server);
    mbedtls_x509_crt_init(&ca);
    mbedtls_pk_init(&key);
    bool valid = current_certificate(&server, &credentials->server_cert) &&
                 !mbedtls_x509_crt_get_ca_istrue(&server) && server.ext_key_usage.buf.len != 0 &&
                 mbedtls_x509_crt_check_extended_key_usage(
                     &server, MBEDTLS_OID_SERVER_AUTH, MBEDTLS_OID_SIZE(MBEDTLS_OID_SERVER_AUTH)) == 0 &&
                 mbedtls_x509_crt_check_extended_key_usage(
                     &server, MBEDTLS_OID_CLIENT_AUTH, MBEDTLS_OID_SIZE(MBEDTLS_OID_CLIENT_AUTH)) != 0 &&
                 current_certificate(&ca, &credentials->admin_ca) &&
                 mbedtls_x509_crt_get_ca_istrue(&ca) &&
                 mbedtls_x509_crt_check_key_usage(&ca, MBEDTLS_X509_KU_KEY_CERT_SIGN) == 0 &&
                 mbedtls_pk_parse_key(&key, credentials->server_key.bytes,
                                      credentials->server_key.size, NULL, 0, key_rng, NULL) == 0 &&
                 mbedtls_pk_check_pair(&server.pk, &key, key_rng, NULL) == 0;
    mbedtls_pk_free(&key);
    mbedtls_x509_crt_free(&ca);
    mbedtls_x509_crt_free(&server);
    return valid;
}

static esp_err_t unavailable(httpd_req_t *request)
{
    httpd_resp_set_status(request, "503 Service Unavailable");
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_sendstr(request, "{\"error\":\"controller_unavailable\"}");
}

static esp_err_t dispatch(httpd_req_t *request)
{
    uint64_t utc;
    // The ESP-TLS server authenticates every connection against admin_ca
    // before HTTP parsing. Also require the current-boot clock lease and
    // associated Wi-Fi for each request.
    httpd_resp_set_hdr(request, "Connection", "close");
    if (accepting_requests && lh_wifi_ready() && lh_dcl_trusted_time(&utc)) {
        (void)lh_mobile_handle(request);
    } else {
        (void)unavailable(request);
    }

    // The response is sent synchronously. An error return tells HTTPD to
    // close this session immediately, before it tries to drain any unread
    // request body in order to reuse the connection.
    return ESP_FAIL;
}

static esp_err_t start_server(const mobile_credentials_t *credentials)
{
    const httpd_uri_t get = {.uri = "/v1/*", .method = HTTP_GET, .handler = dispatch};
    const httpd_uri_t post = {.uri = "/v1/*", .method = HTTP_POST, .handler = dispatch};
    httpd_ssl_config_t settings = HTTPD_SSL_CONFIG_DEFAULT();
    settings.port_secure = MOBILE_PORT;
    settings.transport_mode = HTTPD_SSL_TRANSPORT_SECURE;
    settings.session_tickets = false;
    settings.tls_handshake_timeout_ms = 3000;
    settings.httpd.max_open_sockets = 1;
    settings.httpd.backlog_conn = 2;
    settings.httpd.max_uri_handlers = 2;
    settings.httpd.max_uri_len = 128;
    settings.httpd.recv_wait_timeout = 2;
    settings.httpd.send_wait_timeout = 2;
    settings.httpd.uri_match_fn = httpd_uri_match_wildcard;
    settings.servercert = credentials->server_cert.bytes;
    settings.servercert_len = credentials->server_cert.size;
    settings.prvtkey_pem = credentials->server_key.bytes;
    settings.prvtkey_len = credentials->server_key.size;
    settings.cacert_pem = credentials->admin_ca.bytes;
    settings.cacert_len = credentials->admin_ca.size;

    // The HTTPD SDK can log caller-controlled request targets and headers,
    // including on some rejection paths. Keep those tags off even on errors.
    esp_log_level_set("httpd_uri", ESP_LOG_NONE);
    esp_log_level_set("httpd_parse", ESP_LOG_NONE);
    esp_log_level_set("httpd_txrx", ESP_LOG_NONE);

    // ESP HTTPS copies these DER inputs into its own RAM transport context.
    esp_err_t result = httpd_ssl_start(&mobile_server, &settings);
    if (result == ESP_OK) {
        result = httpd_register_uri_handler(mobile_server, &get);
        if (result == ESP_OK) result = httpd_register_uri_handler(mobile_server, &post);
        if (result != ESP_OK && httpd_ssl_stop(mobile_server) == ESP_OK) mobile_server = NULL;
    }
    accepting_requests = result == ESP_OK;
    return result;
}

static int mobile_start(int argc, char **argv)
{
    (void)argv;
    uint64_t utc;
    if (argc != 1 || mobile_server || !lh_wifi_ready() || !lh_dcl_trusted_time(&utc)) {
        puts("Mobile start requires a stopped listener, active Wi-Fi and trusted UTC.");
        return 1;
    }
    mobile_credentials_t *credentials = calloc(1, sizeof(*credentials));
    char *line = malloc(DER_LIMIT * 2 + 1);
    esp_err_t result = ESP_FAIL;
    if (credentials && line &&
        prompt_der("Mobile server certificate DER hex", line, &credentials->server_cert) &&
        prompt_der("Mobile admin client CA certificate DER hex", line, &credentials->admin_ca) &&
        prompt_der("Mobile server private key DER hex", line, &credentials->server_key) &&
        lh_wifi_ready() && lh_dcl_trusted_time(&utc) && valid_credentials(credentials)) {
        result = start_server(credentials);
    }
    if (line) {
        lh_wipe(line, DER_LIMIT * 2 + 1);
        free(line);
    }
    if (credentials) {
        lh_wipe(credentials, sizeof(*credentials));
        free(credentials);
    }
    if (result != ESP_OK) {
        puts("Mobile start failed. Check mobile-status, TLS credential format and trusted UTC.");
        return 1;
    }
    printf("Mobile HTTPS listener started on port %d. Client certificate required.\n", MOBILE_PORT);
    return 0;
}

static int mobile_stop(int argc, char **argv)
{
    (void)argv;
    if (argc != 1) return 1;
    accepting_requests = false;
    if (mobile_server && httpd_ssl_stop(mobile_server) != ESP_OK) {
        puts("Mobile listener stop failed. Check mobile-status.");
        return 1;
    }
    mobile_server = NULL;
    puts("Mobile HTTPS listener stopped.");
    return 0;
}

static int mobile_status(int argc, char **argv)
{
    (void)argv;
    if (argc != 1) return 1;
    uint64_t utc;
    printf("mobile_listening=%d mobile_armed=%d port=%d wifi_ready=%d clock_valid=%d\n",
           mobile_server != NULL, accepting_requests, MOBILE_PORT, lh_wifi_ready(), lh_dcl_trusted_time(&utc));
    esp_netif_t *station = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t address;
    if (station && esp_netif_get_ip_info(station, &address) == ESP_OK && address.ip.addr != 0) {
        printf("mobile_ipv4=" IPSTR "\n", IP2STR(&address.ip));
    }
    return 0;
}

void lh_mobile_https_register_console(void)
{
    const esp_console_cmd_t commands[] = {
        {.command = "mobile-start", .help = "Start mTLS administration after hidden TLS credential input",
         .func = mobile_start},
        {.command = "mobile-stop", .help = "Stop mTLS administration", .func = mobile_stop},
        {.command = "mobile-status", .help = "Show mTLS listener status", .func = mobile_status},
    };
    for (size_t i = 0; i < sizeof(commands) / sizeof(*commands); i++) {
        ESP_ERROR_CHECK(esp_console_cmd_register(&commands[i]));
    }
}
