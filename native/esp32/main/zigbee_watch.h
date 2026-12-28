#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_zigbee_core.h"
#include "rules.h"

#define LH_ZIGBEE_ENDPOINT 1

// Called with the Zigbee lock held or from the stack task.
void lh_watch_network_ready(bool ready);
bool lh_watch_configure(uint16_t short_address, uint8_t endpoint, const char *profile);
void lh_watch_stop(void);
bool lh_watch_active(void);
bool lh_watch_wheel(uint16_t endpoint);
void lh_watch_status(void);
void lh_watch_read_response(const esp_zb_zcl_cmd_read_attr_resp_message_t *response);

bool lh_watch_configure_at(unsigned position,uint16_t short_address,uint8_t endpoint,const char *profile);
bool lh_watch_route_begin(uint8_t mask);
bool lh_watch_route_alive(uint8_t mask);
void lh_watch_route_end(void);
bool lh_watch_route_event(uint16_t endpoint,uint8_t kind,uint64_t number,uint8_t count,uint64_t received);

typedef struct {
    uint64_t stamp;
    uint16_t mired,min,max;
    uint8_t on,level,valid,busy;
} lh_managed_reading_t;
bool lh_watch_managed_configure(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,uint8_t profile);
bool lh_watch_managed_snapshot(unsigned slot,lh_managed_reading_t *out);
bool lh_watch_managed_send(unsigned slot,uint64_t stamp,lh_command_t command);
void lh_watch_managed_stop(void);

// Exclusive read-only probe; call with the same Zigbee lock as managed lanes.
bool lh_watch_probe_begin(const uint8_t ieee[8],uint8_t endpoint,uint8_t profile);
bool lh_watch_probe_snapshot(lh_managed_reading_t *out);
void lh_watch_probe_end(void);
