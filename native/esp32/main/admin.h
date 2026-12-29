#pragma once
void lh_admin_start(void);
#include <stdbool.h>
#include <stdint.h>
bool lh_admin_pending(void);
// Authenticated callers only. Supply LH_CONFIG_MAX scratch bytes.
bool lh_zigbee_request(uint8_t op,uint64_t rev,uint8_t *scratch,char result[320]);
