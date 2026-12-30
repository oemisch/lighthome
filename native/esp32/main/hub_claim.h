#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "hub_clock.h"

// Provisioning fixture supplies a dedicated per-hub CA. Never send its key.
typedef struct {
    uint8_t verifier[32];
    const uint8_t *issuer_key;
    size_t key_len;
    const uint8_t *issuer_certificate;
    size_t issuer_len;
    const char *not_before;
    const char *not_after;
#ifdef LIGHTHOME_HUB_BOOT_LAB
    const lh_clock_source_t *lab_time;
#endif
} lh_hub_grant_t;

typedef struct {
    int64_t deadline_us;
    unsigned remaining;
} lh_claim_window_t;

#define LH_CLAIM_MAX 768
typedef struct {
    uint8_t id[32]; // SHA-256 of exact, signed PKCS#10 request
    uint8_t verifier[32];
    uint32_t size;
    uint8_t leaf[LH_CLAIM_MAX];
} lh_pending_t;

// Caller supplies serialized execution and a fresh monotonic deadline.
bool lh_claim_issue(lh_claim_window_t *window, const lh_hub_grant_t *grant,
                    const char *authorization, int64_t now_us,
                    const uint8_t *csr, size_t size, lh_pending_t *out);
// Peer MUST come from a verified mTLS session, never the request body.
bool lh_claim_confirm(const uint8_t *peer, size_t len, int64_t now, int64_t deadline);
bool lh_claim_authorized(const uint8_t *peer, size_t len);
// Blocking fixture entry point only. Caller owns buffers until return.
// No console, boot or network route can arm this on a household unit.
bool lh_claim_lab_run(const lh_hub_grant_t *grant, const uint8_t *cert, size_t cert_len,
                      const uint8_t *key, size_t key_len, uint16_t port);
