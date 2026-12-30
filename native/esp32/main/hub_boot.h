#pragma once
#include "hub_clock.h"
#include <stddef.h>

#define LH_BOOT_DER_MAX 1536
typedef struct {
    uint8_t bytes[LH_BOOT_DER_MAX];
    uint32_t size;
} lh_boot_der_t;

// The issuer PRIVATE key and label grant never enter the owner boot record.
typedef struct {
    lh_boot_der_t server, key, clients;
    lh_clock_source_t clock;
} lh_owner_profile_t;

bool lh_boot_valid(const lh_owner_profile_t *p, const uint8_t *peer, size_t peer_size);
#ifdef LIGHTHOME_HUB_BOOT_LAB
bool lh_boot_install(const lh_owner_profile_t *p);
void lh_boot_start(void);
bool lh_boot_time_ok(void);
bool lh_boot_refresh(void);
bool lh_boot_serve(const lh_owner_profile_t *p);
#endif
