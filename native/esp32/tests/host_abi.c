// Test the same no_std Rust firmware ABI on the host without an ESP SDK.
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../main/rules.h"
#include "../main/config.h"
#include <assert.h>

void *lh_alloc(size_t size, size_t align)
{
    void *result = NULL;
    if (align < sizeof(void *)) align = sizeof(void *);
    return posix_memalign(&result, align, size) == 0 ? result : NULL;
}
void lh_free(void *ptr) { free(ptr); }
_Noreturn void lh_abort(void) { abort(); }
// The host's prebuilt alloc archive has unwind metadata even though our
// staticlib is panic=abort. The bare-metal target does not need this shim.
_Noreturn void rust_eh_personality(void) { abort(); }

typedef struct { unsigned count; uint8_t slot; lh_command_t command; } capture_t;
static void capture(uint8_t slot, lh_command_t command, void *context)
{
    capture_t *out = context;
    out->count++;
    out->slot = slot;
    out->command = command;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--validate-topology") == 0) {
        uint8_t input[8193], lamps = 0, wheels = 0;
        size_t len = fread(input, 1, sizeof(input), stdin);
        if (ferror(stdin) || !lh_config_summary(input, len, &lamps, &wheels)) return 1;
        printf("Firmware topology parser accepted %u lamps and %u wheels\n", lamps, wheels);
        return 0;
    }
    assert(argc == 1);
    for (unsigned i = 0; i < 100; ++i) {
        uint32_t result = lh_rules_self_test();
        if (result != 0) {
            fprintf(stderr, "Rust firmware self-test failed: %u\n", result);
            return 1;
        }
    }
    lh_engine_t *engine = lh_engine_new(1000);
    assert(engine != NULL);
    assert(lh_engine_lamp(engine, 0, true, false));
    assert(lh_engine_lamp(engine, 1, true, true));
    assert(lh_engine_wheel(engine, 0, 1, 3, 0, 0, 0, 0));
    capture_t out = {0};
    lh_engine_observe_white(engine, 0, false, 99, 333, 220, 490, 0, capture, &out);
    lh_engine_observe_white(engine, 1, false, 0, 0, 0, 0, 0, capture, &out);
    assert(out.count == 0);
    lh_engine_event(engine, 0, 1, 1, 1, 0, 1, capture, &out);
    assert(out.count == 1 && out.slot == 0 && out.command.kind == LH_LEVEL && out.command.value == 13);
    lh_engine_event(engine, 0, 3, 6, 2, 1, 2, capture, &out);
    assert(out.count == 3 && out.slot == 1 && out.command.kind == LH_POWER && out.command.value == 1);
    lh_engine_disconnect(engine, 0);
    lh_engine_event(engine, 0, 1, 1, 3, 0, 3, capture, &out);
    assert(out.count == 3);
    lh_engine_free(engine);
    puts("100 no_std Rust/C ABI self-tests and dispatcher routing passed");
    return 0;
}
