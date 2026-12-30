#include "hub_claim.h"
#include <string.h>
#include "mbedtls/constant_time.h"
#include "mbedtls/oid.h"
#include "mbedtls/sha256.h"
#include "mbedtls/x509_csr.h"
#include "mbedtls/x509_crt.h"
#ifdef ESP_PLATFORM
#include "esp_random.h"
#include "vault.h"
#else
#include <stdlib.h>
#include "hub_test_storage.h"
#endif

static int random_bytes(void *unused, unsigned char *buf, size_t n)
{
    (void)unused;
#ifdef ESP_PLATFORM
    esp_fill_random(buf, n);
#else
    arc4random_buf(buf, n);
#endif
    return 0;
}

// Only the proof-of-possession key is copied from the CSR. Never honor
// requested extensions, CA permissions, subject, issuer or validity.
static bool issue_leaf(const lh_hub_grant_t *g, const uint8_t *der, size_t len, lh_pending_t *out)
{
    mbedtls_x509_csr csr;
    mbedtls_pk_context issuer;
    mbedtls_x509write_cert crt;
    mbedtls_x509_csr_init(&csr);
    mbedtls_pk_init(&issuer);
    mbedtls_x509write_crt_init(&crt);
    uint8_t hash[32], serial[16];
    random_bytes(NULL, serial, sizeof serial);
    serial[0] = (serial[0] & 0x7f) | 1;
    bool ok = false;
    mbedtls_asn1_sequence eku = {.buf = {.tag = MBEDTLS_ASN1_OID,
        .len = MBEDTLS_OID_SIZE(MBEDTLS_OID_CLIENT_AUTH),
        .p = (unsigned char *)MBEDTLS_OID_CLIENT_AUTH}};
    if (mbedtls_x509_csr_parse_der(&csr, der, len) || csr.raw.len != len ||
        csr.MBEDTLS_PRIVATE(sig_md) != MBEDTLS_MD_SHA256 ||
        csr.MBEDTLS_PRIVATE(sig_pk) != MBEDTLS_PK_ECDSA ||
        !mbedtls_pk_can_do(&csr.pk, MBEDTLS_PK_ECDSA) ||
        mbedtls_ecp_keypair_get_group_id(mbedtls_pk_ec(csr.pk)) != MBEDTLS_ECP_DP_SECP256R1 ||
        mbedtls_sha256(csr.cri.p, csr.cri.len, hash, 0) ||
        mbedtls_pk_verify(&csr.pk, MBEDTLS_MD_SHA256, hash, sizeof hash,
                          csr.MBEDTLS_PRIVATE(sig).p, csr.MBEDTLS_PRIVATE(sig).len) ||
        mbedtls_pk_parse_key(&issuer, g->issuer_key, g->key_len, NULL, 0, random_bytes, NULL)) goto done;
    mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(&crt, &csr.pk);
    mbedtls_x509write_crt_set_issuer_key(&crt, &issuer);
    if (mbedtls_x509write_crt_set_serial_raw(&crt, serial, sizeof serial) ||
        mbedtls_x509write_crt_set_issuer_name(&crt, "CN=LightHome Clients CA") ||
        mbedtls_x509write_crt_set_subject_name(&crt, "CN=LightHome Owner") ||
        mbedtls_x509write_crt_set_validity(&crt, g->not_before, g->not_after) ||
        mbedtls_x509write_crt_set_basic_constraints(&crt, 0, -1) ||
        mbedtls_x509write_crt_set_key_usage(&crt, MBEDTLS_X509_KU_DIGITAL_SIGNATURE) ||
        mbedtls_x509write_crt_set_ext_key_usage(&crt, &eku)) goto done;
    int n = mbedtls_x509write_crt_der(&crt, out->leaf, sizeof out->leaf, random_bytes, NULL);
    if (n > 0 && n <= LH_CLAIM_MAX) {
        memmove(out->leaf, out->leaf + sizeof out->leaf - n, n);
        memset(out->leaf + n, 0, sizeof out->leaf - n);
        out->size = n;
        ok = true;
    }
done:
    mbedtls_x509write_crt_free(&crt);
    mbedtls_pk_free(&issuer);
    mbedtls_x509_csr_free(&csr);
    return ok;
}

bool lh_claim_issue(lh_claim_window_t *w, const lh_hub_grant_t *g, const char *header,
                    int64_t now, const uint8_t *csr, size_t len, lh_pending_t *out)
{
    if (!w || !g || !out || !w->remaining || now < 0 || now >= w->deadline_us) return false;
    --w->remaining;
    uint8_t digest[32], id[32];
    if (!header || strlen(header) != 71 || memcmp(header, "Bearer ", 7) ||
        strspn(header + 7, "0123456789abcdef") != 64 || !csr || !len || len > LH_CLAIM_MAX ||
        mbedtls_sha256((const uint8_t *)header + 7, 64, digest, 0) ||
        mbedtls_ct_memcmp(digest, g->verifier, sizeof digest) ||
        mbedtls_sha256(csr, len, id, 0) || !lh_claim_unused()) return false;
    int stored = lh_claim_load((uint8_t *)out, sizeof *out);
    if (stored != 0) {
        return stored == sizeof *out && out->size && out->size <= LH_CLAIM_MAX &&
               !memcmp(out->id, id, sizeof id) && !mbedtls_ct_memcmp(out->verifier, digest, sizeof digest);
    }
    memset(out, 0, sizeof *out);
    memcpy(out->id, id, sizeof id);
    memcpy(out->verifier, digest, sizeof digest);
    return issue_leaf(g, csr, len, out) && lh_claim_stage((const uint8_t *)out, sizeof *out);
}

static bool matches(const uint8_t *peer, size_t len)
{
    lh_pending_t pending;
    return peer && len && len <= LH_CLAIM_MAX &&
        lh_claim_load((uint8_t *)&pending, sizeof pending) == sizeof pending &&
        pending.size == len && !memcmp(peer, pending.leaf, len);
}

bool lh_claim_confirm(const uint8_t *peer, size_t len, int64_t now, int64_t deadline)
{
    if (!matches(peer, len)) return false;
    if (lh_claim_committed()) return true; // lost final acknowledgement
    return now >= 0 && now < deadline && lh_claim_mark_used();
}

bool lh_claim_authorized(const uint8_t *peer, size_t len)
{
    return lh_claim_committed() && matches(peer, len);
}

#ifdef ESP_PLATFORM
#include "esp_https_server.h"
#include "hub_boot.h"
#include "esp_tls.h"
#include "mbedtls/ssl.h"
#include "dcl.h"
#include "mobile_https.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/platform_util.h"
#include "vault.h"
#include "wifi.h"
#include <stdatomic.h>

static atomic_flag busy = ATOMIC_FLAG_INIT;
static atomic_flag transaction = ATOMIC_FLAG_INIT;
// The dedicated mTLS HTTPD worker has exactly one socket. TLS callbacks
// and request handlers execute serially on it. No session tickets.
static int peer_fd = -1;
static const mbedtls_x509_crt *peer_cert;
static lh_claim_window_t window;
static const lh_hub_grant_t *active;
#ifdef LIGHTHOME_HUB_BOOT_LAB
static lh_owner_profile_t *install;
#endif

static void session_changed(esp_https_server_user_cb_arg_t *event)
{
    peer_fd = -1;
    peer_cert = NULL;
    if (event->user_cb_state != HTTPD_SSL_USER_CB_SESS_CREATE) return;
    mbedtls_ssl_context *tls = esp_tls_get_ssl_context(event->tls);
    if (!tls || mbedtls_ssl_get_verify_result(tls) != 0 ||
        esp_tls_get_conn_sockfd(event->tls, &peer_fd) != ESP_OK) return;
    peer_cert = mbedtls_ssl_get_peer_cert(tls);
}

static bool trusted_now(void)
{
#ifdef LIGHTHOME_HUB_BOOT_LAB
    if (!active) return lh_boot_time_ok();
#endif
    uint64_t utc;
    return lh_dcl_trusted_time(&utc);
}

static esp_err_t authenticated(httpd_req_t *r)
{
    httpd_resp_set_hdr(r, "Connection", "close");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    if (peer_cert && peer_fd >= 0 && httpd_req_to_sockfd(r) == peer_fd &&
        !r->content_len && lh_wifi_ready() && trusted_now() &&
        !atomic_flag_test_and_set(&transaction)) {
        const mbedtls_x509_buf *peer = &peer_cert->raw;
        bool confirm = r->method == HTTP_POST && !strcmp(r->uri, "/setup/confirm");
        bool valid = confirm ?
            lh_claim_confirm(peer->p, peer->len, esp_timer_get_time(), window.deadline_us) :
            r->method == HTTP_GET && !strcmp(r->uri, "/v1/config") &&
            lh_claim_authorized(peer->p, peer->len);
#ifdef LIGHTHOME_HUB_BOOT_LAB
        if (valid && confirm && active) valid = lh_boot_install(install);
#endif
        atomic_flag_clear(&transaction);
        if (valid) {
            if (confirm) {
                httpd_resp_set_status(r, "204 No Content");
                httpd_resp_send(r, NULL, 0);
            } else {
                (void)lh_mobile_handle(r);
            }
            return ESP_FAIL;
        }
    }
    httpd_resp_set_status(r, "403 Forbidden");
    httpd_resp_send(r, NULL, 0);
    return ESP_FAIL;
}

static esp_err_t redeem(httpd_req_t *r)
{
    char header[72] = {0};
    uint8_t csr[LH_CLAIM_MAX];
    lh_pending_t pending;
    bool valid = !strcmp(r->uri, "/setup/claim") && r->content_len && r->content_len <= sizeof csr &&
        httpd_req_get_hdr_value_str(r, "Authorization", header, sizeof header) == ESP_OK;
    size_t read = 0;
    while (valid && read < r->content_len) {
        int n = httpd_req_recv(r, (char *)csr + read, r->content_len - read);
        if (n <= 0) valid = false;
        else read += n;
    }
    bool ok = false;
    uint64_t utc;
    if (lh_wifi_ready() && lh_dcl_trusted_time(&utc) && !atomic_flag_test_and_set(&transaction)) {
        ok = lh_claim_issue(&window, active, valid ? header : NULL,
                            esp_timer_get_time(), csr, read, &pending);
        atomic_flag_clear(&transaction);
    }
    mbedtls_platform_zeroize(header, sizeof header);
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    httpd_resp_set_hdr(r, "Connection", "close");
    if (ok) {
        httpd_resp_set_type(r, "application/pkix-cert");
        httpd_resp_send(r, (const char *)pending.leaf, pending.size);
    } else {
        httpd_resp_set_status(r, "403 Forbidden");
        httpd_resp_send(r, NULL, 0);
    }
    return ESP_FAIL;
}

static bool serve(const lh_hub_grant_t *grant, const uint8_t *cert, size_t cert_len,
                  const uint8_t *key, size_t key_len, uint16_t port, bool boot)
{
    uint64_t utc;
    if (!grant || !grant->issuer_certificate || !grant->issuer_len ||
        (!boot && (!grant->issuer_key || !grant->key_len || !grant->not_before || !grant->not_after ||
                   !lh_dcl_trusted_time(&utc))) || !cert || !key || !cert_len || !key_len || port < 49152 ||
        !lh_wifi_ready() || atomic_flag_test_and_set(&busy)) return false;
    bool started = false;
    bool owned = lh_claim_committed();
    if (!owned && (boot || !lh_claim_unused())) goto done;
#ifdef LIGHTHOME_HUB_BOOT_LAB
    if (!boot) {
        if (!grant->lab_time || cert_len > LH_BOOT_DER_MAX || key_len > LH_BOOT_DER_MAX ||
            grant->issuer_len > LH_BOOT_DER_MAX) goto done;
        install = calloc(1, sizeof *install);
        if (!install) goto done;
        install->server.size = cert_len;
        install->key.size = key_len;
        install->clients.size = grant->issuer_len;
        memcpy(install->server.bytes, cert, cert_len);
        memcpy(install->key.bytes, key, key_len);
        memcpy(install->clients.bytes, grant->issuer_certificate, grant->issuer_len);
        install->clock = *grant->lab_time;
    }
#endif
    httpd_ssl_config_t s = HTTPD_SSL_CONFIG_DEFAULT();
    s.port_secure = port;
    s.session_tickets = false;
    s.tls_handshake_timeout_ms = 3000;
    s.httpd.stack_size = 16384;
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
    httpd_handle_t setup = NULL, admin = NULL;
    window = (lh_claim_window_t){esp_timer_get_time() + 120000000, 5};
    active = boot ? NULL : grant;
    const httpd_uri_t claim = {.uri="/setup/claim", .method=HTTP_POST, .handler=redeem};
    const httpd_uri_t confirm = {.uri="/setup/confirm", .method=HTTP_POST, .handler=authenticated};
    const httpd_uri_t config = {.uri="/v1/config", .method=HTTP_GET, .handler=authenticated};
    httpd_ssl_config_t m = s;
    m.port_secure = 8443;
    m.httpd.ctrl_port = 8443;
    m.cacert_pem = grant->issuer_certificate;
    m.cacert_len = grant->issuer_len;
    m.user_cb = session_changed;
    if (httpd_ssl_start(&admin, &m) != ESP_OK) goto stopped;
    if (httpd_register_uri_handler(admin, &confirm) != ESP_OK ||
        httpd_register_uri_handler(admin, &config) != ESP_OK) goto stopped;
    if (!owned) {
        if (httpd_ssl_start(&setup, &s) != ESP_OK) goto stopped;
        if (httpd_register_uri_handler(setup, &claim) != ESP_OK) goto stopped;
    }
    started = true;
#ifdef LIGHTHOME_HUB_BOOT_LAB
    if (boot) {
        while (lh_boot_refresh()) vTaskDelay(pdMS_TO_TICKS(10000));
    } else
#endif
    {
        while (esp_timer_get_time() < window.deadline_us)
            vTaskDelay(pdMS_TO_TICKS(100));
    }
stopped:
    // The fixture owns all buffers until both workers have stopped.
    if (setup) while (httpd_ssl_stop(setup) != ESP_OK) vTaskDelay(pdMS_TO_TICKS(100));
    if (admin) while (httpd_ssl_stop(admin) != ESP_OK) vTaskDelay(pdMS_TO_TICKS(100));
    active = NULL;
done:
#ifdef LIGHTHOME_HUB_BOOT_LAB
    if (install) {
        mbedtls_platform_zeroize(install,sizeof *install);
        free(install);
        install = NULL;
    }
#endif
    atomic_flag_clear(&busy);
    return started;
}

bool lh_claim_lab_run(const lh_hub_grant_t *grant, const uint8_t *cert, size_t cert_len,
                      const uint8_t *key, size_t key_len, uint16_t port)
{
    return serve(grant,cert,cert_len,key,key_len,port,false);
}

#ifdef LIGHTHOME_HUB_BOOT_LAB
bool lh_boot_serve(const lh_owner_profile_t *p)
{
    lh_hub_grant_t ca = {.issuer_certificate=p->clients.bytes,.issuer_len=p->clients.size};
    return lh_boot_time_ok() && serve(&ca,p->server.bytes,p->server.size,p->key.bytes,p->key.size,49152,true);
}
#endif
#endif
