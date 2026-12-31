#include "mobile_https.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dcl.h"
#include "vault.h"
#include "phone_time.h"
#include "admin.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "config.h"
#include "matter.h"
#include "esp_timer.h"
#include <sys/time.h>
#include <time.h>
#include <inttypes.h>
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
#define PHONE_PORT 8445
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

// USB and the restore task serialize all listener changes.
static httpd_handle_t mobile_server;
static uint16_t mobile_port = MOBILE_PORT;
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
    return der->size && der->size <= DER_LIMIT && mbedtls_x509_crt_parse_der(certificate, der->bytes, der->size) == 0 &&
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
    bool valid = credentials->server_key.size && credentials->server_key.size <= DER_LIMIT &&
                 current_certificate(&server, &credentials->server_cert) &&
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

// A USB-authorized, read-only snapshot. Keep flash access on the console
// stack. The HTTPS worker can use PSRAM without touching the vault or NVS.
static char *snapshot;
static uint64_t snapshot_revision;
static int64_t phone_started;
static time_t phone_epoch;
static portMUX_TYPE clock_lock=portMUX_INITIALIZER_UNLOCKED;
static bool automatic_clock;
static void set_phone_epoch(time_t epoch,bool automatic)
{
    portENTER_CRITICAL(&clock_lock);
    phone_started=esp_timer_get_time();
    phone_epoch=epoch;
    automatic_clock=automatic;
    portEXIT_CRITICAL(&clock_lock);
}

static bool clock_valid(bool phone)
{
    uint64_t utc;
    if (!phone) return lh_dcl_trusted_time(&utc);
    portENTER_CRITICAL(&clock_lock);
    int64_t elapsed=esp_timer_get_time()-phone_started;
    time_t epoch=phone_epoch;
    int64_t max_age=automatic_clock ? 48LL*3600*1000000 : 1200000000LL;
    portEXIT_CRITICAL(&clock_lock);
    return epoch && elapsed>=0 && elapsed<max_age &&
        llabs((int64_t)time(NULL)-epoch-elapsed/1000000)<=2;
}

static void clear_snapshot(void)
{
    if (snapshot) {
        lh_wipe(snapshot, LH_CONFIG_MAX + 128);
        free(snapshot);
        snapshot = NULL;
    }
    set_phone_epoch(0,false);
}

static bool load_snapshot(void)
{
    snapshot = calloc(1,LH_CONFIG_MAX+128);
    if (!snapshot) return false;
    int n = lh_config_load((uint8_t *)snapshot+120,LH_CONFIG_MAX,&snapshot_revision);
    if (n<=0 || n>LH_CONFIG_MAX || !lh_admin_live_revision(snapshot_revision)) return false;
    int prefix = snprintf(snapshot,120,"{\"manual11\":false,\"revision\":\"%" PRIu64 "\",\"topology\":",snapshot_revision);
    if (prefix<=0 || prefix>=120) return false;
    memmove(snapshot+prefix,snapshot+120,n);
    snapshot[prefix+n]='}';
    snapshot[prefix+n+1]=0;
    return true;
}

static bool prepare_phone(const char *stamp)
{
    if (!stamp || strlen(stamp)!=10 || strspn(stamp,"0123456789")!=10) return false;
    int64_t value = strtoll(stamp,NULL,10);
    if (value<1704067200LL || value>4102444800LL) return false;
    if (!load_snapshot()) return false;
    // Explicit USB time input never arms the Matter commissioning lease.
    struct timeval tv={.tv_sec=(time_t)value};
    if (settimeofday(&tv,NULL)) return false;
    set_phone_epoch(tv.tv_sec,false);
    return true;
}

#ifdef LIGHTHOME_PHONE_POWER
#include "phone_power_http.inc"
#endif

static esp_err_t phone_request(httpd_req_t *request)
{
#ifdef LIGHTHOME_PHONE_POWER
    if (request->method==HTTP_POST && !strcmp(request->uri,"/v1/power")) return power_post(request);
#endif
    // Match the complete target as well as the HTTPD route. Never forward a
    // setup POST to the administration API, even if it gains new endpoints.
    if (request->content_len || httpd_req_get_hdr_value_len(request, "Transfer-Encoding")) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Expected empty request");
    }
    if (request->method == HTTP_GET && !strcmp(request->uri, "/v1/config")) {
        if (!snapshot || !lh_admin_live_revision(snapshot_revision)) return unavailable(request);
        httpd_resp_set_type(request,"application/json");
        httpd_resp_set_hdr(request,"Cache-Control","no-store");
#ifdef LIGHTHOME_PHONE_POWER
        char id[41];
        if (power_client(request) && lh_power_scope(snapshot_revision,power_peer,id)) {
            size_t cap=strlen(snapshot)+80;
            char *scoped=malloc(cap);
            if (!scoped) return unavailable(request);
            int n=snprintf(scoped,cap,"{\"powerTargets\":[\"%s\"],%s",id,snapshot+1);
            esp_err_t result=n>0 && (size_t)n<cap ? httpd_resp_sendstr(request,scoped) : unavailable(request);
            free(scoped);
            return result;
        }
#endif
        return httpd_resp_sendstr(request,snapshot);
    }
    if (request->method != HTTP_POST || strcmp(request->uri, "/setup/confirm")) {
        return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "Unknown endpoint");
    }
    // Confirmation proves this phone can complete mTLS. No persistent state.
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_status(request, "204 No Content");
    return httpd_resp_send(request, NULL, 0);
}

static esp_err_t serve(httpd_req_t *request, bool phone)
{
    // The ESP-TLS server authenticates every connection against admin_ca
    // before HTTP parsing. Also require the current-boot clock lease and
    // associated Wi-Fi for each request.
    httpd_resp_set_hdr(request, "Connection", "close");
    if (accepting_requests && lh_wifi_ready() && clock_valid(phone)) {
        if (phone) (void)phone_request(request);
        else (void)lh_mobile_handle(request);
    } else {
        (void)unavailable(request);
    }

    // The response is sent synchronously. An error return tells HTTPD to
    // close this session immediately, before it tries to drain any unread
    // request body in order to reuse the connection.
    return ESP_FAIL;
}

static esp_err_t dispatch(httpd_req_t *request) { return serve(request, false); }
static esp_err_t dispatch_phone(httpd_req_t *request) { return serve(request, true); }

static esp_err_t start_server(const mobile_credentials_t *credentials, bool phone, bool permanent)
{
    const httpd_uri_t get = {.uri = phone ? "/v1/config" : "/v1/*", .method = HTTP_GET,
                             .handler = phone ? dispatch_phone : dispatch};
    const httpd_uri_t post = {.uri = phone ? "/setup/confirm" : "/v1/*", .method = HTTP_POST,
                              .handler = phone ? dispatch_phone : dispatch};
    httpd_ssl_config_t settings = HTTPD_SSL_CONFIG_DEFAULT();
    settings.port_secure = phone ? PHONE_PORT : MOBILE_PORT;
    if (phone) settings.httpd.ctrl_port = PHONE_PORT;
    settings.transport_mode = HTTPD_SSL_TRANSPORT_SECURE;
    settings.session_tickets = false;
    settings.tls_handshake_timeout_ms = 3000;
#ifdef LIGHTHOME_PHONE_POWER
    // Only the opt-in persistent profile reads sealed permissions on requests.
    // NVS must run on internal RAM, never the default external phone stack.
    persistent_listener=phone && permanent;
    if (persistent_listener) {
        settings.user_cb=power_session;
        settings.httpd.stack_size=16384;
    }
#else
    (void)permanent;
#endif
    #if CONFIG_SPIRAM && CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
    if (phone) {
#ifdef LIGHTHOME_PHONE_POWER
        if (!permanent)
#endif
            settings.httpd.task_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
        settings.httpd.stack_size = 16384;
    }
#endif
    settings.httpd.max_open_sockets = 1;
    settings.httpd.backlog_conn = 2;
    settings.httpd.max_uri_handlers = 2;
#ifdef LIGHTHOME_PHONE_POWER
    if (persistent_listener) settings.httpd.max_uri_handlers=3;
#endif
    settings.httpd.max_uri_len = 128;
    settings.httpd.recv_wait_timeout = 2;
    settings.httpd.send_wait_timeout = 2;
    if (!phone) settings.httpd.uri_match_fn = httpd_uri_match_wildcard;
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
        mobile_port = settings.port_secure;
        result = httpd_register_uri_handler(mobile_server, &get);
        if (result == ESP_OK) result = httpd_register_uri_handler(mobile_server, &post);
#ifdef LIGHTHOME_PHONE_POWER
        if (result==ESP_OK && persistent_listener) {
            const httpd_uri_t power={.uri="/v1/power",.method=HTTP_POST,.handler=dispatch_phone};
            result=httpd_register_uri_handler(mobile_server,&power);
        }
#endif
        if (result != ESP_OK && httpd_ssl_stop(mobile_server) == ESP_OK) mobile_server = NULL;
    }
    accepting_requests = result == ESP_OK;
    return result;
}

#include "phone_restore.inc"

static int start_listener(int argc, bool phone, const char *stamp, bool remember)
{
    if (argc != (phone ? 2 : 1) || mobile_server || !lh_wifi_ready()) return 1;
    if (phone ? !prepare_phone(stamp) : !clock_valid(false)) {
        clear_snapshot();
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
        lh_wifi_ready() && clock_valid(phone) && valid_credentials(credentials)) {
        // Each listener gets only the dedicated CA entered for this start.
        if (!remember || (restore_timer && !lh_admin_pending() && remember_profile(credentials))) {
            persisted=remember;
            paused=!remember;
            result = start_server(credentials, phone, remember);
            if (remember) schedule_read(5);
        }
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
        if (!mobile_server) clear_snapshot();
        puts("Mobile start failed. Check mobile-status, TLS credential format and trusted UTC.");
        return 1;
    }
    printf("Mobile HTTPS listener started on port %d. Client certificate required.\n", mobile_port);
    return 0;
}

static int mobile_start(int argc, char **argv)
{
    if (atomic_flag_test_and_set(&changing)) return 1;
    bool phone=strcmp(argv[0],"mobile-start")!=0;
    bool remember=!strcmp(argv[0],"mobile-remember");
    int rc=start_listener(argc,phone,argc==2?argv[1]:NULL,remember);
    atomic_flag_clear(&changing);
    return rc;
}

static int mobile_stop(int argc, char **argv)
{
    (void)argv;
    if (argc != 1 || atomic_flag_test_and_set(&changing)) return 1;
    paused=true;
    schedule_read(0);
    accepting_requests = false;
    if (mobile_server && httpd_ssl_stop(mobile_server) != ESP_OK) {
        atomic_flag_clear(&changing);
        puts("Mobile listener stop failed. Check mobile-status.");
        return 1;
    }
    mobile_server = NULL;
    clear_snapshot();
    atomic_flag_clear(&changing);
    puts("Mobile HTTPS listener stopped.");
    return 0;
}

static int mobile_status(int argc, char **argv)
{
    (void)argv;
    if (argc != 1) return 1;
    if (atomic_flag_test_and_set(&changing)) {puts("mobile_busy=1");return 1;}
    printf("mobile_persistent=%d synced=%d time_failures=%u\n",persisted,synced,time_failures);
    printf("mobile_listening=%d mobile_armed=%d port=%d wifi_ready=%d clock_valid=%d\n",
           mobile_server != NULL, accepting_requests, mobile_port, lh_wifi_ready(), clock_valid(mobile_port == PHONE_PORT));
    atomic_flag_clear(&changing);
    esp_netif_t *station = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t address;
    if (station && esp_netif_get_ip_info(station, &address) == ESP_OK && address.ip.addr != 0) {
        printf("mobile_ipv4=" IPSTR "\n", IP2STR(&address.ip));
    }
    return 0;
}

void lh_mobile_https_register_console(void)
{
    init_restore();
    const esp_console_cmd_t commands[] = {
        {.command = "mobile-start", .help = "Start mTLS administration after hidden TLS credential input",
         .func = mobile_start},
        {.command = "mobile-phone", .help = "UNIX_UTC: start read-only phone access for 20 minutes",
         .func = mobile_start},
        {.command="mobile-remember", .help="UNIX_UTC: seal dedicated read-only phone identity for boot", .func=mobile_start},
        {.command = "mobile-stop", .help = "Stop mTLS administration", .func = mobile_stop},
        {.command = "mobile-status", .help = "Show mTLS listener status", .func = mobile_status},
    };
    for (size_t i = 0; i < sizeof(commands) / sizeof(*commands); i++) {
        ESP_ERROR_CHECK(esp_console_cmd_register(&commands[i]));
    }
}
