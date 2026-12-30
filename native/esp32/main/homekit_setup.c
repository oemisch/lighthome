#include "homekit_setup.h"
#include "homekit_store.h"
#include "wifi.h"
#include "esp_random.h"
#include "mbedtls/bignum.h"
#include "mbedtls/dhm.h"
#include "mbedtls/sha512.h"
#include <string.h>

// Reject the reserved combinations in Espressif's HomeKit manufacturing tool.
static bool valid_digits(const char *digits)
{
    if (strlen(digits) != 8) return false;
    bool same = true, rising = true, falling = true;
    for (int i = 0; i < 8; ++i) {
        if (digits[i] < '0' || digits[i] > '9') return false;
        same &= digits[i] == digits[0];
        rising &= digits[i] == '1' + i;
        falling &= digits[i] == '8' - i;
    }
    return !(same || rising || falling);
}

// Reproduce the SDK factory verifier in RAM. RFC 5054's 3072-bit group uses
// the RFC 3526 prime with generator 5. Encode the verifier at fixed width,
// including leading zeroes, exactly as required by hap_setup_info_t.
static bool derive(const char digits[9], const uint8_t salt[16], uint8_t verifier[384])
{
    static const uint8_t prime[] = MBEDTLS_DHM_RFC3526_MODP_3072_P_BIN;
    _Static_assert(sizeof(prime) == 384, "unexpected SRP group");
    uint8_t input[] = "Pair-Setup:xxx-xx-xxx";
    memcpy(input + 11, digits, 3);
    memcpy(input + 15, digits + 3, 2);
    memcpy(input + 18, digits + 5, 3);
    uint8_t salted[16 + 64], digest[64];
    memcpy(salted, salt, 16);
    bool ok = mbedtls_sha512(input, sizeof(input) - 1, salted + 16, 0) == 0 &&
              mbedtls_sha512(salted, sizeof(salted), digest, 0) == 0;
    lh_wipe(input, sizeof(input));
    lh_wipe(salted, sizeof(salted));

    mbedtls_mpi n, g, x, v;
    mbedtls_mpi_init(&n);
    mbedtls_mpi_init(&g);
    mbedtls_mpi_init(&x);
    mbedtls_mpi_init(&v);
    ok = ok && mbedtls_mpi_read_binary(&n, prime, sizeof(prime)) == 0 &&
         mbedtls_mpi_lset(&g, 5) == 0 &&
         mbedtls_mpi_read_binary(&x, digest, sizeof(digest)) == 0 &&
         mbedtls_mpi_exp_mod(&v, &g, &x, &n, NULL) == 0 &&
         mbedtls_mpi_write_binary(&v, verifier, 384) == 0;
    lh_wipe(digest, sizeof(digest));
    mbedtls_mpi_free(&v);
    mbedtls_mpi_free(&x);
    mbedtls_mpi_free(&g);
    mbedtls_mpi_free(&n);
    return ok;
}

bool lh_homekit_setup_prompt(void)
{
    if (!lh_wifi_ready() || lh_homekit_store_status() != 0) return false;
    char digits[9] = {0}, repeat[9] = {0}, id[5] = {0};
    uint8_t salt[16], verifier[384];
    bool ok = lh_hidden_input("Choose a fresh random HomeKit code (8 digits, no dashes)", digits, sizeof(digits)) &&
              valid_digits(digits) &&
              lh_hidden_input("Confirm HomeKit code", repeat, sizeof(repeat)) &&
              memcmp(digits, repeat, sizeof(digits)) == 0 && lh_wifi_ready();
    lh_wipe(repeat, sizeof(repeat));
    if (ok) {
        esp_fill_random(salt, sizeof(salt));
        // The separate, nonsecret setup ID feeds HAP's discovery hash.
        static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
        uint32_t bits;
        esp_fill_random(&bits, sizeof(bits));
        for (int i = 0; i < 4; ++i) id[i] = alphabet[(bits >> (i * 5)) & 31];
        ok = derive(digits, salt, verifier);
    }
    lh_wipe(digits, sizeof(digits));
    if (ok) ok = lh_homekit_store_provision(id, salt, verifier);
    lh_wipe(verifier, sizeof(verifier));
    lh_wipe(salt, sizeof(salt));
    return ok;
}
