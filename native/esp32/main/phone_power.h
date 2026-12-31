#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

// Owner PSK administration only. No phone endpoint can call these.
bool lh_power_authorize(uint64_t revision,const uint8_t principal[32],const char *id);
bool lh_power_revoke(void);

// Call only for the verified peer of a current, time-checked mTLS session.
bool lh_power_scope(uint64_t revision,const uint8_t principal[32],char target[41]);
enum lh_power_result { LH_POWER_DENIED, LH_POWER_ACCEPTED, LH_POWER_UNAVAILABLE, LH_POWER_INVALID };
enum lh_power_result lh_power_execute(uint64_t revision,const uint8_t principal[32],
    const char *body,size_t length,char receipt[144]);
