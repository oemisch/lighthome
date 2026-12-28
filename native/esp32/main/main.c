#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include "esp_console.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "nvs_flash.h"
#include "zigbee.h"
#include "wifi.h"
#include "matter.h"
#include "config.h"
#include "vault.h"
#include "dcl.h"
#include "mobile_https.h"

#include "rules.h"

// Rust alloc must honor all Layout alignments. Use IDF's heap allocator
// rather than depending on a second embedded allocation runtime.
void *lh_alloc(size_t size, size_t align)
{
    if (align < sizeof(void *)) align = sizeof(void *);
    // Large Rust state/futures have no DMA or ISR requirements. Prefer the
    // board's PSRAM, leaving contiguous internal RAM for radio drivers
    // and the Matter FreeRTOS stack. Retain the checked internal fallback.
    if (size >= 256) {
        void *external=heap_caps_aligned_alloc(align,size,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
        if(external)return external;
    }
    return heap_caps_aligned_alloc(align, size, MALLOC_CAP_8BIT);
}

void lh_free(void *ptr) { heap_caps_free(ptr); }
_Noreturn void lh_abort(void) { abort(); }

static int status(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    printf("internal_free=%zu internal_largest=%zu psram_total=%zu psram_free=%zu internal_min_free=%zu psram_min_free=%zu\n",
           heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           esp_psram_get_size(), heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
           heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT),
           heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
    return 0;
}

static int rules_test(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    uint32_t result = lh_rules_self_test();
    printf("rules_self_test=%lu\n", (unsigned long)result);
    return result != 0;
}

void app_main(void)
{
    // Do not automatically erase persistent storage on initialization error.
    ESP_ERROR_CHECK(nvs_flash_init());
    if (rules_test(0, NULL) != 0) {
        ESP_LOGE("lighthome", "Rust self-test failed; radio remains disabled");
        return;
    }
    status(0, NULL);

    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    config.prompt = "lighthome> ";
    config.max_cmdline_length = 300;
    esp_console_dev_usb_serial_jtag_config_t usb = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_usb_serial_jtag(&usb, &config, &repl));
    ESP_ERROR_CHECK(esp_console_register_help_command());
    const esp_console_cmd_t status_cmd = {.command = "status", .help = "Report heap and PSRAM", .func = status};
    const esp_console_cmd_t test_cmd = {.command = "rules-test", .help = "Run synthetic Rust rules test", .func = rules_test};
    ESP_ERROR_CHECK(esp_console_cmd_register(&status_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&test_cmd));
    lh_zigbee_register_console();
    lh_wifi_register_console();
    lh_matter_register_console();
    lh_config_register_console();
    lh_vault_register_console();
    lh_dcl_register_console();
    lh_mobile_https_register_console();
    lh_vault_autostart();
    ESP_ERROR_CHECK(esp_console_start_repl(repl));
    // An authenticated, revision-matched boot record can start radios; joining stays closed.
    ESP_LOGI("lighthome", "Firmware ready; boot-status and matter-status show recovery state");
}
