#pragma once
#include <stdint.h>
#include <stdbool.h>
void lh_homekit_start(void);
const char *lh_homekit_status(unsigned *devices,bool *paired);
bool lh_homekit_provision(const uint8_t record[404]);
bool lh_homekit_reopen(uint64_t expected);
