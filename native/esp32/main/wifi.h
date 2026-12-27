#pragma once
#include <stdbool.h>
#include <stddef.h>
void lh_wifi_register_console(void);
bool lh_wifi_ready(void);
unsigned lh_wifi_scope(void);
// Runs in the console task. No echo or history; abort with Ctrl-C.
bool lh_hidden_input(const char *prompt, char *out, size_t capacity);
void lh_wipe(void *ptr, size_t len);
void lh_wifi_reconnect(void);
