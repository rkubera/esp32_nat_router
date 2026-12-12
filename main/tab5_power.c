/* M5Stack Tab5 power/IO-expander bring-up.
 *
 * The ESP32-C6 (WiFi co-processor) is powered through the PI4IOE5V6408
 * expander at I2C address 0x44: P0 = WLAN_PWR_EN, P3 = USB5V_EN.
 * The M5Stack BSP asserts these in bsp_io_expander_pi4ioe_init(); without
 * that the C6 is unpowered and ESP-Hosted fails with
 * "sdmmc_init_ocr: send_op_cond returned 0x107".
 *
 * SPDX-License-Identifier: MIT
 */
#include "sdkconfig.h"
#include "tab5_power.h"

#if CONFIG_IDF_TARGET_ESP32P4

#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "tab5_power";

#define TAB5_I2C_PORT       0
#define TAB5_I2C_SDA        31
#define TAB5_I2C_SCL        32
#define TAB5_PI4IOE2_ADDR   0x44
#define TAB5_I2C_TIMEOUT_MS 50

/* PI4IOE5V6408 registers */
#define PI4IO_REG_CHIP_RESET 0x01
#define PI4IO_REG_IO_DIR     0x03
#define PI4IO_REG_OUT_SET    0x05
#define PI4IO_REG_OUT_H_IM   0x07
#define PI4IO_REG_IN_DEF_STA 0x09
#define PI4IO_REG_PULL_SEL   0x0B
#define PI4IO_REG_PULL_EN    0x0D
#define PI4IO_REG_INT_MASK   0x11

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_pi4ioe2;

static esp_err_t pi4io_write(uint8_t reg, uint8_t value)
{
    uint8_t buf[2] = { reg, value };
    return i2c_master_transmit(s_pi4ioe2, buf, sizeof(buf), TAB5_I2C_TIMEOUT_MS);
}

esp_err_t tab5_power_init(void)
{
    if (s_pi4ioe2 != NULL) {
        return ESP_OK;
    }

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = TAB5_I2C_PORT,
        .sda_io_num = TAB5_I2C_SDA,
        .scl_io_num = TAB5_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2c_new_master_bus failed: %s", esp_err_to_name(err));
        return err;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = TAB5_PI4IOE2_ADDR,
        .scl_speed_hz = 400000,
    };
    err = i2c_master_bus_add_device(s_bus, &dev_cfg, &s_pi4ioe2);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "add PI4IOE2 failed: %s", esp_err_to_name(err));
        return err;
    }

    /* Same sequence as the M5Stack Tab5 BSP. */
    pi4io_write(PI4IO_REG_CHIP_RESET, 0xFF);
    pi4io_write(PI4IO_REG_IO_DIR, 0b10111001);
    pi4io_write(PI4IO_REG_OUT_H_IM, 0b00000110);
    pi4io_write(PI4IO_REG_PULL_SEL, 0b10111001);
    pi4io_write(PI4IO_REG_PULL_EN, 0b11111001);
    pi4io_write(PI4IO_REG_IN_DEF_STA, 0b01000000);
    pi4io_write(PI4IO_REG_INT_MASK, 0b10111111);
    /* P0 WLAN_PWR_EN = 1, P3 USB5V_EN = 1, P7 CHG_EN = 0 */
    err = pi4io_write(PI4IO_REG_OUT_SET, 0b00001001);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "WLAN power enable failed: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "C6 (WLAN) power enabled");
    vTaskDelay(pdMS_TO_TICKS(200));
    return ESP_OK;
}

#else

esp_err_t tab5_power_init(void) { return ESP_OK; }

#endif
