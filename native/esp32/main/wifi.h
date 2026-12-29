#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
void lh_wifi_register_console(void);
bool lh_wifi_ready(void);
unsigned lh_wifi_scope(void);
// Runs in the console task. No board echo/history; abort with Ctrl-C.
// Terminal local echo must be off. Idle/total timeouts and queued-paste
// rejection are handled by the hidden reader.
bool lh_hidden_input(const char *prompt, char *out, size_t capacity);
void lh_wipe(void *ptr, size_t len);
void lh_wifi_reconnect(void);
void lh_wifi_missing_route(void);
typedef struct { char ssid[33], password[65]; uint8_t band; } lh_wifi_credentials_t;
bool lh_wifi_prompt(lh_wifi_credentials_t *credentials,uint8_t band);
bool lh_wifi_start_saved(const lh_wifi_credentials_t *credentials);
bool lh_wifi_capture(lh_wifi_credentials_t *credentials);
void lh_wifi_lab_autostart(void);

bool lh_wifi_lab_saved(void);
