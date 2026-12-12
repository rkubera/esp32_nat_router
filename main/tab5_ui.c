/* M5Stack Tab5 UI: display bring-up and a portrait status splash.
 *
 * The panel is natively 720x1280 (portrait).  We keep it that way and use
 * large Montserrat faces intended for a 5" 720p panel, not the 14 px default.
 *
 * SPDX-License-Identifier: MIT
 */
#include "sdkconfig.h"
#include "tab5_ui.h"

#if CONFIG_IDF_TARGET_ESP32P4

#include "bsp/m5stack_tab5.h"
#include "bsp/display.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"
#include "lvgl.h"

static const char *TAG = "tab5_ui";
static lv_display_t *s_disp;

void tab5_ui_init(void)
{
    esp_err_t err = bsp_i2c_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2C init failed: %s", esp_err_to_name(err));
        return;
    }

    /* Also asserts WLAN_PWR_EN (PI4IOE2 P0), so it must run before
     * ESP-Hosted starts the C6. */
    bsp_io_expander_pi4ioe_init(bsp_i2c_get_handle());
    bsp_set_wifi_power_enable(true);

    /* Touch/panel reset: without this the ST712x touch does not answer on
     * I2C 0x55 and the BSP falls back to the wrong (ILI9881C) panel. */
    bsp_reset_tp();

    s_disp = bsp_display_start();
    if (s_disp == NULL) {
        ESP_LOGE(TAG, "display init failed");
        return;
    }
    bsp_display_backlight_on();
    ESP_LOGI(TAG, "display ready: %dx%d", BSP_LCD_H_RES, BSP_LCD_V_RES);
}

static lv_obj_t *make_label(lv_obj_t *parent, const char *text, const lv_font_t *font,
                            lv_color_t color, lv_align_t align, int x, int y)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(l, align, x, y);
    return l;
}

void tab5_ui_start(void)
{
    if (s_disp == NULL) {
        return;
    }

    bsp_display_lock(0);

    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x0b0f14), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

    /* Big rounded panel in the middle of the portrait screen. */
    lv_obj_t *card = lv_obj_create(scr);
    lv_obj_set_size(card, 640, 620);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, -20);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x16213e), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x00d9ff), 0);
    lv_obj_set_style_border_width(card, 3, 0);
    lv_obj_set_style_radius(card, 40, 0);
    lv_obj_set_style_pad_all(card, 36, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    make_label(card, "ESP32\nNAT Router", &lv_font_montserrat_48,
               lv_color_hex(0x00d9ff), LV_ALIGN_TOP_MID, 0, 24);
    make_label(card, "M5Stack Tab5", &lv_font_montserrat_40,
               lv_color_hex(0xffffff), LV_ALIGN_TOP_MID, 0, 250);
    make_label(card, "ESP32-P4 + ESP32-C6", &lv_font_montserrat_28,
               lv_color_hex(0xb0b0b0), LV_ALIGN_TOP_MID, 0, 320);

    /* Status pill */
    lv_obj_t *pill = lv_obj_create(card);
    lv_obj_set_size(pill, 420, 110);
    lv_obj_align(pill, LV_ALIGN_TOP_MID, 0, 400);
    lv_obj_set_style_bg_color(pill, lv_color_hex(0x0f3460), 0);
    lv_obj_set_style_radius(pill, 55, 0);
    lv_obj_set_style_border_width(pill, 0, 0);
    lv_obj_clear_flag(pill, LV_OBJ_FLAG_SCROLLABLE);
    make_label(pill, "Router ready", &lv_font_montserrat_32,
               lv_color_hex(0x4caf50), LV_ALIGN_CENTER, 0, 0);

    make_label(scr, "720 x 1280  •  portrait", &lv_font_montserrat_24,
               lv_color_hex(0x777777), LV_ALIGN_BOTTOM_MID, 0, -48);

    bsp_display_unlock();
}

#else

void tab5_ui_init(void) {}
void tab5_ui_start(void) {}

#endif
