/* M5Stack Tab5 UI: portrait 720x1280 router shell.
 *
 * SPDX-License-Identifier: MIT
 */
#include "sdkconfig.h"
#include "tab5_ui.h"

#if CONFIG_IDF_TARGET_ESP32P4

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "esp_system.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "bsp/m5stack_tab5.h"
#include "bsp/display.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "lwip/lwip_napt.h"
#include "lvgl.h"
#include "router_globals.h"
#include "tab5_qr.h"
#include "tab5_power.h"
#include "accel_gyro_bmi270.h"
#include "tab5_beep.h"

/* Router-only test switch: 1 = no display/UI/IMU/battery, just the router. */
#ifndef TAB5_HEADLESS
#define TAB5_HEADLESS 0
#endif

static const char *TAG = "tab5_ui";
static lv_display_t *s_disp;

typedef enum {
    PAGE_INDEX = 0,
    PAGE_SETUP,
    PAGE_SCAN,
    PAGE_VPN,
    PAGE_VPN_MANUAL,
    PAGE_VPN_QR,
} ui_page_t;

static ui_page_t s_page = PAGE_INDEX;
static lv_obj_t *s_content;
static lv_obj_t *s_title;
static lv_obj_t *s_back;
static lv_obj_t *s_title_row;
static lv_obj_t *s_icon;

/* Live Index values */
static lv_obj_t *v_ap_ssid, *v_ap_ip, *v_web, *v_clients, *v_uplink;
static lv_obj_t *v_sta_ip, *v_vpn, *v_bytes, *v_uptime, *v_battery;
static lv_obj_t *v_vpn_nav;
static lv_obj_t *s_ant_clip, *s_ant_layer, *s_ant_slash;
static int s_ant_h[4];
static lv_obj_t *v_vpn_nav_btn;
static lv_obj_t *s_bat_fill, *s_bat_bolt, *s_bat_pct, *s_bat_body;
static bool s_bat_fill_anim;
static int s_idle_battery_s;   /* seconds on battery with no AP client */
static int s_low_bat_s;       /* seconds with a critical battery */
static uint32_t s_bat_log_ms;  /* last battery telemetry log */
static lv_indev_t *s_indev;
static volatile bool s_screen_off;
static volatile bool s_screen_dim;
static volatile uint32_t s_screen_idle_ms;
static volatile uint32_t s_touch_enable_at;   /* ms; 0 = touch active */
#define SCREEN_DIM_MS  10000
#define SCREEN_OFF_MS  15000

static void config_reboot_cb(lv_event_t *e);
static void config_factory_cb(lv_event_t *e);

static const char *page_title(ui_page_t p)
{
    switch (p) {
    case PAGE_SETUP: return "Setup";
    case PAGE_SCAN: return "WiFi Scan";
    case PAGE_VPN: return "VPN";
    case PAGE_VPN_MANUAL: return "VPN setup";
    case PAGE_VPN_QR: return "Scan QR";
    default: return "ESP32 NAT Router";
    }
}

static lv_obj_t *mk_label(lv_obj_t *parent, const char *text, const lv_font_t *font,
                          lv_color_t color, int x, int y)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_obj_set_pos(l, x, y);
    return l;
}


/* ---------- On-screen keyboard ---------- */
typedef void (*kb_done_cb_t)(const char *text, void *user);

typedef struct {
    lv_obj_t *modal;
    lv_obj_t *ta;
    lv_obj_t *keys;
    kb_done_cb_t cb;
    void *user;
    bool shift;
    bool symbols;
    bool close_ok;
} kb_ctx_t;

static kb_ctx_t *s_kb_ctx;

static void kb_close(kb_ctx_t *ctx, bool ok)
{
    char buf[128];
    buf[0] = '\0';
    if (ok && ctx->ta) {
        strlcpy(buf, lv_textarea_get_text(ctx->ta), sizeof(buf));
    }
    kb_done_cb_t cb = ctx->cb;
    void *user = ctx->user;
    lv_obj_delete(ctx->modal);
    free(ctx);
    if (ok && cb) {
        cb(buf, user);
    }
}

#define KB_KEY_DEL     0x100
#define KB_KEY_SHIFT   0x101
#define KB_KEY_SYMBOLS 0x102
#define KB_KEY_SPACE   0x103
#define KB_KEY_OK      0x104
#define KB_KEY_CANCEL  0x105

static void kb_build(kb_ctx_t *ctx);

static void kb_rebuild_async(void *p)
{
    if (p) {
        kb_build((kb_ctx_t *)p);
    }
}

static void kb_close_async(void *p)
{
    kb_ctx_t *ctx = (kb_ctx_t *)p;
    if (ctx == NULL) {
        return;
    }
    s_kb_ctx = NULL;
    kb_close(ctx, ctx->close_ok);
}

static void kb_backdrop_cb(lv_event_t *e)
{
    kb_ctx_t *ctx = s_kb_ctx;
    if (ctx == NULL || lv_event_get_target(e) != ctx->modal) {
        return;
    }
    ctx->close_ok = false;
    lv_async_call(kb_close_async, ctx);
}

static void key_event_cb(lv_event_t *e)
{
    kb_ctx_t *ctx = s_kb_ctx;
    if (ctx == NULL) {
        return;
    }
    uint32_t code = (uint32_t)(uintptr_t)lv_event_get_user_data(e);

    if (code < 0x100) {
        char c = (char)code;
        if (ctx->shift && c >= 'a' && c <= 'z') {
            c -= 32;
        }
        lv_textarea_add_char(ctx->ta, (uint32_t)c);
        lv_obj_add_state(ctx->ta, LV_STATE_FOCUSED);
        return;
    }

    switch (code) {
    case KB_KEY_DEL:
        lv_textarea_delete_char(ctx->ta);
        lv_obj_add_state(ctx->ta, LV_STATE_FOCUSED);
        break;
    case KB_KEY_SPACE:
        lv_textarea_add_char(ctx->ta, ' ');
        lv_obj_add_state(ctx->ta, LV_STATE_FOCUSED);
        break;
    case KB_KEY_SHIFT:
        ctx->shift = !ctx->shift;
        lv_async_call(kb_rebuild_async, ctx);
        break;
    case KB_KEY_SYMBOLS:
        ctx->symbols = !ctx->symbols;
        lv_async_call(kb_rebuild_async, ctx);
        break;
    case KB_KEY_OK:
        ctx->close_ok = true;
        lv_async_call(kb_close_async, ctx);
        break;
    case KB_KEY_CANCEL:
        ctx->close_ok = false;
        lv_async_call(kb_close_async, ctx);
        break;
    default:
        break;
    }
}

static lv_obj_t *kb_row(kb_ctx_t *ctx)
{
    lv_obj_t *row = lv_obj_create(ctx->keys);
    lv_obj_set_size(row, 656, 100);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_style_pad_column(row, 6, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    return row;
}

static void kb_add_key(kb_ctx_t *ctx, lv_obj_t *row, const char *label, uint32_t code,
                       int grow, uint32_t bg, const lv_font_t *font)
{
    (void)ctx;
    lv_obj_t *btn = lv_button_create(row);
    lv_obj_set_height(btn, 100);
    lv_obj_set_width(btn, 0);
    lv_obj_set_flex_grow(btn, grow);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x2d3f66), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);

    lv_obj_t *l = lv_label_create(btn);
    lv_label_set_text(l, label);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_obj_center(l);

    lv_obj_add_event_cb(btn, key_event_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)code);
}

static void kb_add_char_row(kb_ctx_t *ctx, const char *chars)
{
    lv_obj_t *row = kb_row(ctx);
    for (const char *p = chars; *p; p++) {
        char label[2] = { *p, 0 };
        char code = *p;
        if (ctx->shift && code >= 'a' && code <= 'z') {
            label[0] = code - 32;
        }
        kb_add_key(ctx, row, label, (uint32_t)(unsigned char)code, 1, 0x1f2a44,
                   &lv_font_montserrat_28);
    }
}

static void kb_build(kb_ctx_t *ctx)
{
    if (ctx == NULL || ctx->keys == NULL) {
        return;
    }
    lv_obj_clean(ctx->keys);

    if (!ctx->symbols) {
        kb_add_char_row(ctx, "1234567890");
        kb_add_char_row(ctx, "qwertyuiop");
        kb_add_char_row(ctx, "asdfghjkl;");

        lv_obj_t *r4 = kb_row(ctx);
        kb_add_key(ctx, r4, "SHIFT", KB_KEY_SHIFT, 2, 0x0f3460, &lv_font_montserrat_20);
        for (const char *p = "zxcvbnm"; *p; p++) {
            char label[2] = { *p, 0 };
            if (ctx->shift) label[0] = *p - 32;
            kb_add_key(ctx, r4, label, (uint32_t)(unsigned char)*p, 1, 0x1f2a44,
                       &lv_font_montserrat_28);
        }
        kb_add_key(ctx, r4, "DEL", KB_KEY_DEL, 1, 0x0f3460, &lv_font_montserrat_20);

        lv_obj_t *r5 = kb_row(ctx);
        kb_add_key(ctx, r5, "?123", KB_KEY_SYMBOLS, 2, 0x0f3460, &lv_font_montserrat_20);
        kb_add_key(ctx, r5, "SPACE", KB_KEY_SPACE, 5, 0x1f2a44, &lv_font_montserrat_20);
        kb_add_key(ctx, r5, ".", (uint32_t)'.', 1, 0x1f2a44, &lv_font_montserrat_28);
        kb_add_key(ctx, r5, "OK", KB_KEY_OK, 2, 0x166534, &lv_font_montserrat_24);
    } else {
        kb_add_char_row(ctx, "!@#$%^&*()");
        kb_add_char_row(ctx, "-_=+[]{};:");
        kb_add_char_row(ctx, "'\",./\\|<>?");

        lv_obj_t *r4 = kb_row(ctx);
        const char *extra = "~`|<>?;:[]";
        for (const char *p = extra; *p; p++) {
            char label[2] = { *p, 0 };
            kb_add_key(ctx, r4, label, (uint32_t)(unsigned char)*p, 1, 0x1f2a44,
                       &lv_font_montserrat_28);
        }
        kb_add_key(ctx, r4, "DEL", KB_KEY_DEL, 1, 0x0f3460, &lv_font_montserrat_20);

        lv_obj_t *r5 = kb_row(ctx);
        kb_add_key(ctx, r5, "ABC", KB_KEY_SYMBOLS, 2, 0x0f3460, &lv_font_montserrat_20);
        kb_add_key(ctx, r5, "SPACE", KB_KEY_SPACE, 5, 0x1f2a44, &lv_font_montserrat_20);
        kb_add_key(ctx, r5, ".", (uint32_t)'.', 1, 0x1f2a44, &lv_font_montserrat_28);
        kb_add_key(ctx, r5, "OK", KB_KEY_OK, 2, 0x166534, &lv_font_montserrat_24);
    }
}

static void open_keyboard(const char *title, const char *initial, bool password,
                          kb_done_cb_t cb, void *user)
{
    kb_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (ctx == NULL) {
        return;
    }
    ctx->cb = cb;
    ctx->user = user;

    lv_obj_t *modal = lv_obj_create(lv_layer_top());
    ctx->modal = modal;
    lv_obj_set_size(modal, 720, 1280);
    lv_obj_set_pos(modal, 0, 0);
    lv_obj_set_style_bg_color(modal, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(modal, LV_OPA_60, 0);
    lv_obj_set_style_border_width(modal, 0, 0);
    lv_obj_set_style_pad_all(modal, 0, 0);
    lv_obj_add_flag(modal, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(modal, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(modal, kb_backdrop_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *panel = lv_obj_create(modal);
    lv_obj_set_size(panel, 700, 780);
    lv_obj_align(panel, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x16213e), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(panel, 24, 0);
    lv_obj_set_style_border_width(panel, 2, 0);
    lv_obj_set_style_border_color(panel, lv_color_hex(0x00d9ff), 0);
    lv_obj_set_style_pad_all(panel, 20, 0);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

    mk_label(panel, title, &lv_font_montserrat_32, lv_color_hex(0x00d9ff), 0, 0);

    lv_obj_t *ta = lv_textarea_create(panel);
    ctx->ta = ta;
    lv_obj_set_pos(ta, 0, 48);
    lv_obj_set_size(ta, 656, 72);
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_max_length(ta, 64);
    lv_textarea_set_text(ta, initial ? initial : "");
    if (password) {
        lv_textarea_set_password_mode(ta, true);
    }
    lv_obj_set_style_text_font(ta, &lv_font_montserrat_24, 0);
    lv_obj_set_style_bg_color(ta, lv_color_hex(0x0f172a), 0);
    lv_obj_set_style_text_color(ta, lv_color_white(), 0);
    lv_obj_set_style_border_color(ta, lv_color_hex(0x334155), 0);
    lv_obj_set_style_border_width(ta, 1, 0);
    lv_obj_set_style_radius(ta, 12, 0);

    /* Make the insertion caret visible and keep the textarea focused while
     * the custom keypad sends characters. */
    lv_obj_set_style_bg_color(ta, lv_color_hex(0x00d9ff), LV_PART_CURSOR);
    lv_obj_set_style_bg_opa(ta, LV_OPA_COVER, LV_PART_CURSOR);
    lv_obj_set_style_width(ta, 3, LV_PART_CURSOR);
    lv_obj_set_style_anim_duration(ta, 500, LV_PART_CURSOR);
    lv_obj_add_state(ta, LV_STATE_FOCUSED);
    lv_textarea_set_cursor_pos(ta, LV_TEXTAREA_CURSOR_LAST);
    lv_obj_send_event(ta, LV_EVENT_FOCUSED, NULL);

    lv_obj_t *keys = lv_obj_create(panel);
    ctx->keys = keys;
    lv_obj_set_pos(keys, 0, 136);
    lv_obj_set_size(keys, 656, 580);
    lv_obj_set_style_bg_opa(keys, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(keys, 0, 0);
    lv_obj_set_style_pad_all(keys, 0, 0);
    lv_obj_set_style_pad_row(keys, 8, 0);
    lv_obj_set_flex_flow(keys, LV_FLEX_FLOW_COLUMN);
    lv_obj_clear_flag(keys, LV_OBJ_FLAG_SCROLLABLE);

    s_kb_ctx = ctx;
    kb_build(ctx);
}

static void ta_set_text_cb(const char *text, void *user)
{
    lv_textarea_set_text((lv_obj_t *)user, text);
}

static void ta_click_cb(lv_event_t *e)
{
    lv_obj_t *ta = lv_event_get_target(e);
    bool password = (bool)(uintptr_t)lv_event_get_user_data(e);
    open_keyboard(password ? "Password" : "SSID", lv_textarea_get_text(ta), password,
                  ta_set_text_cb, ta);
}

static lv_obj_t *mk_field(lv_obj_t *parent, const char *label, const char *initial,
                          bool password, int y)
{
    mk_label(parent, label, &lv_font_montserrat_24, lv_color_hex(0x8a93a6), 10, y);

    lv_obj_t *ta = lv_textarea_create(parent);
    lv_obj_set_pos(ta, 10, y + 32);
    lv_obj_set_size(ta, 620, 64);
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_max_length(ta, 64);
    lv_textarea_set_text(ta, initial ? initial : "");
    if (password) {
        lv_textarea_set_password_mode(ta, true);
    }
    lv_obj_set_style_text_font(ta, &lv_font_montserrat_24, 0);
    lv_obj_set_style_bg_color(ta, lv_color_hex(0x0f172a), 0);
    lv_obj_set_style_text_color(ta, lv_color_white(), 0);
    lv_obj_set_style_border_color(ta, lv_color_hex(0x334155), 0);
    lv_obj_set_style_border_width(ta, 1, 0);
    lv_obj_set_style_radius(ta, 12, 0);
    lv_obj_set_style_pad_left(ta, 12, 0);
    lv_obj_add_event_cb(ta, ta_click_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)password);
    return ta;
}

static void antenna_init(lv_obj_t *parent)
{
    lv_obj_t *root = lv_obj_create(parent);
    lv_obj_set_size(root, 70, 70);
    lv_obj_set_pos(root, 0, 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_set_style_pad_all(root, 0, 0);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_CLICKABLE);

    const lv_font_t *font = &lv_font_montserrat_32;

    /* Split the glyph box into dot / three arcs so the blue fill can stop
     * exactly between them.  Uses the real glyph metrics, so the icon keeps
     * the stock symbol unchanged and just gets tinted from the bottom. */
    lv_font_glyph_dsc_t g;
    /* LV_SYMBOL_WIFI is a UTF-8 string; decode its first codepoint. */
    const unsigned char *sym_str = (const unsigned char *)LV_SYMBOL_WIFI;
    uint32_t sym = sym_str[0];
    if ((sym & 0xE0) == 0xC0) {
        sym = ((sym & 0x1F) << 6) | (sym_str[1] & 0x3F);
    } else if ((sym & 0xF0) == 0xE0) {
        sym = ((sym & 0x0F) << 12) | ((sym_str[1] & 0x3F) << 6) | (sym_str[2] & 0x3F);
    } else if ((sym & 0xF8) == 0xF0) {
        sym = ((sym & 0x07) << 18) | ((sym_str[1] & 0x3F) << 12) |
              ((sym_str[2] & 0x3F) << 6) | (sym_str[3] & 0x3F);
    }
    if (lv_font_get_glyph_dsc(font, &g, sym, 0)) {
        int line_h = lv_font_get_line_height(font);
        int top = (70 - line_h) / 2 + (line_h - (int)font->base_line) - g.box_h - g.ofs_y;
        int bottom = top + g.box_h;
        static const float frac[4] = {0.20f, 0.45f, 0.70f, 1.00f};
        for (int i = 0; i < 4; i++) {
            int band_top = bottom - (int)((float)g.box_h * frac[i]);
            if (band_top < 0) band_top = 0;
            s_ant_h[i] = 70 - band_top;
        }
    } else {
        s_ant_h[0] = 18;
        s_ant_h[1] = 30;
        s_ant_h[2] = 42;
        s_ant_h[3] = 70;
    }

    /* White copy of the stock symbol, centered exactly as before. */
    lv_obj_t *white = lv_label_create(root);
    lv_label_set_text(white, LV_SYMBOL_WIFI);
    lv_obj_set_style_text_font(white, font, 0);
    lv_obj_set_style_text_color(white, lv_color_white(), 0);
    lv_obj_center(white);

    /* Bottom-up blue tint: a clipping window over a second, aligned copy. */
    s_ant_clip = lv_obj_create(root);
    lv_obj_set_size(s_ant_clip, 70, s_ant_h[3]);
    lv_obj_set_pos(s_ant_clip, 0, 70 - s_ant_h[3]);
    lv_obj_set_style_bg_opa(s_ant_clip, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_ant_clip, 0, 0);
    lv_obj_set_style_pad_all(s_ant_clip, 0, 0);
    lv_obj_clear_flag(s_ant_clip, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(s_ant_clip, LV_OBJ_FLAG_CLICKABLE);

    s_ant_layer = lv_obj_create(s_ant_clip);
    lv_obj_set_size(s_ant_layer, 70, 70);
    lv_obj_set_pos(s_ant_layer, 0, -(70 - s_ant_h[3]));
    lv_obj_set_style_bg_opa(s_ant_layer, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_ant_layer, 0, 0);
    lv_obj_set_style_pad_all(s_ant_layer, 0, 0);
    lv_obj_clear_flag(s_ant_layer, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(s_ant_layer, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *blue = lv_label_create(s_ant_layer);
    lv_label_set_text(blue, LV_SYMBOL_WIFI);
    lv_obj_set_style_text_font(blue, font, 0);
    lv_obj_set_style_text_color(blue, lv_color_hex(0x00d9ff), 0);
    lv_obj_center(blue);

    static lv_point_precise_t slash_pts[2] = {{20, 22}, {48, 44}};
    s_ant_slash = lv_line_create(root);
    lv_line_set_points(s_ant_slash, slash_pts, 2);
    lv_obj_set_style_line_width(s_ant_slash, 5, 0);
    lv_obj_set_style_line_color(s_ant_slash, lv_color_white(), 0);
    lv_obj_set_style_line_rounded(s_ant_slash, true, 0);
    lv_obj_add_flag(s_ant_slash, LV_OBJ_FLAG_HIDDEN);
}

/* level: -2 = no STA uplink (crossed), -1 = connected but no usable signal,
 * 0 = dot only, 1..3 = dot plus that many arcs. */
static void antenna_update(int level)
{
    if (s_ant_clip == NULL) {
        return;
    }
    if (level < 0) {
        lv_obj_add_flag(s_ant_clip, LV_OBJ_FLAG_HIDDEN);
    } else {
        if (level > 3) level = 3;
        int h = s_ant_h[level];
        lv_obj_clear_flag(s_ant_clip, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(s_ant_clip, 70, h);
        lv_obj_set_pos(s_ant_clip, 0, 70 - h);
        lv_obj_set_pos(s_ant_layer, 0, -(70 - h));
    }

    if (level == -2) {
        lv_obj_clear_flag(s_ant_slash, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_ant_slash, LV_OBJ_FLAG_HIDDEN);
    }
}

/* Repeating "filling up" animation shown while the pack charges. */
static void battery_fill_anim_start(void)
{
    lv_anim_delete(s_bat_fill, (lv_anim_exec_xcb_t)lv_obj_set_width);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_bat_fill);
    lv_anim_set_values(&a, 4, 42);
    lv_anim_set_time(&a, 1500);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_exec_cb(&a, (lv_anim_exec_xcb_t)lv_obj_set_width);
    lv_anim_start(&a);
}

static void screen_touch_enable(bool en)
{
    /* lv_indev_enable() touches LVGL state; the port mutex is recursive, so
     * this is safe from the LVGL task as well. */
    bsp_display_lock(0);
    if (s_indev != NULL) {
        lv_indev_enable(s_indev, en);
    }
    bsp_display_unlock();
}

static void screen_off(void)
{
    if (s_screen_off) {
        return;
    }
    s_screen_off = true;
    s_screen_dim = false;
    s_screen_idle_ms = 0;
    s_touch_enable_at = 0;
    bsp_display_backlight_off();
    /* The panel is disabled while asleep so it cannot draw power; only a
     * knock (detected on the IMU) wakes the screen, and the timer below
     * re-enables touch after that. */
    screen_touch_enable(false);
    ESP_LOGI(TAG, "screen off (idle)");
}

static void screen_on(const char *why)
{
    s_screen_off = false;
    s_screen_dim = false;
    s_screen_idle_ms = 0;
    bsp_display_backlight_on();
    /* Swallow the gesture that woke the screen: keep the panel disabled for
     * a moment and drop any press still held when it is re-enabled. */
    screen_touch_enable(false);
    s_touch_enable_at = xTaskGetTickCount() * portTICK_PERIOD_MS + 400;
    ESP_LOGI(TAG, "screen on (%s)", why);
}

static void screen_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (s_touch_enable_at != 0) {
        uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
        if ((int32_t)(now - s_touch_enable_at) >= 0) {
            s_touch_enable_at = 0;
            bsp_display_lock(0);
            if (s_indev != NULL) {
                lv_indev_enable(s_indev, true);
                lv_indev_wait_release(s_indev);
            }
            bsp_display_unlock();
        }
    }
    if (s_screen_off) {
        return;   /* wake-up is handled by the IMU task */
    }
    s_screen_idle_ms += 100;
    if (!s_screen_dim && s_screen_idle_ms >= SCREEN_DIM_MS) {
        s_screen_dim = true;
        bsp_display_brightness_set(20);
        ESP_LOGI(TAG, "screen dim");
    }
    if (s_screen_idle_ms >= SCREEN_OFF_MS) {
        screen_off();
    }
}

static void screen_activity_cb(lv_event_t *e)
{
    (void)e;
    s_screen_idle_ms = 0;
    if (s_screen_dim) {
        s_screen_dim = false;
        bsp_display_brightness_set(100);
    }
}

/* Accelerometer polling lives in its own task: the BMI270 config calls use a
 * fair amount of stack and must not run on the LVGL task.
 *
 * Wake on a knock, not on motion: a deliberate tap produces a large change
 * in the acceleration magnitude within one 10 ms sample, while carrying the
 * device produces sustained rotation/acceleration. The impulse only counts
 * if the device has been resting (low gyro, low jerk) for half a second
 * beforehand, so picking it up or walking with it cannot wake the screen. */
#define IMU_ACC_LSB_PER_G   8192.0f      /* +/-4 g range, 16-bit */
#define IMU_GYR_LSB_PER_DPS 32.768f      /* +/-1000 dps range, 16-bit */
#define WAKE_JERK_RAW       (0.60f * IMU_ACC_LSB_PER_G)
#define WAKE_STILL_GYR_RAW  (15.0f * IMU_GYR_LSB_PER_DPS)
#define WAKE_STILL_JERK_RAW (0.05f * IMU_ACC_LSB_PER_G)
#define WAKE_STILL_SAMPLES  50           /* 50 * 10 ms = 500 ms */

static void imu_wake_task(void *arg)
{
    (void)arg;
    bool have_prev = false;
    float prev_mag = 0.0f;
    int still = 0;

    for (;;) {
        if (!s_screen_off) {
            have_prev = false;
            still = 0;
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(10));

        struct bmi2_sens_data d = {0};
        accel_gyro_bmi270_get_data(&d);
        float ax = d.acc.x, ay = d.acc.y, az = d.acc.z;
        float gx = d.gyr.x, gy = d.gyr.y, gz = d.gyr.z;
        float mag = sqrtf(ax * ax + ay * ay + az * az);
        if (mag <= 0.0f) {
            continue;
        }
        if (!have_prev) {
            prev_mag = mag;
            have_prev = true;
            still = 0;
            continue;
        }
        float jerk = fabsf(mag - prev_mag);
        prev_mag = mag;
        float gmag = sqrtf(gx * gx + gy * gy + gz * gz);

        if (still >= WAKE_STILL_SAMPLES && jerk > WAKE_JERK_RAW) {
            ESP_LOGI(TAG, "knock wake: jerk %.0f", jerk);
            have_prev = false;
            still = 0;
            screen_on("knock");
            continue;
        }

        if (gmag < WAKE_STILL_GYR_RAW && jerk < WAKE_STILL_JERK_RAW) {
            if (still < WAKE_STILL_SAMPLES) {
                still++;
            }
        } else {
            still = 0;
        }
    }
}

static void low_bat_beep_task(void *arg)
{
    (void)arg;
    tab5_beep(150, 1800);
    vTaskDelay(pdMS_TO_TICKS(180));
    tab5_beep(150, 1800);
    vTaskDelete(NULL);
}

static void battery_refresh_cb(lv_timer_t *t)
{
    (void)t;
    tab5_power_state_t st;
    tab5_power_read(&st);
    if (!st.valid || s_bat_fill == NULL) {
        return;
    }

    /* On USB the router never sleeps. On battery, power the board off
     * completely after 10 minutes without a single AP client. */
    /* Critical battery warning: double beep every 3 minutes on battery. */
    if (!st.usb && st.percent <= 10) {
        s_low_bat_s += 2;   /* timer period is 2 s */
        if (s_low_bat_s >= 180) {
            s_low_bat_s = 0;
            xTaskCreate(low_bat_beep_task, "bat_beep", 4096, NULL, 4, NULL);
        }
    } else {
        s_low_bat_s = 0;
    }

    if (st.usb) {
        s_idle_battery_s = 0;
    } else {
        resync_connect_count();
        if (connect_count == 0) {
            s_idle_battery_s += 2;   /* timer period is 2 s */
            if (s_idle_battery_s >= 600) {
                ESP_LOGW(TAG, "no client for 10 min on battery, powering off");
                bsp_generate_poweroff_signal();
                while (1) {
                    vTaskDelay(pdMS_TO_TICKS(1000));
                }
            }
        } else {
            s_idle_battery_s = 0;
        }
    }

    if (st.usb) {
        /* USB present (charging or charge complete): never show the
         * percentage. The charge current can drop to ~0 during top-off,
         * which used to make the number flash; hide it for the whole USB
         * session and only show the bolt. */
        lv_obj_add_flag(s_bat_pct, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(s_bat_bolt, LV_OBJ_FLAG_HIDDEN);

        if (st.charging) {
            lv_obj_set_style_bg_color(s_bat_fill, lv_color_hex(0x00d9ff), 0);
            if (!s_bat_fill_anim) {
                s_bat_fill_anim = true;
                battery_fill_anim_start();
            }
        } else {
            if (s_bat_fill_anim) {
                s_bat_fill_anim = false;
                lv_anim_delete(s_bat_fill, (lv_anim_exec_xcb_t)lv_obj_set_width);
            }
            int w = (42 * st.percent) / 100;
            if (w < 3 && st.percent > 0) {
                w = 3;
            }
            lv_obj_set_width(s_bat_fill, w);
            lv_obj_set_style_bg_color(s_bat_fill, lv_color_hex(0x00d9ff), 0);
        }
    } else {
        if (s_bat_fill_anim) {
            s_bat_fill_anim = false;
            lv_anim_delete(s_bat_fill, (lv_anim_exec_xcb_t)lv_obj_set_width);
        }
        lv_obj_clear_flag(s_bat_pct, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_bat_bolt, LV_OBJ_FLAG_HIDDEN);

        int w = (42 * st.percent) / 100;
        if (w < 3 && st.percent > 0) {
            w = 3;
        }
        lv_obj_set_width(s_bat_fill, w);
        lv_color_t c = st.percent > 30 ? lv_color_hex(0x00d9ff)
                     : st.percent > 10 ? lv_color_hex(0xffb300)
                                       : lv_color_hex(0xff5252);
        lv_obj_set_style_bg_color(s_bat_fill, c, 0);

        char buf[8];
        snprintf(buf, sizeof(buf), "%d%%", st.percent);
        lv_label_set_text(s_bat_pct, buf);
    }

    uint32_t now_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
    if (s_bat_log_ms == 0 || now_ms - s_bat_log_ms >= 60000) {
        s_bat_log_ms = now_ms;
        ESP_LOGI(TAG, "battery %.2f V %.0f mA usb=%d %d%%",
                 st.voltage, st.current * 1000.0f, (int)st.usb, st.percent);
    }
}

static void battery_init(lv_obj_t *bar)
{
    s_bat_body = lv_obj_create(bar);
    lv_obj_set_size(s_bat_body, 46, 24);
    lv_obj_set_pos(s_bat_body, 634, 43);
    lv_obj_set_style_bg_color(s_bat_body, lv_color_hex(0x111827), 0);
    lv_obj_set_style_bg_opa(s_bat_body, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_bat_body, 2, 0);
    lv_obj_set_style_border_color(s_bat_body, lv_color_white(), 0);
    lv_obj_set_style_radius(s_bat_body, 5, 0);
    lv_obj_set_style_pad_all(s_bat_body, 0, 0);
    lv_obj_clear_flag(s_bat_body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(s_bat_body, LV_OBJ_FLAG_CLICKABLE);

    s_bat_fill = lv_obj_create(s_bat_body);
    lv_obj_set_pos(s_bat_fill, 0, 0);
    lv_obj_set_size(s_bat_fill, 21, 20);
    lv_obj_set_style_border_width(s_bat_fill, 0, 0);
    lv_obj_set_style_radius(s_bat_fill, 2, 0);
    lv_obj_set_style_bg_color(s_bat_fill, lv_color_hex(0x00d9ff), 0);
    lv_obj_clear_flag(s_bat_fill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(s_bat_fill, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *nub = lv_obj_create(bar);
    lv_obj_set_size(nub, 4, 12);
    lv_obj_set_pos(nub, 680, 49);
    lv_obj_set_style_bg_color(nub, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(nub, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(nub, 0, 0);
    lv_obj_set_style_radius(nub, 1, 0);
    lv_obj_clear_flag(nub, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(nub, LV_OBJ_FLAG_CLICKABLE);

    s_bat_pct = mk_label(bar, "--%", &lv_font_montserrat_20, lv_color_white(), 540, 44);
    lv_obj_set_width(s_bat_pct, 84);
    lv_obj_set_style_text_align(s_bat_pct, LV_TEXT_ALIGN_RIGHT, 0);

    /* Lightning overlay while charging / on USB. */
    s_bat_bolt = mk_label(s_bat_body, LV_SYMBOL_CHARGE, &lv_font_montserrat_20,
                          lv_color_white(), 0, 0);
    lv_obj_center(s_bat_bolt);
    lv_obj_add_flag(s_bat_bolt, LV_OBJ_FLAG_HIDDEN);
}

static lv_obj_t *mk_card(lv_obj_t *parent, int y, int h)
{
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_set_size(c, 680, h);
    lv_obj_set_pos(c, 0, y);
    lv_obj_set_style_bg_color(c, lv_color_hex(0x16213e), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(c, 30, 0);
    lv_obj_set_style_border_width(c, 2, 0);
    lv_obj_set_style_border_color(c, lv_color_hex(0x263859), 0);
    lv_obj_set_style_pad_all(c, 20, 0);
    lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(c, LV_OBJ_FLAG_CLICKABLE);
    return c;
}

/* ---------- Setup ---------- */
static lv_obj_t *s_ap_ssid_ta, *s_ap_pw_ta, *s_setup_err;
static lv_obj_t *s_ap_open_sw, *s_ap_pw_box, *s_ap_show_cb;

static void add_switch_row(lv_obj_t *card, const char *text, bool on, lv_obj_t **out, int y)
{
    mk_label(card, text, &lv_font_montserrat_24, lv_color_hex(0xffffff), 10, y + 8);
    lv_obj_t *sw = lv_switch_create(card);
    lv_obj_set_size(sw, 100, 50);
    lv_obj_set_pos(sw, 540, y);
    if (on) {
        lv_obj_add_state(sw, LV_STATE_CHECKED);
    }
    *out = sw;
}

static void ap_open_changed_cb(lv_event_t *e)
{
    (void)e;
    if (s_ap_open_sw == NULL || s_ap_pw_box == NULL) {
        return;
    }
    if (lv_obj_has_state(s_ap_open_sw, LV_STATE_CHECKED)) {
        lv_obj_add_flag(s_ap_pw_box, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_clear_flag(s_ap_pw_box, LV_OBJ_FLAG_HIDDEN);
    }
}

static void show_pw_cb(lv_event_t *e)
{
    bool show = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    if (s_ap_pw_ta != NULL) {
        lv_textarea_set_password_mode(s_ap_pw_ta, !show);
    }
}

static void setup_save_cb(lv_event_t *e)
{
    (void)e;
    const char *ap_ssid_txt = lv_textarea_get_text(s_ap_ssid_ta);
    bool open = lv_obj_has_state(s_ap_open_sw, LV_STATE_CHECKED);
    const char *ap_pw = open ? "" : lv_textarea_get_text(s_ap_pw_ta);

    if (!open && strlen(ap_pw) == 0) {
        if (s_setup_err) {
            lv_label_set_text(s_setup_err,
                              "Password is required unless Open network is on");
        }
        return;
    }
    if (!open && strlen(ap_pw) < 8) {
        if (s_setup_err) {
            lv_label_set_text(s_setup_err, "Password must be at least 8 characters");
        }
        return;
    }

    set_config_param_str("ap_ssid", ap_ssid_txt);
    set_config_param_str("ap_passwd", ap_pw);
    esp_restart();
}

static void page_refresh(ui_page_t page);

static void goto_scan_cb(lv_event_t *e)
{
    (void)e;
    page_refresh(PAGE_SCAN);
}

static void build_setup(void)
{
    s_setup_err = NULL;
    s_ap_open_sw = NULL;
    s_ap_pw_box = NULL;
    s_ap_show_cb = NULL;

    lv_obj_t *c1 = mk_card(s_content, 0, 480);
    mk_label(c1, "Access Point", &lv_font_montserrat_32, lv_color_hex(0x00d9ff), 10, 8);
    s_ap_ssid_ta = mk_field(c1, "SSID", ap_ssid, false, 58);

    add_switch_row(c1, "Open network (no password)",
                   ap_passwd == NULL || ap_passwd[0] == '\0', &s_ap_open_sw, 160);
    lv_obj_add_event_cb(s_ap_open_sw, ap_open_changed_cb, LV_EVENT_VALUE_CHANGED, NULL);

    s_ap_pw_box = lv_obj_create(c1);
    lv_obj_set_pos(s_ap_pw_box, 0, 230);
    lv_obj_set_size(s_ap_pw_box, 660, 190);
    lv_obj_set_style_bg_opa(s_ap_pw_box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_ap_pw_box, 0, 0);
    lv_obj_set_style_pad_all(s_ap_pw_box, 0, 0);
    lv_obj_clear_flag(s_ap_pw_box, LV_OBJ_FLAG_SCROLLABLE);

    s_ap_pw_ta = mk_field(s_ap_pw_box, "Password", ap_passwd, true, 0);

    s_ap_show_cb = lv_checkbox_create(s_ap_pw_box);
    lv_checkbox_set_text(s_ap_show_cb, "Show password");
    lv_obj_set_style_text_font(s_ap_show_cb, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_ap_show_cb, lv_color_hex(0x8a93a6), 0);
    lv_obj_set_pos(s_ap_show_cb, 10, 112);
    lv_obj_add_event_cb(s_ap_show_cb, show_pw_cb, LV_EVENT_VALUE_CHANGED, NULL);

    /* Initial visibility matches the stored password. */
    ap_open_changed_cb(NULL);

    lv_obj_t *save_btn = lv_button_create(s_content);
    lv_obj_set_size(save_btn, 680, 90);
    lv_obj_set_pos(save_btn, 0, 500);
    lv_obj_set_style_bg_color(save_btn, lv_color_hex(0x166534), 0);
    lv_obj_set_style_radius(save_btn, 20, 0);
    lv_obj_add_event_cb(save_btn, setup_save_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *sv = lv_label_create(save_btn);
    lv_label_set_text(sv, "Save & Reboot");
    lv_obj_set_style_text_font(sv, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(sv, lv_color_white(), 0);
    lv_obj_center(sv);

    s_setup_err = mk_label(s_content, "", &lv_font_montserrat_20, lv_color_hex(0xff5252), 0, 610);
    lv_obj_set_width(s_setup_err, 680);
    lv_obj_set_style_text_align(s_setup_err, LV_TEXT_ALIGN_CENTER, 0);

    lv_obj_t *cdev = mk_card(s_content, 670, 300);
    mk_label(cdev, "Device", &lv_font_montserrat_32, lv_color_hex(0x00d9ff), 10, 8);
    lv_obj_t *rb = lv_button_create(cdev);
    lv_obj_set_size(rb, 300, 80);
    lv_obj_set_pos(rb, 10, 70);
    lv_obj_set_style_bg_color(rb, lv_color_hex(0x7f1d1d), 0);
    lv_obj_set_style_radius(rb, 16, 0);
    lv_obj_add_event_cb(rb, config_reboot_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *rbl = lv_label_create(rb);
    lv_label_set_text(rbl, "Reboot");
    lv_obj_set_style_text_font(rbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(rbl, lv_color_white(), 0);
    lv_obj_center(rbl);

    lv_obj_t *fbtn = lv_button_create(cdev);
    lv_obj_set_size(fbtn, 300, 80);
    lv_obj_set_pos(fbtn, 330, 70);
    lv_obj_set_style_bg_color(fbtn, lv_color_hex(0x4b1d1d), 0);
    lv_obj_set_style_radius(fbtn, 16, 0);
    lv_obj_add_event_cb(fbtn, config_factory_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *flbl = lv_label_create(fbtn);
    lv_label_set_text(flbl, "Factory defaults");
    lv_obj_set_style_text_font(flbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(flbl, lv_color_hex(0xff8a80), 0);
    lv_obj_center(flbl);

    lv_obj_t *fw = mk_label(cdev, "Factory defaults erase WiFi, VPN, mappings and all settings.",
                            &lv_font_montserrat_20, lv_color_hex(0x8a93a6), 10, 170);
    lv_obj_set_width(fw, 660);
}


/* ---------- reusable confirmation modal ---------- */
static lv_obj_t *s_modal;
static void (*s_modal_ok_cb)(void *);
static void *s_modal_ok_arg;

static void modal_close(void)
{
    if (s_modal != NULL) {
        lv_obj_delete(s_modal);
        s_modal = NULL;
    }
}

static void modal_cancel_cb(lv_event_t *e)
{
    (void)e;
    modal_close();
}

static void modal_card_cb(lv_event_t *e)
{
    /* Keep clicks on the dialog from reaching the backdrop. */
    lv_event_stop_bubbling(e);
}

static void modal_ok_cb(lv_event_t *e)
{
    void (*cb)(void *) = s_modal_ok_cb;
    void *arg = s_modal_ok_arg;
    modal_close();
    if (cb != NULL) {
        cb(arg);
    }
}

static void modal_confirm(const char *title, const char *text, const char *ok_text,
                          void (*cb)(void *), void *arg)
{
    modal_close();
    s_modal_ok_cb = cb;
    s_modal_ok_arg = arg;

    s_modal = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_modal, 720, 1280);
    lv_obj_set_pos(s_modal, 0, 0);
    lv_obj_set_style_bg_color(s_modal, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_modal, LV_OPA_60, 0);
    lv_obj_set_style_border_width(s_modal, 0, 0);
    lv_obj_set_style_radius(s_modal, 0, 0);
    lv_obj_set_style_pad_all(s_modal, 0, 0);
    lv_obj_clear_flag(s_modal, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_modal, modal_cancel_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *card = lv_obj_create(s_modal);
    lv_obj_set_size(card, 620, 400);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x1f2a44), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 20, 0);
    lv_obj_set_style_border_width(card, 2, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x00d9ff), 0);
    lv_obj_set_style_pad_all(card, 0, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(card, modal_card_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *t = lv_label_create(card);
    lv_label_set_text(t, title);
    lv_obj_set_style_text_font(t, &lv_font_montserrat_32, 0);
    lv_obj_set_style_text_color(t, lv_color_hex(0x00d9ff), 0);
    lv_obj_set_pos(t, 20, 16);

    lv_obj_t *m = lv_label_create(card);
    lv_label_set_text(m, text);
    lv_obj_set_width(m, 580);
    lv_obj_set_pos(m, 20, 76);
    lv_obj_set_style_text_font(m, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(m, lv_color_white(), 0);
    lv_label_set_long_mode(m, LV_LABEL_LONG_WRAP);

    lv_obj_t *cancel = lv_button_create(card);
    lv_obj_set_size(cancel, 280, 86);
    lv_obj_set_pos(cancel, 20, 290);
    lv_obj_set_style_bg_color(cancel, lv_color_hex(0x374151), 0);
    lv_obj_set_style_radius(cancel, 16, 0);
    lv_obj_add_event_cb(cancel, modal_cancel_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(cancel);
    lv_label_set_text(cl, "Cancel");
    lv_obj_set_style_text_font(cl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(cl, lv_color_white(), 0);
    lv_obj_center(cl);

    lv_obj_t *ok = lv_button_create(card);
    lv_obj_set_size(ok, 280, 86);
    lv_obj_set_pos(ok, 320, 290);
    lv_obj_set_style_bg_color(ok, lv_color_hex(0x991b1b), 0);
    lv_obj_set_style_radius(ok, 16, 0);
    lv_obj_add_event_cb(ok, modal_ok_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ol = lv_label_create(ok);
    lv_label_set_text(ol, ok_text);
    lv_obj_set_style_text_font(ol, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(ol, lv_color_white(), 0);
    lv_obj_center(ol);
}

static void page_refresh(ui_page_t page);

static lv_obj_t *s_upl_ssid_ta, *s_upl_pw_ta, *s_upl_err;

static void uplink_save_cb(lv_event_t *e)
{
    (void)e;
    const char *ssid_txt = lv_textarea_get_text(s_upl_ssid_ta);
    const char *pw = lv_textarea_get_text(s_upl_pw_ta);

    if (ssid_txt[0] == '\0') {
        lv_label_set_text(s_upl_err, "SSID is required");
        return;
    }
    if (pw[0] != '\0' && strlen(pw) < 8) {
        lv_label_set_text(s_upl_err, "Password must be empty or at least 8 characters");
        return;
    }
    set_config_param_str("ssid", ssid_txt);
    set_config_param_str("passwd", pw);
    esp_restart();
}

/* Small dialog with just the uplink credentials, opened from the scan list. */
static void uplink_modal_open(const char *ssid)
{
    modal_close();
    s_upl_ssid_ta = NULL;
    s_upl_pw_ta = NULL;
    s_upl_err = NULL;

    s_modal = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_modal, 720, 1280);
    lv_obj_set_pos(s_modal, 0, 0);
    lv_obj_set_style_bg_color(s_modal, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_modal, LV_OPA_60, 0);
    lv_obj_set_style_border_width(s_modal, 0, 0);
    lv_obj_set_style_radius(s_modal, 0, 0);
    lv_obj_set_style_pad_all(s_modal, 0, 0);
    lv_obj_clear_flag(s_modal, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_modal, modal_cancel_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *card = lv_obj_create(s_modal);
    lv_obj_set_size(card, 660, 520);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x1f2a44), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 20, 0);
    lv_obj_set_style_border_width(card, 2, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x00d9ff), 0);
    lv_obj_set_style_pad_all(card, 0, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(card, modal_card_cb, LV_EVENT_CLICKED, NULL);

    mk_label(card, "Uplink", &lv_font_montserrat_32, lv_color_hex(0x00d9ff), 10, 8);
    s_upl_ssid_ta = mk_field(card, "SSID", ssid, false, 60);
    s_upl_pw_ta = mk_field(card, "Password", passwd, true, 160);

    s_upl_err = mk_label(card, "", &lv_font_montserrat_20, lv_color_hex(0xff5252), 10, 272);
    lv_obj_set_width(s_upl_err, 620);

    lv_obj_t *cancel = lv_button_create(card);
    lv_obj_set_size(cancel, 300, 84);
    lv_obj_set_pos(cancel, 10, 330);
    lv_obj_set_style_bg_color(cancel, lv_color_hex(0x374151), 0);
    lv_obj_set_style_radius(cancel, 16, 0);
    lv_obj_add_event_cb(cancel, modal_cancel_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(cancel);
    lv_label_set_text(cl, "Cancel");
    lv_obj_set_style_text_font(cl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(cl, lv_color_white(), 0);
    lv_obj_center(cl);

    lv_obj_t *save = lv_button_create(card);
    lv_obj_set_size(save, 300, 84);
    lv_obj_set_pos(save, 330, 330);
    lv_obj_set_style_bg_color(save, lv_color_hex(0x166534), 0);
    lv_obj_set_style_radius(save, 16, 0);
    lv_obj_add_event_cb(save, uplink_save_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *sl = lv_label_create(save);
    lv_label_set_text(sl, "Save & Reboot");
    lv_obj_set_style_text_font(sl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(sl, lv_color_white(), 0);
    lv_obj_center(sl);
}

static void nav_cb(lv_event_t *e)
{
    ui_page_t p = (ui_page_t)(uintptr_t)lv_event_get_user_data(e);
    page_refresh(p);
}

static lv_obj_t *mk_nav_button(lv_obj_t *parent, const char *text, ui_page_t page,
                               lv_color_t color, int x, int y)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, 206, 120);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_style_bg_color(btn, color, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 24, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, nav_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)page);

    lv_obj_t *l = lv_label_create(btn);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_obj_center(l);
    return btn;
}

static void clear_index_ptrs(void)
{
    v_ap_ssid = v_ap_ip = v_web = v_clients = v_uplink = NULL;
    v_battery = NULL;
    v_vpn_nav = NULL;
    v_vpn_nav_btn = NULL;
    v_sta_ip = v_vpn = v_bytes = v_uptime = NULL;
}

static volatile int s_rssi_cache;
static volatile bool s_rssi_cache_ok;
static volatile bool s_rssi_cache_ap;
static char s_rssi_ssid[33];          /* SSID of the AP the uplink uses */
static portMUX_TYPE s_rssi_mux = portMUX_INITIALIZER_UNLOCKED;

/* Keep the uplink RSSI query off the LVGL task: esp_wifi_sta_get_ap_info()
 * is a blocking RPC and can take seconds when the C6 is busy. */
static void wifi_rssi_task(void *arg)
{
    (void)arg;
    for (;;) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            s_rssi_cache = ap.rssi;
            s_rssi_cache_ok = true;
            s_rssi_cache_ap = true;
            char ssid[33];
            memcpy(ssid, ap.ssid, 32);
            ssid[32] = '\0';
            taskENTER_CRITICAL(&s_rssi_mux);
            memcpy(s_rssi_ssid, ssid, sizeof(s_rssi_ssid));
            taskEXIT_CRITICAL(&s_rssi_mux);
        } else {
            s_rssi_cache_ok = false;
        }
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

static void index_refresh_cb(lv_timer_t *t)
{
    (void)t;
    if (s_page != PAGE_INDEX || v_ap_ssid == NULL) {
        return;
    }

    char buf[96];

    lv_label_set_text(v_ap_ssid, (ap_ssid && ap_ssid[0]) ? ap_ssid : "-");

    esp_ip4_addr_t a;
    a.addr = my_ap_ip;
    snprintf(buf, sizeof(buf), IPSTR, IP2STR(&a));
    lv_label_set_text(v_ap_ip, buf);
    snprintf(buf, sizeof(buf), "http://" IPSTR, IP2STR(&a));
    lv_label_set_text(v_web, buf);

    resync_connect_count();
    snprintf(buf, sizeof(buf), "%u", (unsigned)connect_count);
    lv_label_set_text(v_clients, buf);

    int ant_level = -2;
    int rssi = 0;
    bool rssi_ok = false;
    if (ap_connect) {
        char uplink_ssid[sizeof(s_rssi_ssid)] = "";
        taskENTER_CRITICAL(&s_rssi_mux);
        memcpy(uplink_ssid, s_rssi_ssid, sizeof(uplink_ssid));
        taskEXIT_CRITICAL(&s_rssi_mux);
        if (s_rssi_cache_ok) {
            rssi = s_rssi_cache;
            rssi_ok = true;
            if (uplink_ssid[0]) {
                snprintf(buf, sizeof(buf), "%.24s  %d dBm", uplink_ssid, rssi);
            } else {
                snprintf(buf, sizeof(buf), "Connected  %d dBm", rssi);
            }
        } else if (uplink_ssid[0]) {
            snprintf(buf, sizeof(buf), "%.28s", uplink_ssid);
        } else {
            snprintf(buf, sizeof(buf), "Connected");
        }
    } else {
        snprintf(buf, sizeof(buf), "Disconnected");
    }
    lv_label_set_text(v_uplink, buf);

    if (ap_connect) {
        if (!rssi_ok || rssi < -85) {
            ant_level = -1;
        } else if (rssi < -72) {
            ant_level = 0;
        } else if (rssi < -60) {
            ant_level = 1;
        } else if (rssi < -48) {
            ant_level = 2;
        } else {
            ant_level = 3;
        }
    }
    antenna_update(ant_level);

    a.addr = my_ip;
    if (my_ip) {
        snprintf(buf, sizeof(buf), IPSTR, IP2STR(&a));
    } else {
        snprintf(buf, sizeof(buf), "N/A");
    }
    lv_label_set_text(v_sta_ip, buf);

    if (!vpn_enabled) {
        snprintf(buf, sizeof(buf), "Off");
    } else if (vpn_is_connected()) {
        snprintf(buf, sizeof(buf), "Connected");
    } else if (vpn_connected) {
        snprintf(buf, sizeof(buf), "Handshake...");
    } else {
        snprintf(buf, sizeof(buf), "Disconnected");
    }
    lv_label_set_text(v_vpn, buf);

    /* Green "On" only when the tunnel is actually up. While the VPN is
     * enabled but still handshaking, show a neutral pending state. */
    bool vpn_up = vpn_enabled && vpn_is_connected();
    if (v_vpn_nav != NULL) {
        if (vpn_up) {
            lv_label_set_text(v_vpn_nav, "VPN (On)");
        } else if (vpn_enabled) {
            lv_label_set_text(v_vpn_nav, "VPN (Pending)");
        } else {
            lv_label_set_text(v_vpn_nav, "VPN (Off)");
        }
    }
    if (v_vpn_nav_btn != NULL) {
        lv_obj_set_style_bg_color(v_vpn_nav_btn,
                                  vpn_up ? lv_color_hex(0x1f5f4a) :
                                  (vpn_enabled ? lv_color_hex(0x8a5a00) : lv_color_hex(0x5e2a2a)), 0);
    }

    char s[16], r[16];
    format_bytes_human(get_sta_bytes_sent(), s, sizeof(s));
    format_bytes_human(get_sta_bytes_received(), r, sizeof(r));
    snprintf(buf, sizeof(buf), "%s / %s", s, r);
    lv_label_set_text(v_bytes, buf);

    char up[32];
    format_uptime(get_uptime_seconds(), up, sizeof(up));
    lv_label_set_text(v_uptime, up);

    tab5_power_state_t st;
    tab5_power_read(&st);
    if (!st.valid) {
        lv_label_set_text(v_battery, "-");
    } else if (st.usb) {
        snprintf(buf, sizeof(buf), "%.2f V  %s", st.voltage,
                 st.charging ? "charging" : "USB");
        lv_label_set_text(v_battery, buf);
    } else {
        float watts = st.voltage * st.current;
        if (watts > 0.05f) {
            snprintf(buf, sizeof(buf), "%.2f V  %.0f mA  ~%.1f h", st.voltage,
                     st.current * 1000.0f, (7.4f * st.percent / 100.0f) / watts);
        } else {
            snprintf(buf, sizeof(buf), "%.2f V  %.0f mA", st.voltage,
                     st.current * 1000.0f);
        }
        lv_label_set_text(v_battery, buf);
    }
}

static void power_off_now(void *arg)
{
    (void)arg;
    ESP_LOGW(TAG, "power off requested");
    bsp_generate_poweroff_signal();
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static void power_off_cb(lv_event_t *e)
{
    (void)e;
    modal_confirm("Power off",
                  "Turn the router completely off?",
                  "Power off", power_off_now, NULL);
}

static void build_index(void)
{
    clear_index_ptrs();

    lv_obj_t *card = lv_obj_create(s_content);
    lv_obj_set_size(card, 680, 590);
    lv_obj_set_pos(card, 0, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x16213e), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 30, 0);
    lv_obj_set_style_border_width(card, 2, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x263859), 0);
    lv_obj_set_style_pad_all(card, 20, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    static const char *labels[] = {
        "AP SSID", "AP IP", "Web console", "AP Clients", "Uplink",
        "STA IP", "VPN", "Bytes up/down", "Uptime", "Battery",
    };
    lv_obj_t **vals[] = {
        &v_ap_ssid, &v_ap_ip, &v_web, &v_clients, &v_uplink,
        &v_sta_ip, &v_vpn, &v_bytes, &v_uptime, &v_battery,
    };

    for (int i = 0; i < 10; i++) {
        int y = 6 + i * 56;
        mk_label(card, labels[i], &lv_font_montserrat_24, lv_color_hex(0x8a93a6), 8, y);
        *vals[i] = mk_label(card, "-", &lv_font_montserrat_24, lv_color_hex(0xffffff), 250, y);
    }
    /* No bold face is linked in; fake bold with a same-colour outline. */
    lv_obj_set_style_text_outline_stroke_width(v_web, 2, 0);
    lv_obj_set_style_text_outline_stroke_color(v_web, lv_color_white(), 0);

    mk_label(s_content, "Router", &lv_font_montserrat_28, lv_color_hex(0x00d9ff), 8, 610);

    mk_nav_button(s_content, "Setup", PAGE_SETUP, lv_color_hex(0x0f3460), 0, 660);
    mk_nav_button(s_content, "Scan", PAGE_SCAN, lv_color_hex(0x145374), 237, 660);
    bool vpn_up_now = vpn_enabled && vpn_is_connected();
    lv_obj_t *vpn_btn = mk_nav_button(s_content,
                                      vpn_up_now ? "VPN (On)" :
                                      (vpn_enabled ? "VPN (Pending)" : "VPN (Off)"),
                                      PAGE_VPN,
                                      vpn_up_now ? lv_color_hex(0x1f5f4a) :
                                      (vpn_enabled ? lv_color_hex(0x8a5a00) : lv_color_hex(0x5e2a2a)),
                                      474, 660);
    v_vpn_nav_btn = vpn_btn;
    v_vpn_nav = lv_obj_get_child(vpn_btn, 0);

    lv_obj_t *poff = lv_button_create(s_content);
    lv_obj_set_size(poff, 680, 90);
    lv_obj_set_pos(poff, 0, 820);
    lv_obj_set_style_bg_color(poff, lv_color_hex(0x4b1d1d), 0);
    lv_obj_set_style_radius(poff, 20, 0);
    lv_obj_add_event_cb(poff, power_off_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *pol = lv_label_create(poff);
    lv_label_set_text(pol, LV_SYMBOL_POWER "  Power off");
    lv_obj_set_style_text_font(pol, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(pol, lv_color_hex(0xff8a80), 0);
    lv_obj_center(pol);
}

static void build_placeholder(ui_page_t page)
{
    lv_obj_t *card = lv_obj_create(s_content);
    lv_obj_set_size(card, 680, 420);
    lv_obj_set_pos(card, 0, 20);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x16213e), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 30, 0);
    lv_obj_set_style_border_width(card, 2, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x263859), 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    char buf[64];
    snprintf(buf, sizeof(buf), "%s", page_title(page));
    lv_obj_t *t = mk_label(card, buf, &lv_font_montserrat_40, lv_color_hex(0x00d9ff), 0, 60);
    lv_obj_set_width(t, 640);
    lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);

    lv_obj_t *s = mk_label(card, "Full page coming next.\nThe router data is live.", &lv_font_montserrat_28,
                           lv_color_hex(0xc0c0c0), 0, 180);
    lv_obj_set_width(s, 640);
    lv_obj_set_style_text_align(s, LV_TEXT_ALIGN_CENTER, 0);
}



static void config_reboot_cb(lv_event_t *e)
{
    (void)e;
    esp_restart();
}

static void factory_reset_now(void *arg)
{
    (void)arg;
    ESP_LOGW(TAG, "Factory defaults: erasing NVS");
    nvs_flash_deinit();
    esp_err_t err = nvs_flash_erase();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_erase failed: %s", esp_err_to_name(err));
    }
    esp_restart();
}

static void config_factory_cb(lv_event_t *e)
{
    (void)e;
    modal_confirm("Factory defaults",
                  "Erase WiFi, VPN, mappings and all other settings, "
                  "then reboot the router?",
                  "Erase & reboot", factory_reset_now, NULL);
}

/* ---------- WiFi scan ---------- */
static lv_obj_t *s_scan_list;
static volatile bool s_scan_running;

static void scan_btn_del_cb(lv_event_t *e)
{
    free(lv_obj_get_user_data(lv_event_get_target(e)));
}

static void scan_ap_cb(lv_event_t *e)
{
    const char *ssid_txt = (const char *)lv_obj_get_user_data(lv_event_get_target(e));
    if (ssid_txt == NULL) {
        return;
    }
    uplink_modal_open(ssid_txt);
}

static void scan_task(void *arg)
{
    (void)arg;
    wifi_scan_config_t cfg = { 0 };
    esp_err_t err = esp_wifi_scan_start(&cfg, true);

    uint16_t n = 0;
    wifi_ap_record_t *recs = NULL;
    if (err == ESP_OK) {
        esp_wifi_scan_get_ap_num(&n);
        if (n > 0) {
            recs = calloc(n, sizeof(*recs));
            if (recs) {
                esp_wifi_scan_get_ap_records(&n, recs);
            }
        }
    }

    bsp_display_lock(0);
    if (s_page == PAGE_SCAN && s_scan_list != NULL) {
        lv_obj_clean(s_scan_list);
        if (err != ESP_OK) {
            mk_label(s_scan_list, "Scan failed (WiFi busy?)", &lv_font_montserrat_24,
                     lv_color_hex(0xff5252), 10, 10);
        } else if (n == 0) {
            mk_label(s_scan_list, "No networks found", &lv_font_montserrat_24,
                     lv_color_hex(0x8a93a6), 10, 10);
        } else {
            for (int i = 0; i < n; i++) {
                char line[96];
                snprintf(line, sizeof(line), "%s   (%d dBm)", (char *)recs[i].ssid, recs[i].rssi);
                lv_obj_t *btn = lv_button_create(s_scan_list);
                lv_obj_set_size(btn, 660, 84);
                lv_obj_set_pos(btn, 0, i * 94);
                lv_obj_set_style_bg_color(btn, lv_color_hex(0x0f172a), 0);
                lv_obj_set_style_radius(btn, 16, 0);
                lv_obj_set_style_border_width(btn, 1, 0);
                lv_obj_set_style_border_color(btn, lv_color_hex(0x263859), 0);
                lv_obj_t *l = lv_label_create(btn);
                lv_label_set_text(l, line);
                lv_obj_set_style_text_font(l, &lv_font_montserrat_24, 0);
                lv_obj_set_style_text_color(l, lv_color_white(), 0);
                lv_obj_align(l, LV_ALIGN_LEFT_MID, 18, 0);
                char *copy = strdup((char *)recs[i].ssid);
                lv_obj_set_user_data(btn, copy);
                lv_obj_add_event_cb(btn, scan_ap_cb, LV_EVENT_CLICKED, NULL);
                lv_obj_add_event_cb(btn, scan_btn_del_cb, LV_EVENT_DELETE, NULL);
            }
        }
    }
    bsp_display_unlock();

    free(recs);
    s_scan_running = false;
    vTaskDelete(NULL);
}

static void scan_start_cb(lv_event_t *e)
{
    (void)e;
    if (s_scan_running || s_scan_list == NULL) {
        return;
    }
    lv_obj_clean(s_scan_list);
    mk_label(s_scan_list, "Scanning...", &lv_font_montserrat_24, lv_color_hex(0x00d9ff), 10, 10);
    s_scan_running = true;
    if (xTaskCreate(scan_task, "ui_scan", 6144, NULL, 5, NULL) != pdPASS) {
        s_scan_running = false;
    }
}

static void build_scan(void)
{
    s_scan_list = NULL;

    lv_obj_t *btn = lv_button_create(s_content);
    lv_obj_set_size(btn, 680, 90);
    lv_obj_set_pos(btn, 0, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x0f3460), 0);
    lv_obj_set_style_radius(btn, 20, 0);
    lv_obj_add_event_cb(btn, scan_start_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = lv_label_create(btn);
    lv_label_set_text(l, "Scan now");
    lv_obj_set_style_text_font(l, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_obj_center(l);

    s_scan_list = lv_obj_create(s_content);
    lv_obj_set_size(s_scan_list, 680, 980);
    lv_obj_set_pos(s_scan_list, 0, 110);
    lv_obj_set_style_bg_opa(s_scan_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_scan_list, 0, 0);
    lv_obj_set_style_pad_all(s_scan_list, 0, 0);
    lv_obj_set_scrollbar_mode(s_scan_list, LV_SCROLLBAR_MODE_AUTO);

    /* Scan immediately on entering the page; "Scan now" rescans. */
    scan_start_cb(NULL);
}


/* ---------- VPN ---------- */
static lv_obj_t *s_vpn_err;
static lv_obj_t *s_vpn_state_val;

static bool vpn_has_config(void)
{
    return vpn_private_key && vpn_private_key[0] &&
           vpn_public_key && vpn_public_key[0] &&
           vpn_endpoint && vpn_endpoint[0] &&
           vpn_address && vpn_address[0];
}

static esp_err_t vpn_disable_tcpip(void *arg)
{
    (void)arg;
    vpn_disconnect();
    return ESP_OK;
}

static void vpn_disable_task(void *arg)
{
    (void)arg;
    vpn_enabled = 0;
    set_config_param_int("vpn_enabled", 0);

    /* Tear down lwIP netif/portmaps on the tcpip thread, not the LVGL task. */
    if (vpn_connected || vpn_is_connected()) {
        esp_netif_tcpip_exec(vpn_disable_tcpip, NULL);
    }

    bsp_display_lock(0);
    if (s_page == PAGE_VPN) {
        page_refresh(PAGE_VPN);
    }
    bsp_display_unlock();
    vTaskDelete(NULL);
}

static void vpn_toggle_cb(lv_event_t *e)
{
    (void)e;

    if (vpn_enabled) {
        /* Disable without a mandatory reboot. */
        if (xTaskCreate(vpn_disable_task, "vpn_disable", 8192, NULL, 5, NULL) != pdPASS) {
            vpn_enabled = 0;
            set_config_param_int("vpn_enabled", 0);
            page_refresh(PAGE_VPN);
        }
        return;
    }

    if (!vpn_has_config()) {
        if (s_vpn_err) {
            lv_label_set_text(s_vpn_err, "No WireGuard config. Import wg.conf from SD first.");
        }
        return;
    }

    vpn_enabled = 1;
    set_config_param_int("vpn_enabled", 1);
    tab5_vpn_apply_async();
}

static void vpn_import_sd_cb(lv_event_t *e)
{
    (void)e;
    if (s_vpn_err) {
        lv_label_set_text(s_vpn_err, "");
    }

    esp_err_t err = bsp_sdcard_init("/sdcard", 5);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        if (s_vpn_err) lv_label_set_text(s_vpn_err, "SD card not available");
        return;
    }

    FILE *f = fopen("/sdcard/wg.conf", "r");
    if (f == NULL) {
        if (s_vpn_err) lv_label_set_text(s_vpn_err, "No /sdcard/wg.conf found");
        return;
    }

    char *buf = calloc(1, 4097);
    if (buf == NULL) {
        fclose(f);
        if (s_vpn_err) lv_label_set_text(s_vpn_err, "Out of memory");
        return;
    }
    size_t n = fread(buf, 1, 4096, f);
    fclose(f);
    buf[n] = '\0';

    err = vpn_import_conf(buf);
    free(buf);
    if (err != ESP_OK) {
        if (s_vpn_err) lv_label_set_text(s_vpn_err, "Invalid WireGuard config");
        return;
    }
    set_config_param_int("vpn_enabled", 1);
    tab5_vpn_apply_async();
}

static lv_obj_t *vpn_row(lv_obj_t *card, const char *label, const char *value, int y)
{
    mk_label(card, label, &lv_font_montserrat_24, lv_color_hex(0x8a93a6), 10, y);
    lv_obj_t *v = mk_label(card, value, &lv_font_montserrat_24, lv_color_white(), 240, y);
    lv_obj_set_width(v, 400);
    return v;
}

static void vpn_apply_task(void *arg)
{
    (void)arg;
    /* vpn_reload() re-reads NVS, tears the old tunnel down and brings the new
     * one up.  Runs in its own task so the LVGL thread never blocks. */
    esp_err_t err = vpn_reload();

    bsp_display_lock(0);
    page_refresh(PAGE_VPN);
    if (err != ESP_OK && s_vpn_err != NULL) {
        lv_label_set_text(s_vpn_err, err == ESP_ERR_INVALID_ARG
                          ? "Missing WireGuard configuration"
                          : "VPN could not connect");
    }
    bsp_display_unlock();
    vTaskDelete(NULL);
}

void tab5_vpn_apply_async(void)
{
    if (xTaskCreate(vpn_apply_task, "vpn_apply", 12288, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "failed to start vpn_apply task");
    }
}

static esp_err_t vpn_clear_tcpip(void *arg)
{
    (void)arg;
    vpn_disconnect();
    return ESP_OK;
}

/* Wipe the stored WireGuard settings without a reboot. */
static void vpn_delete_task(void *arg)
{
    (void)arg;
    vpn_enabled = 0;
    set_config_param_int("vpn_enabled", 0);
    set_config_param_str("vpn_privkey", "");
    set_config_param_str("vpn_pubkey", "");
    set_config_param_str("vpn_psk", "");
    set_config_param_str("vpn_endpoint", "");
    set_config_param_str("vpn_ip", "");
    set_config_param_str("vpn_mask", "255.255.255.255");
    set_config_param_str("vpn_dns", "");

    if (vpn_connected || vpn_is_connected()) {
        esp_netif_tcpip_exec(vpn_clear_tcpip, NULL);
    }

    /* Refresh the in-RAM copies the UI reads. */
    vpn_private_key = strdup("");
    vpn_public_key = strdup("");
    vpn_preshared_key = strdup("");
    vpn_endpoint = strdup("");
    vpn_address = strdup("");
    vpn_netmask = strdup("255.255.255.255");
    vpn_dns = strdup("");

    bsp_display_lock(0);
    if (s_page == PAGE_VPN) {
        page_refresh(PAGE_VPN);
    }
    bsp_display_unlock();
    vTaskDelete(NULL);
}

static void vpn_delete_now(void *arg)
{
    (void)arg;
    if (s_vpn_err) lv_label_set_text(s_vpn_err, "");
    if (xTaskCreate(vpn_delete_task, "vpn_delete", 8192, NULL, 5, NULL) != pdPASS) {
        if (s_vpn_err) lv_label_set_text(s_vpn_err, "Failed to delete configuration");
    }
}

static void vpn_delete_cb(lv_event_t *e)
{
    (void)e;
    modal_confirm("Delete configuration",
                  "Remove the saved WireGuard keys and disable the VPN?",
                  "Delete", vpn_delete_now, NULL);
}

static void vpn_manual_open_cb(lv_event_t *e)
{
    (void)e;
    page_refresh(PAGE_VPN_MANUAL);
}

static void vpn_scan_qr_cb(lv_event_t *e)
{
    (void)e;
    page_refresh(PAGE_VPN_QR);
}

static void vpn_state_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (s_page != PAGE_VPN || s_vpn_state_val == NULL) {
        return;
    }
    const char *state;
    lv_color_t color;
    if (!vpn_enabled) {
        state = "Off"; color = lv_color_hex(0x8a93a6);
    } else if (vpn_is_connected()) {
        state = "Connected"; color = lv_color_hex(0x4caf50);
    } else if (vpn_connected) {
        state = "Handshake pending"; color = lv_color_hex(0xffc107);
    } else {
        state = "Disconnected"; color = lv_color_hex(0x8a93a6);
    }
    lv_label_set_text(s_vpn_state_val, state);
    lv_obj_set_style_text_color(s_vpn_state_val, color, 0);
}

static void build_vpn(void)
{
    s_vpn_err = NULL;

    lv_obj_t *card = mk_card(s_content, 0, 420);
    mk_label(card, "WireGuard VPN", &lv_font_montserrat_32, lv_color_hex(0x00d9ff), 10, 8);

    char buf[160];
    vpn_row(card, "Enabled", vpn_enabled ? "Yes" : "No", 60);

    const char *state;
    lv_color_t state_color;
    if (!vpn_enabled) {
        state = "Off"; state_color = lv_color_hex(0x8a93a6);
    } else if (vpn_is_connected()) {
        state = "Connected"; state_color = lv_color_hex(0x4caf50);
    } else if (vpn_connected) {
        state = "Handshake pending"; state_color = lv_color_hex(0xffc107);
    } else {
        state = "Disconnected"; state_color = lv_color_hex(0x8a93a6);
    }
    s_vpn_state_val = vpn_row(card, "State", state, 124);
    lv_obj_set_style_text_color(s_vpn_state_val, state_color, 0);

    vpn_row(card, "Endpoint", (vpn_endpoint && vpn_endpoint[0]) ? vpn_endpoint : "-", 188);
    vpn_row(card, "Tunnel IP", (vpn_address && vpn_address[0]) ? vpn_address : "-", 252);

    snprintf(buf, sizeof(buf), "%ld", (long)vpn_mtu);
    vpn_row(card, "MTU", buf, 316);

    bool has_cfg = vpn_has_config();

    /* Enable/Disable only makes sense once a config is stored. */
    if (has_cfg) {
        lv_obj_t *toggle = lv_button_create(s_content);
        lv_obj_set_size(toggle, 330, 80);
        lv_obj_set_pos(toggle, 0, 440);
        lv_obj_set_style_bg_color(toggle, vpn_enabled ? lv_color_hex(0x7f1d1d) : lv_color_hex(0x166534), 0);
        lv_obj_set_style_radius(toggle, 16, 0);
        lv_obj_add_event_cb(toggle, vpn_toggle_cb, LV_EVENT_CLICKED, NULL);
        lv_obj_t *tl = lv_label_create(toggle);
        lv_label_set_text(tl, vpn_enabled ? "Disable VPN" : "Enable VPN");
        lv_obj_set_style_text_font(tl, &lv_font_montserrat_24, 0);
        lv_obj_set_style_text_color(tl, lv_color_white(), 0);
        lv_obj_center(tl);
    }

    lv_obj_t *imp = lv_button_create(s_content);
    lv_obj_set_size(imp, has_cfg ? 330 : 680, 80);
    lv_obj_set_pos(imp, has_cfg ? 350 : 0, 440);
    lv_obj_set_style_bg_color(imp, lv_color_hex(0x0f3460), 0);
    lv_obj_set_style_radius(imp, 16, 0);
    lv_obj_add_event_cb(imp, vpn_import_sd_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *il = lv_label_create(imp);
    lv_label_set_text(il, "Import from SD");
    lv_obj_set_style_text_font(il, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(il, lv_color_white(), 0);
    lv_obj_center(il);

    lv_obj_t *manual = lv_button_create(s_content);
    lv_obj_set_size(manual, 330, 80);
    lv_obj_set_pos(manual, 0, 540);
    lv_obj_set_style_bg_color(manual, lv_color_hex(0x3a2a5e), 0);
    lv_obj_set_style_radius(manual, 16, 0);
    lv_obj_add_event_cb(manual, vpn_manual_open_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ml = lv_label_create(manual);
    lv_label_set_text(ml, "Manual setup");
    lv_obj_set_style_text_font(ml, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(ml, lv_color_white(), 0);
    lv_obj_center(ml);

    lv_obj_t *scan = lv_button_create(s_content);
    lv_obj_set_size(scan, 330, 80);
    lv_obj_set_pos(scan, 350, 540);
    lv_obj_set_style_bg_color(scan, lv_color_hex(0x1f5f4a), 0);
    lv_obj_set_style_radius(scan, 16, 0);
    lv_obj_add_event_cb(scan, vpn_scan_qr_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *scl = lv_label_create(scan);
    lv_label_set_text(scl, "Scan QR");
    lv_obj_set_style_text_font(scl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(scl, lv_color_white(), 0);
    lv_obj_center(scl);

    /* Delete is only useful when something is stored. */
    if (has_cfg) {
        lv_obj_t *del = lv_button_create(s_content);
        lv_obj_set_size(del, 680, 80);
        lv_obj_set_pos(del, 0, 640);
        lv_obj_set_style_bg_color(del, lv_color_hex(0x4b1d1d), 0);
        lv_obj_set_style_radius(del, 16, 0);
        lv_obj_add_event_cb(del, vpn_delete_cb, LV_EVENT_CLICKED, NULL);
        lv_obj_t *dl = lv_label_create(del);
        lv_label_set_text(dl, "Delete configuration");
        lv_obj_set_style_text_font(dl, &lv_font_montserrat_24, 0);
        lv_obj_set_style_text_color(dl, lv_color_hex(0xff8a80), 0);
        lv_obj_center(dl);
    }

    s_vpn_err = mk_label(s_content, "", &lv_font_montserrat_20, lv_color_hex(0xff5252), 0, 744);
    lv_obj_set_width(s_vpn_err, 680);
    lv_obj_set_style_text_align(s_vpn_err, LV_TEXT_ALIGN_CENTER, 0);

    if (vpn_enabled && !vpn_has_config()) {
        lv_label_set_text(s_vpn_err, "No configuration. Press Disable VPN to turn it off.");
    }

    lv_obj_t *note = mk_label(s_content,
        "Put a WireGuard config at /sdcard/wg.conf\n"
        "and tap Import from SD.\n"
        "The VPN connects right after import.", &lv_font_montserrat_20,
        lv_color_hex(0x8a93a6), 0, 812);
    lv_obj_set_width(note, 680);
    lv_obj_set_style_text_align(note, LV_TEXT_ALIGN_CENTER, 0);
}


/* ---------- VPN manual configuration ---------- */
static lv_obj_t *s_vm_priv, *s_vm_ip, *s_vm_mask, *s_vm_dns, *s_vm_mtu;
static lv_obj_t *s_vm_pub, *s_vm_psk, *s_vm_endpoint, *s_vm_port, *s_vm_ka;
static lv_obj_t *s_vm_en, *s_vm_ks, *s_vm_rall;
static lv_obj_t *s_vm_err;

/* Accept "24" or "255.255.255.0" and return the prefix length. */
static int netmask_to_prefix(const char *mask)
{
    if (mask == NULL || mask[0] == '\0') {
        return 32;
    }
    char *end = NULL;
    long v = strtol(mask, &end, 10);
    if (end != NULL && *end == '\0' && v >= 0 && v <= 32) {
        return (int)v;
    }
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (sscanf(mask, "%u.%u.%u.%u", &a, &b, &c, &d) == 4) {
        uint32_t m = ((uint32_t)a << 24) | ((uint32_t)b << 16) |
                     ((uint32_t)c << 8) | (uint32_t)d;
        int prefix = 0;
        while (m & 0x80000000u) {
            prefix++;
            m <<= 1;
        }
        return prefix;
    }
    return 32;
}

static void vpn_manual_save_cb(lv_event_t *e)
{
    (void)e;

    const char *ip = lv_textarea_get_text(s_vm_ip);
    if (ip[0] == '\0') {
        lv_label_set_text(s_vm_err, "Tunnel IP is required");
        return;
    }
    char addr[96];
    if (strchr(ip, '/') != NULL) {
        strlcpy(addr, ip, sizeof(addr));
    } else {
        snprintf(addr, sizeof(addr), "%s/%d", ip,
                 netmask_to_prefix(lv_textarea_get_text(s_vm_mask)));
    }

    const char *host = lv_textarea_get_text(s_vm_endpoint);
    if (host[0] == '\0') {
        lv_label_set_text(s_vm_err, "Endpoint is required");
        return;
    }
    const char *port_txt = lv_textarea_get_text(s_vm_port);
    long port = port_txt[0] ? strtol(port_txt, NULL, 10) : (long)vpn_port;
    if (port <= 0 || port > 65535) {
        port = 51820;
    }
    char endpoint[128];
    if (strchr(host, ':') != NULL) {
        strlcpy(endpoint, host, sizeof(endpoint));
    } else {
        snprintf(endpoint, sizeof(endpoint), "%s:%ld", host, port);
    }

    bool rall = lv_obj_has_state(s_vm_rall, LV_STATE_CHECKED);
    const char *allowed = rall ? "0.0.0.0/0" : "";

    char cfg[1280];
    int n = snprintf(cfg, sizeof(cfg),
        "[Interface]\n"
        "PrivateKey = %s\n"
        "Address = %s\n"
        "DNS = %s\n"
        "MTU = %s\n"
        "\n"
        "[Peer]\n"
        "PublicKey = %s\n"
        "PresharedKey = %s\n"
        "Endpoint = %s\n"
        "AllowedIPs = %s\n"
        "PersistentKeepalive = %s\n",
        lv_textarea_get_text(s_vm_priv),
        addr,
        lv_textarea_get_text(s_vm_dns),
        lv_textarea_get_text(s_vm_mtu),
        lv_textarea_get_text(s_vm_pub),
        lv_textarea_get_text(s_vm_psk),
        endpoint,
        allowed,
        lv_textarea_get_text(s_vm_ka));

    if (n <= 0 || n >= (int)sizeof(cfg)) {
        lv_label_set_text(s_vm_err, "Configuration too long");
        return;
    }

    esp_err_t err = vpn_import_conf(cfg);
    if (err != ESP_OK) {
        lv_label_set_text(s_vm_err, "Missing or invalid required fields");
        return;
    }

    /* Match the web form: the VPN can be saved disabled, and the kill
     * switch / route-all options live outside the .conf. */
    bool enabled = lv_obj_has_state(s_vm_en, LV_STATE_CHECKED);
    bool ks = lv_obj_has_state(s_vm_ks, LV_STATE_CHECKED);
    vpn_enabled = enabled ? 1 : 0;
    set_config_param_int("vpn_enabled", vpn_enabled);
    vpn_killswitch = ks ? 1 : 0;
    set_config_param_int("vpn_ks", vpn_killswitch);
    vpn_route_all = rall ? 1 : 0;
    set_config_param_int("vpn_rall", vpn_route_all);

    tab5_vpn_apply_async();
}

static void build_vpn_manual(void)
{
    s_vm_err = NULL;

    char ip[64] = "", mask[64], port[16], mtu[16], ka[16];
    if (vpn_address && vpn_address[0]) {
        strlcpy(ip, vpn_address, sizeof(ip));
        char *slash = strchr(ip, '/');
        if (slash != NULL) {
            *slash = '\0';
        }
    }
    strlcpy(mask, (vpn_netmask && vpn_netmask[0]) ? vpn_netmask : "255.255.255.255",
            sizeof(mask));
    snprintf(port, sizeof(port), "%ld", (long)vpn_port);
    snprintf(mtu, sizeof(mtu), "%ld", (long)vpn_mtu);
    snprintf(ka, sizeof(ka), "%ld", (long)vpn_keepalive);

    lv_obj_t *c1 = mk_card(s_content, 0, 560);
    mk_label(c1, "Interface", &lv_font_montserrat_32, lv_color_hex(0x00d9ff), 10, 8);
    s_vm_priv = mk_field(c1, "Private key", vpn_private_key, true, 50);
    s_vm_ip = mk_field(c1, "Tunnel IP", ip, false, 150);
    s_vm_mask = mk_field(c1, "Netmask (255.255.255.0 or 24)", mask, false, 250);
    s_vm_dns = mk_field(c1, "DNS (optional)", vpn_dns, false, 350);
    s_vm_mtu = mk_field(c1, "MTU", mtu, false, 450);

    lv_obj_t *c2 = mk_card(s_content, 580, 560);
    mk_label(c2, "Peer", &lv_font_montserrat_32, lv_color_hex(0x00d9ff), 10, 8);
    s_vm_pub = mk_field(c2, "Public key", vpn_public_key, false, 50);
    s_vm_psk = mk_field(c2, "Preshared key (optional)", vpn_preshared_key, true, 150);
    s_vm_endpoint = mk_field(c2, "Endpoint (host or IP)", vpn_endpoint, false, 250);
    s_vm_port = mk_field(c2, "Port", port, false, 350);
    s_vm_ka = mk_field(c2, "Persistent keepalive", ka, false, 450);

    lv_obj_t *c3 = mk_card(s_content, 1160, 340);
    mk_label(c3, "Options", &lv_font_montserrat_32, lv_color_hex(0x00d9ff), 10, 8);
    add_switch_row(c3, "Enabled", vpn_enabled != 0, &s_vm_en, 60);
    add_switch_row(c3, "Kill switch", vpn_killswitch != 0, &s_vm_ks, 160);
    add_switch_row(c3, "Route all traffic", vpn_route_all != 0, &s_vm_rall, 260);

    lv_obj_t *save = lv_button_create(s_content);
    lv_obj_set_size(save, 680, 90);
    lv_obj_set_pos(save, 0, 1520);
    lv_obj_set_style_bg_color(save, lv_color_hex(0x166534), 0);
    lv_obj_set_style_radius(save, 20, 0);
    lv_obj_add_event_cb(save, vpn_manual_save_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *sl = lv_label_create(save);
    lv_label_set_text(sl, "Save VPN config");
    lv_obj_set_style_text_font(sl, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(sl, lv_color_white(), 0);
    lv_obj_center(sl);

    s_vm_err = mk_label(s_content, "", &lv_font_montserrat_20, lv_color_hex(0xff5252), 0, 1630);
    lv_obj_set_width(s_vm_err, 680);
    lv_obj_set_style_text_align(s_vm_err, LV_TEXT_ALIGN_CENTER, 0);
}


/* ---------- VPN QR scan ---------- */
static lv_obj_t *s_qr_canvas;
static lv_obj_t *s_qr_status;

static void build_vpn_qr(void)
{
    s_qr_canvas = NULL;
    s_qr_status = NULL;

    uint16_t *buf = tab5_qr_preview_buffer();
    if (buf == NULL) {
        mk_label(s_content, "Out of memory for camera preview", &lv_font_montserrat_24,
                 lv_color_hex(0xff5252), 0, 20);
        return;
    }

    s_qr_canvas = lv_canvas_create(s_content);
    lv_canvas_set_buffer(s_qr_canvas, buf, TAB5_QR_PREVIEW_W, TAB5_QR_PREVIEW_H,
                         LV_COLOR_FORMAT_RGB565);
    lv_obj_set_pos(s_qr_canvas, 180, 20);
    lv_obj_set_style_border_width(s_qr_canvas, 2, 0);
    lv_obj_set_style_border_color(s_qr_canvas, lv_color_hex(0x00d9ff), 0);

    /* Scan region guide: the decoder also tries this centered 640x640 crop. */
    lv_obj_t *box = lv_obj_create(s_content);
    lv_obj_set_size(box, 320, 320);
    lv_obj_set_pos(box, 200, 180);
    lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(box, 3, 0);
    lv_obj_set_style_border_color(box, lv_color_hex(0x00d9ff), 0);
    lv_obj_set_style_radius(box, 12, 0);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_CLICKABLE);

    s_qr_status = mk_label(s_content, "Align the QR inside the box...", &lv_font_montserrat_24,
                           lv_color_white(), 40, 690);
    lv_obj_set_width(s_qr_status, 640);
    lv_obj_set_style_text_align(s_qr_status, LV_TEXT_ALIGN_CENTER, 0);

    lv_obj_t *hint = mk_label(s_content,
        "Hold the QR code from wg.conf in front of the back camera.\n"
        "When it is decoded, the VPN config is imported and the VPN connects.",
        &lv_font_montserrat_20, lv_color_hex(0x8a93a6), 40, 770);
    lv_obj_set_width(hint, 640);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);

    tab5_qr_start(s_qr_canvas, s_qr_status);
}

static void page_refresh(ui_page_t page)
{
    modal_close();
    if (s_page == PAGE_VPN_QR && page != PAGE_VPN_QR) {
        tab5_qr_stop();
    }
    lv_obj_clean(s_content);
    clear_index_ptrs();
    s_vpn_state_val = NULL;
    s_setup_err = NULL;
    s_ap_ssid_ta = s_ap_pw_ta = NULL;
    s_scan_list = NULL;
    s_page = page;
    lv_label_set_text(s_title, page_title(page));
    if (page == PAGE_INDEX) {
        lv_obj_add_flag(s_back, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(s_icon, LV_OBJ_FLAG_HIDDEN);
        build_index();
    } else {
        lv_obj_clear_flag(s_back, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_icon, LV_OBJ_FLAG_HIDDEN);
        if (page == PAGE_SETUP) {
            build_setup();
        } else if (page == PAGE_SCAN) {
            build_scan();
        } else if (page == PAGE_VPN) {
            build_vpn();
        } else if (page == PAGE_VPN_MANUAL) {
            build_vpn_manual();
        } else if (page == PAGE_VPN_QR) {
            build_vpn_qr();
        } else {
            build_placeholder(page);
        }
    }
    lv_obj_update_layout(s_title_row);
    lv_obj_align(s_title_row, LV_ALIGN_LEFT_MID, 86, 0);
}

static void back_cb(lv_event_t *e)
{
    (void)e;
    if (s_page == PAGE_VPN_QR) {
        tab5_qr_stop();
    }
    page_refresh((s_page == PAGE_VPN_MANUAL || s_page == PAGE_VPN_QR) ? PAGE_VPN : PAGE_INDEX);
}

void tab5_ui_init(void)
{
    esp_err_t err = bsp_i2c_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2C init failed: %s", esp_err_to_name(err));
        return;
    }

    bsp_io_expander_pi4ioe_init(bsp_i2c_get_handle());

    /* The C6 needs this even when the UI is disabled. */
    bsp_set_wifi_power_enable(true);
    bsp_reset_tp();

#if TAB5_HEADLESS
    /* Router-only test: no display/LVGL/touch/IMU/battery UI. The LVGL
     * draw buffers would otherwise take a large chunk of internal DMA
     * memory, which the SDIO transport needs. */
    ESP_LOGW(TAG, "headless mode: display, UI, IMU and battery disabled");
    return;
#else
    tab5_power_init();
    tab5_beep_init();
    if (accel_gyro_bmi270_init(bsp_i2c_get_handle()) == ESP_OK) {
        accel_gyro_bmi270_clear_irq_int();
        accel_gyro_bmi270_enable_sensor();
    }

    s_disp = bsp_display_start();
    if (s_disp == NULL) {
        ESP_LOGE(TAG, "display init failed");
        return;
    }
    bsp_display_backlight_on();
    ESP_LOGI(TAG, "display ready: %dx%d", BSP_LCD_H_RES, BSP_LCD_V_RES);
#endif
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

    lv_obj_t *bar = lv_obj_create(scr);
    lv_obj_set_size(bar, 720, 110);
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x111827), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_radius(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    s_back = lv_button_create(bar);
    lv_obj_set_size(s_back, 70, 70);
    lv_obj_set_pos(s_back, 12, 20);
    lv_obj_set_style_bg_color(s_back, lv_color_hex(0x1f2a44), 0);
    lv_obj_set_style_radius(s_back, 18, 0);
    lv_obj_add_event_cb(s_back, back_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl = lv_label_create(s_back);
    lv_label_set_text(bl, "<");
    lv_obj_set_style_text_font(bl, &lv_font_montserrat_40, 0);
    lv_obj_set_style_text_color(bl, lv_color_white(), 0);
    lv_obj_center(bl);

    /* Centered icon + title group. */
    /* Same visual style as the back button, in the same slot. */
    s_icon = lv_button_create(bar);
    lv_obj_set_size(s_icon, 70, 70);
    lv_obj_set_pos(s_icon, 12, 20);
    lv_obj_set_style_bg_color(s_icon, lv_color_hex(0x1f2a44), 0);
    lv_obj_set_style_radius(s_icon, 18, 0);
    /* No padding/border so the 70x70 antenna container matches the button
     * exactly and the glyph stays centred like the original label. */
    lv_obj_set_style_pad_all(s_icon, 0, 0);
    lv_obj_set_style_border_width(s_icon, 0, 0);
    antenna_init(s_icon);

    s_title_row = lv_obj_create(bar);
    lv_obj_set_size(s_title_row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(s_title_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_title_row, 0, 0);
    lv_obj_set_style_pad_all(s_title_row, 0, 0);
    lv_obj_set_style_pad_column(s_title_row, 10, 0);
    lv_obj_set_flex_flow(s_title_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_title_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_align(s_title_row, LV_ALIGN_LEFT_MID, 86, 0);

    s_title = mk_label(s_title_row, "ESP32 NAT Router", &lv_font_montserrat_28,
                       lv_color_hex(0x00d9ff), 0, 0);

    battery_init(bar);
    lv_timer_create(battery_refresh_cb, 2000, NULL);

    s_indev = lv_indev_get_next(NULL);
    if (s_indev != NULL) {
        lv_indev_add_event_cb(s_indev, screen_activity_cb, LV_EVENT_PRESSED, NULL);
    }
    lv_timer_create(screen_timer_cb, 100, NULL);
    xTaskCreate(imu_wake_task, "imu_wake", 8192, NULL, 3, NULL);
    xTaskCreate(wifi_rssi_task, "wifi_rssi", 8192, NULL, 3, NULL);

    s_content = lv_obj_create(scr);
    lv_obj_set_size(s_content, 720, 1140);
    lv_obj_set_pos(s_content, 0, 120);
    lv_obj_set_style_bg_opa(s_content, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_content, 0, 0);
    lv_obj_set_style_pad_all(s_content, 20, 0);
    lv_obj_add_flag(s_content, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_content, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_content, LV_SCROLLBAR_MODE_AUTO);

    page_refresh(PAGE_INDEX);
    lv_timer_create(index_refresh_cb, 1000, NULL);
    lv_timer_create(vpn_state_timer_cb, 1000, NULL);

    bsp_display_unlock();
}

#else

void tab5_ui_init(void) {}
void tab5_ui_start(void) {}

#endif
