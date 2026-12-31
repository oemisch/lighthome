#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Mirror of the Rust Device ABI in rules/src/homekit.rs. Only trusted,
// locally resolved direct Zigbee routes may supply these fields.
typedef struct {
    uint16_t aid;
    uint8_t slot, endpoint, profile, ieee[8];
    char name[41];
} lh_power_device_t;
_Static_assert(sizeof(lh_power_device_t)==54, "HomeKit device ABI");

typedef struct {
    lh_power_device_t device;
    bool enabled;
} lh_power_route_t;

typedef struct {
    uint8_t principal[32]; // digest of the explicitly authorized client leaf
    uint64_t revision;
    const char *target;
    bool allow_power;
} lh_power_grant_t;

// The transport authenticates the peer. Neither its digest nor the grant,
// revision of the trusted snapshot or route table comes from the HTTP body.
// Success means accepted for dispatch, not physical acknowledgement.
int lh_route_power(const uint8_t peer[32], const lh_power_grant_t *grant,
                 uint64_t active_revision, const lh_power_route_t *routes, size_t count,
                 const char *target, const char *revision, int on);
bool lh_power_id(const char *id);
