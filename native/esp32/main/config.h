#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "peer_journal.h"
#define LH_CONFIG_MAX 8192
void lh_config_register_console(void);
// Returns byte count, zero for absent, negative for invalid/unavailable storage.
int lh_config_load(uint8_t *out,size_t cap,uint64_t *revision);
bool lh_plan_digest(const uint8_t *data,size_t len,uint8_t out[32]);
bool lh_config_validate(const uint8_t *data,size_t len);
bool lh_config_summary(const uint8_t *data,size_t len,uint8_t *lamps,uint8_t *wheels);
bool lh_config_color_changed(const uint8_t *old,size_t old_len,const uint8_t *next,size_t next_len);
size_t lh_config_effective_color(const uint8_t *data,size_t len,uint8_t *out,size_t cap);
bool lh_config_boot_valid(const uint8_t *data,size_t len,uint64_t local,bool *zigbee);
bool lh_config_owned_peers_valid(const uint8_t *data,size_t len,uint64_t local,const lh_peer_ledger_t *ledger);
