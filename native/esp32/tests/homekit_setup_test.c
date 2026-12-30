#include "../main/homekit_setup.c"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

// Deliberately nonnumeric so no fixture is a usable access code.
static const char invalid[] = "abcdefgh";
static int state;
static int prompts;
static bool connected;
bool lh_wifi_ready(void) { return connected; }
bool lh_hidden_input(const char *prompt, char *out, size_t cap)
{
    assert(prompt && cap >= sizeof(invalid));
    ++prompts;
    memcpy(out, invalid, sizeof(invalid));
    return true;
}
void esp_fill_random(void *out, size_t len) { (void)out; (void)len; abort(); }
int lh_homekit_store_status(void) { return state; }
bool lh_homekit_store_provision(const char id[5], const uint8_t salt[16], const uint8_t verifier[384])
{
    (void)id;
    (void)salt;
    (void)verifier;
    abort();
}
int main(void)
{
    assert(!lh_homekit_setup_prompt() && prompts == 0);
    connected = true;
    state = -1;
    assert(!lh_homekit_setup_prompt() && prompts == 0);
    state = 1;
    assert(!lh_homekit_setup_prompt() && prompts == 0);
    state = 0;
    assert(!lh_homekit_setup_prompt() && prompts == 1);

    // Independent SHA-512 digest of the 384-byte verifier generated with
    // Espressif's factory group, zero salt, and the invalid string above.
    static const char expected[] =
        "4c5fc28f255b3008ff225c9b64c4ea1e256ffce9206764c1dea92d6bf7824800"
        "45d6139a364edc527c238dc9711b7561daea8d251f73610faec9b875d08ec582";
    uint8_t salt[16] = {0}, verifier[384], digest[64];
    assert(derive(invalid, salt, verifier));
    assert(!mbedtls_sha512(verifier, sizeof(verifier), digest, 0));
    char hex[sizeof(expected)];
    for (size_t i = 0; i < sizeof(digest); ++i) snprintf(hex + 2*i, 3, "%02x", digest[i]);
    assert(!strcmp(hex, expected));
    puts("HomeKit setup checks passed");
}
