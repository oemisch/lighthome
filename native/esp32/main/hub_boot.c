#include "hub_boot.h"
#include "hub_claim.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/oid.h"
#include "mbedtls/platform_util.h"
#include <stdlib.h>
#include <string.h>
#ifdef ESP_PLATFORM
#include "esp_random.h"
#endif

static int rng(void *ctx, unsigned char *buf, size_t n)
{
    (void)ctx;
#ifdef ESP_PLATFORM
    esp_fill_random(buf, n);
#else
    arc4random_buf(buf, n);
#endif
    return 0;
}

static bool valid_der(const lh_boot_der_t *der)
{
    return der->size && der->size <= sizeof der->bytes;
}

bool lh_boot_valid(const lh_owner_profile_t *p, const uint8_t *peer, size_t peer_size)
{
    if (!p || !valid_der(&p->server) || !valid_der(&p->key) || !valid_der(&p->clients) ||
        !peer || !peer_size || peer_size > LH_CLAIM_MAX) return false;
    mbedtls_x509_crt server, ca, client;
    mbedtls_pk_context key;
    mbedtls_x509_crt_init(&server);
    mbedtls_x509_crt_init(&ca);
    mbedtls_x509_crt_init(&client);
    mbedtls_pk_init(&key);
    uint32_t flags = 0;
    bool ok = !mbedtls_x509_crt_parse_der(&server,p->server.bytes,p->server.size) &&
        !mbedtls_x509_crt_get_ca_istrue(&server) && server.ext_key_usage.buf.len &&
        !mbedtls_x509_time_is_future(&server.valid_from) && !mbedtls_x509_time_is_past(&server.valid_to) &&
        !mbedtls_x509_crt_check_extended_key_usage(&server,MBEDTLS_OID_SERVER_AUTH,MBEDTLS_OID_SIZE(MBEDTLS_OID_SERVER_AUTH)) &&
        !mbedtls_pk_parse_key(&key,p->key.bytes,p->key.size,NULL,0,rng,NULL) &&
        !mbedtls_pk_check_pair(&server.pk,&key,rng,NULL) &&
        !mbedtls_x509_crt_parse_der(&ca,p->clients.bytes,p->clients.size) &&
        mbedtls_x509_crt_get_ca_istrue(&ca) &&
        !mbedtls_x509_crt_check_key_usage(&ca,MBEDTLS_X509_KU_KEY_CERT_SIGN) &&
        !mbedtls_x509_crt_parse_der(&client,peer,peer_size) && !mbedtls_x509_crt_get_ca_istrue(&client) &&
        client.ext_key_usage.buf.len &&
        !mbedtls_x509_crt_check_extended_key_usage(&client,MBEDTLS_OID_CLIENT_AUTH,MBEDTLS_OID_SIZE(MBEDTLS_OID_CLIENT_AUTH)) &&
        !mbedtls_x509_crt_verify(&client,&ca,NULL,NULL,&flags,NULL,NULL) && !flags;
    mbedtls_pk_free(&key);
    mbedtls_x509_crt_free(&server);
    mbedtls_x509_crt_free(&ca);
    mbedtls_x509_crt_free(&client);
    return ok;
}

#ifdef LIGHTHOME_HUB_BOOT_LAB
#include "vault.h"
#include "wifi.h"
#include "dcl.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <sys/time.h>
#include <time.h>

static portMUX_TYPE clock_lock = portMUX_INITIALIZER_UNLOCKED;
static uint64_t epoch;
static int64_t sampled;
static const lh_owner_profile_t *profile;

static bool identity_valid(const lh_owner_profile_t *p)
{
    lh_pending_t owner;
    return lh_claim_committed() && lh_claim_load((uint8_t *)&owner,sizeof owner)==sizeof owner &&
           lh_boot_valid(p,owner.leaf,owner.size);
}

bool lh_boot_install(const lh_owner_profile_t *p)
{
    uint64_t utc;
    if (!p || !lh_dcl_trusted_time(&utc) || !identity_valid(p)) return false;
    uint64_t trusted;
    if (!lh_clock_read(&p->clock,utc > 5 ? utc - 5 : utc,&trusted) || trusted > utc+10) return false;
    lh_owner_profile_t *old = calloc(1,sizeof *old);
    if (!old) return false;
    int n = lh_owner_load((uint8_t *)old,sizeof *old);
    bool ok = n == sizeof *old ? !memcmp(old,p,sizeof *p) :
              n == 0 && lh_owner_create((const uint8_t *)p,sizeof *p,utc);
    mbedtls_platform_zeroize(old,sizeof *old);
    free(old);
    return ok;
}

bool lh_boot_time_ok(void)
{
    portENTER_CRITICAL(&clock_lock);
    uint64_t utc = epoch;
    int64_t start = sampled;
    portEXIT_CRITICAL(&clock_lock);
    return lh_clock_current(utc, esp_timer_get_time()-start, time(NULL));
}

// Only the dedicated owner task samples time. Never arm the commissioning lease.
bool lh_boot_refresh(void)
{
    if (!lh_wifi_ready() || !lh_claim_committed()) return false;
    if (lh_boot_time_ok() && esp_timer_get_time()-sampled < 600000000LL) return true;
    uint64_t floor, utc;
    if (!lh_owner_floor(&floor) || !lh_clock_read(&profile->clock, floor, &utc)) return false;
    if (epoch && utc+2 < epoch+(uint64_t)((esp_timer_get_time()-sampled)/1000000)) return false;
    if (!lh_owner_advance(utc)) return false;
    struct timeval t = {.tv_sec=(time_t)utc};
    if (settimeofday(&t,NULL) || !identity_valid(profile)) return false;
    portENTER_CRITICAL(&clock_lock);
    sampled = esp_timer_get_time();
    epoch = utc;
    portEXIT_CRITICAL(&clock_lock);
    return true;
}

static void owner_task(void *arg)
{
    (void)arg;
    lh_owner_profile_t *p = calloc(1,sizeof *p);
    if (p && lh_owner_load((uint8_t *)p,sizeof *p)==sizeof *p) {
        profile = p;
        while (lh_claim_committed()) {
            if (lh_boot_refresh()) (void)lh_boot_serve(p);
            vTaskDelay(pdMS_TO_TICKS(15000));
        }
        profile = NULL;
    }
    if (p) { mbedtls_platform_zeroize(p,sizeof *p); free(p); }
    vTaskDelete(NULL);
}

void lh_boot_start(void)
{
    if (lh_claim_committed()) (void)xTaskCreate(owner_task,"lh-owner",16384,NULL,2,NULL);
}
#endif
