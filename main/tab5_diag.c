/* Runtime diagnostics: reset reasons, abnormal boot counter, heap monitor.
 *
 * Panic backtraces are written to the NVS-partition "coredump" area when
 * CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH is set, so a crash that happens while
 * the device is unplugged from USB can be inspected later with
 *   idf.py coredump-info -p <port>
 */
#include "sdkconfig.h"
#include "tab5_diag.h"

#if CONFIG_IDF_TARGET_ESP32P4

#include "esp_log.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "wifi_config.h"

static const char *TAG = "diag";

static const char *rst_name(esp_reset_reason_t r)
{
    switch (r) {
        case ESP_RST_POWERON:   return "power-on";
        case ESP_RST_EXT:       return "external";
        case ESP_RST_SW:        return "software";
        case ESP_RST_PANIC:     return "panic";
        case ESP_RST_INT_WDT:   return "interrupt-wdt";
        case ESP_RST_TASK_WDT:  return "task-wdt";
        case ESP_RST_WDT:       return "other-wdt";
        case ESP_RST_DEEPSLEEP: return "deepsleep";
        case ESP_RST_BROWNOUT:  return "brownout";
        case ESP_RST_SDIO:      return "sdio";
        default:                return "unknown";
    }
}

static bool rst_abnormal(esp_reset_reason_t r)
{
    return r == ESP_RST_PANIC || r == ESP_RST_INT_WDT ||
           r == ESP_RST_TASK_WDT || r == ESP_RST_WDT ||
           r == ESP_RST_BROWNOUT;
}

static void diag_task(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(60000));
        ESP_LOGI(TAG, "heap free=%u min=%u internal_free=%u largest_internal=%u dma_largest=%u psram_free=%u",
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)esp_get_minimum_free_heap_size(),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    }
}

void tab5_diag_init(void)
{
    esp_reset_reason_t r = esp_reset_reason();
    int prev = -1;
    int fails = 0;
    get_config_param_int("last_rst", &prev);
    get_config_param_int("boot_fails", &fails);

    if (rst_abnormal(r)) {
        fails++;
    } else if (r == ESP_RST_POWERON) {
        fails = 0;
    }

    set_config_param_int("last_rst", (int)r);
    set_config_param_int("boot_fails", fails);

    ESP_LOGW(TAG, "reset=%s prev=%s abnormal_boots=%d",
             rst_name(r),
             prev >= 0 ? rst_name((esp_reset_reason_t)prev) : "n/a",
             fails);

    xTaskCreate(diag_task, "diag", 3072, NULL, 1, NULL);
}

#else

void tab5_diag_init(void) {}

#endif
