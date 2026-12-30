#pragma once
#include <stdbool.h>
#include <stdint.h>

// 0 if absent, 1 if provisioned, -1 if unavailable or invalid.
int lh_homekit_store_status(void);
// Create only. No raw HomeKit setup code is accepted or stored.
bool lh_homekit_store_provision(const char id[5],const uint8_t salt[16],const uint8_t verifier[384]);
// The SDK ignores some keystore failures. Gate startup and control on this.
bool lh_homekit_store_ok(void);
