#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

// Inputs belong to the factory fixture. Never derive them from a Matter code.
// The archive is encrypted with a separate random password carried by the label.
typedef struct {
    uint8_t verifier[32]; // SHA-256 of the 64 lowercase hex bearer characters
    uint8_t archive[4096];
    size_t size;
} lh_hub_grant_t;

typedef struct {
    int64_t deadline_us;
    unsigned remaining;
} lh_claim_window_t;

// Serialized by a single HTTPS worker. Commit must be create-only and durable.
bool lh_claim_consume(lh_claim_window_t *window, const lh_hub_grant_t *grant,
                      const char *authorization, int64_t now_us, bool (*commit)(void));

// Blocking fixture entry point only. Caller owns buffers until return.
// No console, boot or network route can arm this on a household unit.
bool lh_claim_lab_run(const lh_hub_grant_t *grant, const uint8_t *cert, size_t cert_len,
                      const uint8_t *key, size_t key_len, uint16_t port);
