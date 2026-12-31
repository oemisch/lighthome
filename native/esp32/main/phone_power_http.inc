// Single-socket HTTPS worker. Session tickets are disabled. The peer hash is
// computed from the verified TLS leaf, never from client-provided headers.
#if defined(ESP_PLATFORM) || !defined(LH_PHONE_HTTP_HOST_TEST)
#include "esp_tls.h"
#include "mbedtls/ssl.h"
#include "mbedtls/sha256.h"
#include "phone_power.h"
#endif

static int power_fd=-1;
static uint8_t power_peer[32];
static bool persistent_listener;

#if defined(ESP_PLATFORM) || !defined(LH_PHONE_HTTP_HOST_TEST)
static void power_session(esp_https_server_user_cb_arg_t *event)
{
    power_fd=-1;
    memset(power_peer,0,sizeof power_peer);
    if (event->user_cb_state!=HTTPD_SSL_USER_CB_SESS_CREATE) return;
    mbedtls_ssl_context *ssl=esp_tls_get_ssl_context(event->tls);
    if (!ssl || mbedtls_ssl_get_verify_result(ssl)) return;
    const mbedtls_x509_crt *peer=mbedtls_ssl_get_peer_cert(ssl);
    int fd=-1;
    if (peer && peer->raw.len && peer->raw.len<=DER_LIMIT &&
        !mbedtls_x509_crt_get_ca_istrue(peer) && peer->ext_key_usage.buf.len &&
        !mbedtls_x509_crt_check_extended_key_usage(peer,MBEDTLS_OID_CLIENT_AUTH,
            MBEDTLS_OID_SIZE(MBEDTLS_OID_CLIENT_AUTH)) &&
        esp_tls_get_conn_sockfd(event->tls,&fd)==ESP_OK &&
        !mbedtls_sha256(peer->raw.p,peer->raw.len,power_peer,0)) power_fd=fd;
}
#endif

static bool power_client(httpd_req_t *r)
{
    return persistent_listener && power_fd>=0 && httpd_req_to_sockfd(r)==power_fd;
}

static esp_err_t power_post(httpd_req_t *r)
{
    httpd_resp_set_hdr(r,"Cache-Control","no-store");
    httpd_resp_set_type(r,"application/json");
    if (!power_client(r)) {
        httpd_resp_set_status(r,"403 Forbidden");
        return httpd_resp_sendstr(r,"{\"error\":\"forbidden\"}");
    }
    char body[63],type[16],receipt[144];
    enum lh_power_result result=LH_POWER_INVALID;
    if (r->content_len>=5 && r->content_len<=sizeof body &&
        !httpd_req_get_hdr_value_len(r,"Transfer-Encoding") &&
        httpd_req_get_hdr_value_str(r,"Content-Type",type,sizeof type)==ESP_OK &&
        !strcmp(type,"text/plain")) {
        int64_t start=esp_timer_get_time();
        size_t used=0;
        while (used<r->content_len) {
            int n=httpd_req_recv(r,body+used,r->content_len-used);
            if (n<=0 || esp_timer_get_time()-start>=2000000) return unavailable(r);
            used+=(size_t)n;
        }
        if (!snapshot || !accepting_requests || !clock_valid(true) || !lh_wifi_ready() ||
            !lh_admin_live_revision(snapshot_revision)) return unavailable(r);
        result=lh_power_execute(snapshot_revision,power_peer,body,used,receipt);
    }
    switch (result) {
    case LH_POWER_ACCEPTED:
        httpd_resp_set_status(r,"202 Accepted");
        return httpd_resp_sendstr(r,receipt);
    case LH_POWER_INVALID:
        httpd_resp_set_status(r,"400 Bad Request");
        return httpd_resp_sendstr(r,"{\"error\":\"invalid_request\"}");
    case LH_POWER_DENIED:
        httpd_resp_set_status(r,"409 Conflict");
        return httpd_resp_sendstr(r,"{\"error\":\"scope_changed\"}");
    default:
        return unavailable(r);
    }
}
