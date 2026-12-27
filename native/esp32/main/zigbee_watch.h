#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_zigbee_core.h"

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
