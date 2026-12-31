#include "renewal.h"
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "mbedtls/oid.h"
#include "mbedtls/platform_time.h"
#include "mbedtls/x509_crt.h"

#ifndef MBEDTLS_HAVE_TIME_DATE
#error "Renewal requires certificate validity checks"
#endif

static bool equal(const mbedtls_x509_buf *a, const mbedtls_x509_buf *b)
{
    return a->len && a->len == b->len && !memcmp(a->p, b->p, a->len);
}

// UTC day differences without local timezone or DST adjustments. All dates
// are already parsed and range-checked by Mbed TLS.
static int64_t seconds(const mbedtls_x509_time *t)
{
    static const int before[] = {0,31,59,90,120,151,181,212,243,273,304,334};
    int year = t->year - 1;
    int64_t days = year * 365 + year / 4 - year / 100 + year / 400;
    if (t->mon > 2 && t->year % 4 == 0 && (t->year % 100 != 0 || t->year % 400 == 0)) days++;
    days += before[t->mon - 1] + t->day - 1;
    return days * 86400 + t->hour * 3600 + t->min * 60 + t->sec;
}

static bool client(mbedtls_x509_crt *leaf, mbedtls_x509_crt *ca)
{
    uint32_t flags = 0;
    return leaf->version == 3 && !leaf->issuer_id.len && !leaf->subject_id.len &&
           !mbedtls_x509_crt_get_ca_istrue(leaf) &&
           leaf->MBEDTLS_PRIVATE(sig_md) == MBEDTLS_MD_SHA256 &&
           leaf->MBEDTLS_PRIVATE(sig_pk) == MBEDTLS_PK_ECDSA &&
           mbedtls_pk_can_do(&leaf->pk, MBEDTLS_PK_ECDSA) &&
           mbedtls_ecp_keypair_get_group_id(mbedtls_pk_ec(leaf->pk)) == MBEDTLS_ECP_DP_SECP256R1 &&
           leaf->MBEDTLS_PRIVATE(key_usage) == MBEDTLS_X509_KU_DIGITAL_SIGNATURE &&
           !leaf->ext_key_usage.next &&
           MBEDTLS_OID_CMP(MBEDTLS_OID_CLIENT_AUTH, &leaf->ext_key_usage.buf) == 0 &&
           mbedtls_x509_crt_verify(leaf, ca, NULL, NULL, &flags, NULL, NULL) == 0 && !flags;
}

int lh_renew_validate(const unsigned char *old_der, size_t old_len,
                      const unsigned char *new_der, size_t new_len,
                      const unsigned char *ca_der, size_t ca_len)
{
    if (!old_der || !old_len || old_len > 768 || !new_der || !new_len || new_len > 768 ||
        !ca_der || !ca_len || ca_len > 1536) return 0;
    mbedtls_x509_crt prior, next, ca;
    mbedtls_x509_time now;
    mbedtls_x509_crt_init(&prior);
    mbedtls_x509_crt_init(&next);
    mbedtls_x509_crt_init(&ca);
    int ok = 0;
    if (mbedtls_x509_crt_parse_der(&ca, ca_der, ca_len) || ca.raw.len != ca_len ||
        !mbedtls_x509_crt_get_ca_istrue(&ca) ||
        !(ca.MBEDTLS_PRIVATE(key_usage) & MBEDTLS_X509_KU_KEY_CERT_SIGN) ||
        mbedtls_x509_crt_parse_der(&prior, old_der, old_len) || prior.raw.len != old_len ||
        mbedtls_x509_crt_parse_der(&next, new_der, new_len) || next.raw.len != new_len ||
        !client(&prior, &ca) || !client(&next, &ca) ||
        !equal(&prior.pk_raw, &next.pk_raw) || !equal(&prior.subject_raw, &next.subject_raw) ||
        !equal(&prior.issuer_raw, &next.issuer_raw) || !equal(&prior.v3_ext, &next.v3_ext) ||
        equal(&prior.serial, &next.serial) || mbedtls_x509_time_gmtime(mbedtls_time(NULL), &now)) goto done;

    int64_t remaining = seconds(&prior.valid_to) - seconds(&now);
    int64_t lifetime = seconds(&next.valid_to) - seconds(&next.valid_from);
    ok = remaining > 0 && remaining <= 30 * 86400 &&
         mbedtls_x509_time_cmp(&next.valid_from, &now) <= 0 &&
         mbedtls_x509_time_cmp(&next.valid_from, &prior.valid_from) >= 0 &&
         mbedtls_x509_time_cmp(&next.valid_to, &prior.valid_to) > 0 &&
         mbedtls_x509_time_cmp(&next.valid_to, &ca.valid_to) <= 0 &&
         lifetime <= 365 * 86400 + 300;
done:
    mbedtls_x509_crt_free(&prior);
    mbedtls_x509_crt_free(&next);
    mbedtls_x509_crt_free(&ca);
    return ok;
}
