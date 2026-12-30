#include "homekit.h"
#include "admin.h"
#include "radio_log.h"
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include "esp_console.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_system.h"
#include "esp_random.h"
static unsigned radio_boot;
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "zigbee.h"
#include "wifi.h"
#include "gateway_dtls.h"
#include "gateway_worker.h"
#include "matter.h"
#include "config.h"
#include "vault.h"
#include "lab_observer.h"
#include "dcl.h"
#include "mobile_https.h"
#ifdef LIGHTHOME_HUB_BOOT_LAB
#include "hub_boot.h"
#endif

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
    printf("radio_boot=%u\n",radio_boot);
    printf("reset_reason=%d uptime_ms=%lld\n",(int)esp_reset_reason(),
           (long long)(esp_timer_get_time()/1000));
    printf("internal_free=%zu internal_largest=%zu psram_total=%zu psram_free=%zu internal_min_free=%zu psram_min_free=%zu\n",
           heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           esp_psram_get_size(), heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
           heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT),
           heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
    return 0;
}

static int radio_sample(int argc, char **argv)
{
    (void)argv;
    if (argc != 1) return 1;
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    int64_t start = esp_timer_get_time();
    uint32_t idle = ulTaskGetIdleRunTimeCounter();
    vTaskDelay(pdMS_TO_TICKS(1500));
    uint32_t idle_us = ulTaskGetIdleRunTimeCounter() - idle;
    int64_t elapsed_us = esp_timer_get_time() - start;
    printf("radio_sample_us=%lld idle_us=%lu\n", (long long)elapsed_us, (unsigned long)idle_us);
#endif
    return status(argc, argv);
}

static int rules_test(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    uint32_t result = lh_rules_self_test();
    printf("rules_self_test=%lu\n", (unsigned long)result);
    return result != 0;
}

static int restart_board(int argc, char **argv)
{
    (void)argv;
    if (argc != 1 || lh_matter_route_busy()) return 1;
    puts("Restarting LightHome.");
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
}

void app_main(void)
{
    printf("boot_reset_reason=%d\n",(int)esp_reset_reason());
    // On the C5 lab board a USB peripheral reset after flashing can leave
    // Wi-Fi unable to see the AP even across driver stop/start. Enter the
    // normal SDK software-reset path once, before any radio or storage work.
    // Power-on, software reset and loss of association never enter this path.
    if (esp_reset_reason()==ESP_RST_USB) {
        esp_restart();
    }
    // Do not automatically erase persistent storage on initialization error.
    ESP_ERROR_CHECK(nvs_flash_init());
    if (rules_test(0, NULL) != 0) {
        ESP_LOGE("lighthome", "Rust self-test failed; radio remains disabled");
        return;
    }
    status(0, NULL);

    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
#ifdef LIGHTHOME_HAP
    config.task_stack_size = 8192;
#endif
    config.prompt = "lighthome> ";
    config.max_cmdline_length = 300;
    esp_console_dev_usb_serial_jtag_config_t usb = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_usb_serial_jtag(&usb, &config, &repl));
    ESP_ERROR_CHECK(esp_console_register_help_command());
    const esp_console_cmd_t status_cmd = {.command = "status", .help = "Report heap and PSRAM", .func = status};
    const esp_console_cmd_t test_cmd = {.command = "rules-test", .help = "Run synthetic Rust rules test", .func = rules_test};
    const esp_console_cmd_t sample_cmd = {.command = "radio-sample", .help = "Sample CPU idle time and heap", .func = radio_sample};
    ESP_ERROR_CHECK(esp_console_cmd_register(&sample_cmd));
    const esp_console_cmd_t restart_cmd = {.command = "restart", .help = "Restart LightHome through the SDK", .func = restart_board};
    ESP_ERROR_CHECK(esp_console_cmd_register(&status_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&test_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&restart_cmd));
    radio_boot=esp_random();
    lh_radio_register();
    lh_zigbee_register_console();
    lh_wifi_register_console();
    lh_gateway_register_console();
    lh_hub_register_console();
    lh_matter_register_console();
    lh_config_register_console();
    lh_vault_register_console();
    lh_dcl_register_console();
    lh_mobile_https_register_console();
    lh_lab_observer_register_console();
    lh_vault_autostart();
#ifdef LIGHTHOME_HUB_BOOT_LAB
    lh_boot_start();
#endif
    lh_lab_observer_autostart();
    lh_admin_start();
#ifdef LIGHTHOME_HAP
    lh_homekit_start();
#endif
    ESP_ERROR_CHECK(esp_console_start_repl(repl));
    // An authenticated, revision-matched boot record can start radios; joining stays closed.
    ESP_LOGI("lighthome", "Firmware ready; boot-status and matter-status show recovery state");
}
