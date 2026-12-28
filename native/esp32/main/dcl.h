#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
// Physically authorized, current-boot clock; valid only for a short window.
bool lh_dcl_trusted_time(uint64_t *unix_seconds);
// Blocking HTTPS read on a dedicated worker (never the Matter poll task).
// Only the two fixed MainNet PKI endpoint prefixes are allowed.
// Positive byte count on 200 + complete body; -1 on any other result.
int lh_dcl_get(const char *path,uint8_t *out,size_t cap);
// Construct a fixed PKI certificate route from public DER issuer Name and
// 20-byte AKID, and decode exactly one PEM X.509 certificate.
bool lh_dcl_paa_path(const uint8_t *issuer,size_t len,const uint8_t *skid,char *out,size_t cap);
int lh_dcl_pem_der(const char *pem,size_t len,uint8_t *out,size_t cap);
void lh_dcl_register_console(void);
// Opaque, single-owner asynchronous lookup. poll: 0 pending, negative fail,
// positive bytes. Always release exactly once, including on cancellation.
void *lh_dcl_begin(const char *path,bool crl);
int lh_dcl_poll(void *job,uint8_t *out,size_t cap);
void lh_dcl_release(void *job);
