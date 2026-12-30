#pragma once
#include <stdbool.h>

// USB console only. Requires Wi-Fi entropy and an empty HomeKit store.
// Never supply the code as a command argument or print the entered value.
bool lh_homekit_setup_prompt(void);
