#pragma once
void lh_lab_observer_register_console(void);
void lh_lab_observer_autostart(void);
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
// Check the exact topology loaded by the Rust task on every transport restart.
bool lh_lab_observer_bound(const uint8_t *data,size_t len,uint64_t revision,
                           uint64_t local,uint64_t peer);
