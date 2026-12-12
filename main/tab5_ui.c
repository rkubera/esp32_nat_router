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

static const char *TAG = "tab5_ui";
static lv_display_t *s_disp;

typedef enum {
    PAGE_INDEX = 0,
    PAGE_SETUP,
    PAGE_SCAN,
    PAGE_CONFIG,
    PAGE_MAPPINGS,
    PAGE_FIREWALL,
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
static lv_obj_t *v_sta_ip, *v_vpn, *v_bytes, *v_uptime;

static const char *page_title(ui_page_t p)
{
    switch (p) {
    case PAGE_SETUP: return "Setup";
    case PAGE_SCAN: return "WiFi Scan";
    case PAGE_CONFIG: return "Configuration";
    case PAGE_MAPPINGS: return "Mappings";
    case PAGE_FIREWALL: return "Firewall";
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
static lv_obj_t *s_ap_ssid_ta, *s_ap_pw_ta, *s_sta_ssid_ta, *s_sta_pw_ta, *s_setup_err;
static char s_scan_ssid[33];
static bool s_scan_ssid_set;

static void setup_save_cb(lv_event_t *e)
{
    (void)e;
    const char *ap_ssid_txt = lv_textarea_get_text(s_ap_ssid_ta);
    const char *ap_pw = lv_textarea_get_text(s_ap_pw_ta);
    const char *sta_ssid = lv_textarea_get_text(s_sta_ssid_ta);
    const char *sta_pw = lv_textarea_get_text(s_sta_pw_ta);

    size_t plen = strlen(ap_pw);
    if (plen > 0 && plen < 8) {
        if (s_setup_err) {
            lv_label_set_text(s_setup_err, "AP password must be empty or at least 8 characters");
        }
        return;
    }

    set_config_param_str("ap_ssid", ap_ssid_txt);
    set_config_param_str("ap_passwd", ap_pw);
    set_config_param_str("ssid", sta_ssid);
    set_config_param_str("passwd", sta_pw);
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

    lv_obj_t *c1 = mk_card(s_content, 0, 320);
    mk_label(c1, "Access Point", &lv_font_montserrat_32, lv_color_hex(0x00d9ff), 10, 8);
    s_ap_ssid_ta = mk_field(c1, "SSID", ap_ssid, false, 58);
    s_ap_pw_ta = mk_field(c1, "Password", ap_passwd, true, 163);

    lv_obj_t *c2 = mk_card(s_content, 332, 320);
    mk_label(c2, "Uplink (Internet)", &lv_font_montserrat_32, lv_color_hex(0x00d9ff), 10, 8);
    s_sta_ssid_ta = mk_field(c2, "SSID", (s_scan_ssid_set && s_scan_ssid[0]) ? s_scan_ssid : ssid, false, 58);
    s_sta_pw_ta = mk_field(c2, "Password", passwd, true, 163);
    s_scan_ssid_set = false;

    lv_obj_t *scan_btn = lv_button_create(s_content);
    lv_obj_set_size(scan_btn, 206, 90);
    lv_obj_set_pos(scan_btn, 0, 676);
    lv_obj_set_style_bg_color(scan_btn, lv_color_hex(0x0f3460), 0);
    lv_obj_set_style_radius(scan_btn, 20, 0);
    lv_obj_add_event_cb(scan_btn, goto_scan_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *sl = lv_label_create(scan_btn);
    lv_label_set_text(sl, "Scan WiFi");
    lv_obj_set_style_text_font(sl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(sl, lv_color_white(), 0);
    lv_obj_center(sl);

    lv_obj_t *save_btn = lv_button_create(s_content);
    lv_obj_set_size(save_btn, 443, 90);
    lv_obj_set_pos(save_btn, 237, 676);
    lv_obj_set_style_bg_color(save_btn, lv_color_hex(0x166534), 0);
    lv_obj_set_style_radius(save_btn, 20, 0);
    lv_obj_add_event_cb(save_btn, setup_save_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *sv = lv_label_create(save_btn);
    lv_label_set_text(sv, "Save & Reboot");
    lv_obj_set_style_text_font(sv, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(sv, lv_color_white(), 0);
    lv_obj_center(sv);

    s_setup_err = mk_label(s_content, "", &lv_font_montserrat_20, lv_color_hex(0xff5252), 0, 790);
    lv_obj_set_width(s_setup_err, 680);
    lv_obj_set_style_text_align(s_setup_err, LV_TEXT_ALIGN_CENTER, 0);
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
    v_sta_ip = v_vpn = v_bytes = v_uptime = NULL;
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

    if (ap_connect) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            snprintf(buf, sizeof(buf), "Connected  %d dBm", ap.rssi);
        } else {
            snprintf(buf, sizeof(buf), "Connected");
        }
    } else {
        snprintf(buf, sizeof(buf), "Disconnected");
    }
    lv_label_set_text(v_uplink, buf);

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

    char s[16], r[16];
    format_bytes_human(get_sta_bytes_sent(), s, sizeof(s));
    format_bytes_human(get_sta_bytes_received(), r, sizeof(r));
    snprintf(buf, sizeof(buf), "%s / %s", s, r);
    lv_label_set_text(v_bytes, buf);

    char up[32];
    format_uptime(get_uptime_seconds(), up, sizeof(up));
    lv_label_set_text(v_uptime, up);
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
        "STA IP", "VPN", "Bytes up/down", "Uptime",
    };
    lv_obj_t **vals[] = {
        &v_ap_ssid, &v_ap_ip, &v_web, &v_clients, &v_uplink,
        &v_sta_ip, &v_vpn, &v_bytes, &v_uptime,
    };

    for (int i = 0; i < 9; i++) {
        int y = 6 + i * 62;
        mk_label(card, labels[i], &lv_font_montserrat_24, lv_color_hex(0x8a93a6), 8, y);
        *vals[i] = mk_label(card, "-", &lv_font_montserrat_24, lv_color_hex(0xffffff), 250, y);
    }
    /* No bold face is linked in; fake bold with a same-colour outline. */
    lv_obj_set_style_text_outline_stroke_width(v_web, 2, 0);
    lv_obj_set_style_text_outline_stroke_color(v_web, lv_color_white(), 0);

    mk_label(s_content, "Router", &lv_font_montserrat_28, lv_color_hex(0x00d9ff), 8, 610);

    mk_nav_button(s_content, "Setup", PAGE_SETUP, lv_color_hex(0x0f3460), 0, 660);
    mk_nav_button(s_content, "Scan", PAGE_SCAN, lv_color_hex(0x145374), 237, 660);
    mk_nav_button(s_content, "Config", PAGE_CONFIG, lv_color_hex(0x3a2a5e), 474, 660);

    mk_nav_button(s_content, "Mappings", PAGE_MAPPINGS, lv_color_hex(0x1f5f4a), 0, 800);
    mk_nav_button(s_content, "Firewall", PAGE_FIREWALL, lv_color_hex(0x5e2a2a), 237, 800);
    mk_nav_button(s_content, "VPN", PAGE_VPN, lv_color_hex(0x5e4a1f), 474, 800);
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



/* ---------- Configuration: AP settings ---------- */
static lv_obj_t *s_cfg_ap_ssid, *s_cfg_ap_pw, *s_cfg_ap_ip, *s_cfg_hostname, *s_cfg_dns;
static lv_obj_t *s_cfg_hidden, *s_cfg_nat, *s_cfg_ap_enabled, *s_cfg_err;
static lv_obj_t *s_cfg_ap_open, *s_cfg_sta_open;
static lv_obj_t *s_cfg_ap_auth, *s_cfg_eap, *s_cfg_phase2;
static lv_obj_t *s_cfg_cert, *s_cfg_notime;
static lv_obj_t *s_cfg_ap_mac, *s_cfg_sta_mac;
static lv_obj_t *s_cfg_sta_ssid, *s_cfg_sta_pw, *s_cfg_ent_user, *s_cfg_ent_ident;
static lv_obj_t *s_cfg_sta_ip, *s_cfg_sta_mask, *s_cfg_sta_gw;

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

static bool parse_mac_str(const char *txt, uint8_t mac[6])
{
    unsigned int m[6];
    if (sscanf(txt, "%02x:%02x:%02x:%02x:%02x:%02x",
               &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        mac[i] = (uint8_t)m[i];
    }
    return true;
}

static void mac_to_str(const uint8_t mac[6], char *out, size_t len)
{
    snprintf(out, len, "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static void config_save_cb(lv_event_t *e)
{
    (void)e;
    const char *ap_ssid_txt = lv_textarea_get_text(s_cfg_ap_ssid);
    const char *ap_pw = lv_textarea_get_text(s_cfg_ap_pw);
    const char *ap_ip_txt = lv_textarea_get_text(s_cfg_ap_ip);
    const char *host = lv_textarea_get_text(s_cfg_hostname);
    const char *dns = lv_textarea_get_text(s_cfg_dns);
    const char *ap_mac_txt = lv_textarea_get_text(s_cfg_ap_mac);

    const char *sta_ssid_txt = lv_textarea_get_text(s_cfg_sta_ssid);
    const char *sta_pw = lv_textarea_get_text(s_cfg_sta_pw);
    const char *ent_user = lv_textarea_get_text(s_cfg_ent_user);
    const char *ent_ident = lv_textarea_get_text(s_cfg_ent_ident);
    const char *sta_mac_txt = lv_textarea_get_text(s_cfg_sta_mac);

    const char *sta_ip = lv_textarea_get_text(s_cfg_sta_ip);
    const char *sta_mask = lv_textarea_get_text(s_cfg_sta_mask);
    const char *sta_gw = lv_textarea_get_text(s_cfg_sta_gw);

    bool ap_open = lv_obj_has_state(s_cfg_ap_open, LV_STATE_CHECKED);
    bool sta_open = lv_obj_has_state(s_cfg_sta_open, LV_STATE_CHECKED);

    if (ap_open) {
        ap_pw = "";
    }
    if (sta_open) {
        sta_pw = "";
    }
    if (strlen(ap_pw) > 0 && strlen(ap_pw) < 8) {
        lv_label_set_text(s_cfg_err, "AP password must be empty or at least 8 characters");
        return;
    }
    if (esp_ip4addr_aton(ap_ip_txt) == 0) {
        lv_label_set_text(s_cfg_err, "Invalid AP IP address");
        return;
    }
    if (dns[0] && esp_ip4addr_aton(dns) == 0) {
        lv_label_set_text(s_cfg_err, "Invalid DNS address");
        return;
    }
    if (strlen(sta_pw) > 0 && strlen(sta_pw) < 8) {
        lv_label_set_text(s_cfg_err, "Uplink password must be empty or at least 8 characters");
        return;
    }
    if (sta_ip[0] != '\0' &&
        (esp_ip4addr_aton(sta_ip) == 0 || esp_ip4addr_aton(sta_mask) == 0 ||
         esp_ip4addr_aton(sta_gw) == 0)) {
        lv_label_set_text(s_cfg_err, "Fill valid static IP, subnet mask and gateway");
        return;
    }

    uint8_t ap_mac[6], sta_mac[6];
    if (!parse_mac_str(ap_mac_txt, ap_mac)) {
        lv_label_set_text(s_cfg_err, "AP MAC must look like AA:BB:CC:DD:EE:FF");
        return;
    }
    if (!parse_mac_str(sta_mac_txt, sta_mac)) {
        lv_label_set_text(s_cfg_err, "Uplink MAC must look like AA:BB:CC:DD:EE:FF");
        return;
    }

    set_config_param_str("ap_ssid", ap_ssid_txt);
    set_config_param_str("ap_passwd", ap_pw);
    set_config_param_str("ap_ip", ap_ip_txt);
    set_config_param_str("hostname", host);
    set_config_param_str("ap_dns", dns);
    set_config_param_blob("ap_mac", ap_mac, sizeof(ap_mac));
    set_config_param_int("ap_authmode", (int32_t)lv_dropdown_get_selected(s_cfg_ap_auth));
    set_config_param_int("ap_nat", lv_obj_has_state(s_cfg_nat, LV_STATE_CHECKED) ? 1 : 0);
    set_config_param_int("ap_disabled", lv_obj_has_state(s_cfg_ap_enabled, LV_STATE_CHECKED) ? 0 : 1);
    set_config_param_int("ap_hidden", lv_obj_has_state(s_cfg_hidden, LV_STATE_CHECKED) ? 1 : 0);

    set_config_param_str("ssid", sta_ssid_txt);
    set_config_param_str("passwd", sta_pw);
    set_config_param_str("ent_username", ent_user);
    set_config_param_str("ent_identity", ent_ident);
    set_config_param_int("eap_method", (int32_t)lv_dropdown_get_selected(s_cfg_eap));
    set_config_param_int("ttls_phase2", (int32_t)lv_dropdown_get_selected(s_cfg_phase2));
    set_config_param_int("cert_bundle", lv_obj_has_state(s_cfg_cert, LV_STATE_CHECKED) ? 1 : 0);
    set_config_param_int("no_time_chk", lv_obj_has_state(s_cfg_notime, LV_STATE_CHECKED) ? 1 : 0);
    set_config_param_blob("sta_mac", sta_mac, sizeof(sta_mac));

    if (sta_ip[0] != '\0') {
        set_config_param_str("static_ip", sta_ip);
        set_config_param_str("subnet_mask", sta_mask);
        set_config_param_str("gateway_addr", sta_gw);
    } else {
        set_config_param_str("static_ip", "");
        set_config_param_str("subnet_mask", "");
        set_config_param_str("gateway_addr", "");
    }
    esp_restart();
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

static lv_obj_t *mk_dropdown(lv_obj_t *card, const char *label, const char *options,
                             int selected, int y)
{
    mk_label(card, label, &lv_font_montserrat_24, lv_color_hex(0x8a93a6), 10, y);
    lv_obj_t *dd = lv_dropdown_create(card);
    lv_dropdown_set_options(dd, options);
    lv_dropdown_set_selected(dd, selected);
    lv_obj_set_size(dd, 620, 64);
    lv_obj_set_pos(dd, 10, y + 32);
    lv_obj_set_style_text_font(dd, &lv_font_montserrat_24, 0);
    lv_obj_set_style_bg_color(dd, lv_color_hex(0x0f172a), 0);
    lv_obj_set_style_text_color(dd, lv_color_white(), 0);
    lv_obj_set_style_border_color(dd, lv_color_hex(0x334155), 0);
    lv_obj_set_style_border_width(dd, 1, 0);
    lv_obj_set_style_radius(dd, 12, 0);
    lv_obj_t *list = lv_dropdown_get_list(dd);
    if (list != NULL) {
        lv_obj_set_style_text_font(list, &lv_font_montserrat_24, 0);
        lv_obj_set_style_bg_color(list, lv_color_hex(0x1f2a44), 0);
        lv_obj_set_style_text_color(list, lv_color_white(), 0);
    }
    return dd;
}

static void build_config(void)
{
    s_cfg_err = NULL;
    char ap_ip_str[16] = "";
    if (my_ap_ip) {
        esp_ip4_addr_t a;
        a.addr = my_ap_ip;
        snprintf(ap_ip_str, sizeof(ap_ip_str), IPSTR, IP2STR(&a));
    }
    char ap_mac_str[18] = "", sta_mac_str[18] = "";
    uint8_t mac[6];
    if (esp_wifi_get_mac(WIFI_IF_AP, mac) == ESP_OK) {
        mac_to_str(mac, ap_mac_str, sizeof(ap_mac_str));
    }
    if (esp_wifi_get_mac(WIFI_IF_STA, mac) == ESP_OK) {
        mac_to_str(mac, sta_mac_str, sizeof(sta_mac_str));
    }

    /* --- Access Point (same fields and order as the web UI) --- */
    lv_obj_t *c1 = mk_card(s_content, 0, 1080);
    mk_label(c1, "Access Point Settings", &lv_font_montserrat_32, lv_color_hex(0x00d9ff), 10, 8);
    s_cfg_ap_ssid = mk_field(c1, "SSID", ap_ssid, false, 58);
    s_cfg_ap_pw = mk_field(c1, "Password", ap_passwd, true, 158);
    s_cfg_ap_ip = mk_field(c1, "AP IP Address", ap_ip_str, false, 258);
    s_cfg_hostname = mk_field(c1, "Hostname", hostname, false, 358);
    s_cfg_dns = mk_field(c1, "DNS Server", ap_dns, false, 458);
    s_cfg_ap_mac = mk_field(c1, "MAC Address", ap_mac_str, false, 558);
    s_cfg_ap_auth = mk_dropdown(c1, "Security",
                                "WPA2/WPA3\nWPA2 only\nWPA3 only",
                                ap_authmode > 2 ? 0 : ap_authmode, 658);
    add_switch_row(c1, "NAT (uncheck for routed mode)", ap_nat_enabled != 0, &s_cfg_nat, 760);
    add_switch_row(c1, "Enabled (AP interface active)", !ap_disabled, &s_cfg_ap_enabled, 830);
    add_switch_row(c1, "Open (no password)",
                   ap_passwd == NULL || ap_passwd[0] == '\0', &s_cfg_ap_open, 900);
    add_switch_row(c1, "Hidden SSID", ap_ssid_hidden != 0, &s_cfg_hidden, 970);

    /* --- Station / uplink --- */
    lv_obj_t *c2 = mk_card(s_content, 1100, 1080);
    mk_label(c2, "Station Settings (Uplink)", &lv_font_montserrat_32, lv_color_hex(0x00d9ff), 10, 8);
    s_cfg_sta_ssid = mk_field(c2, "SSID", ssid, false, 58);
    s_cfg_sta_pw = mk_field(c2, "Password", passwd, true, 158);
    add_switch_row(c2, "Open network (no password)",
                   passwd == NULL || passwd[0] == '\0', &s_cfg_sta_open, 258);
    mk_label(c2, "WPA2 Enterprise (optional)", &lv_font_montserrat_20,
             lv_color_hex(0x8a93a6), 10, 334);
    s_cfg_ent_user = mk_field(c2, "Username", ent_username, false, 370);
    s_cfg_ent_ident = mk_field(c2, "Identity", ent_identity, false, 470);
    s_cfg_eap = mk_dropdown(c2, "EAP Method", "Auto\nPEAP\nTTLS\nTLS",
                            eap_method > 3 ? 0 : (int)eap_method, 570);
    s_cfg_phase2 = mk_dropdown(c2, "TTLS Phase 2", "MSCHAPv2\nMSCHAP\nPAP\nCHAP",
                               ttls_phase2 > 3 ? 0 : (int)ttls_phase2, 672);
    add_switch_row(c2, "Use CA cert bundle", use_cert_bundle != 0, &s_cfg_cert, 772);
    add_switch_row(c2, "Skip cert time check", disable_time_check != 0, &s_cfg_notime, 842);
    s_cfg_sta_mac = mk_field(c2, "MAC Address", sta_mac_str, false, 912);

    /* --- Static IP --- */
    lv_obj_t *c3 = mk_card(s_content, 2200, 480);
    mk_label(c3, "Static IP Settings", &lv_font_montserrat_32, lv_color_hex(0x00d9ff), 10, 8);
    s_cfg_sta_ip = mk_field(c3, "Static IP", static_ip, false, 58);
    s_cfg_sta_mask = mk_field(c3, "Subnet Mask", subnet_mask, false, 158);
    s_cfg_sta_gw = mk_field(c3, "Gateway", gateway_addr, false, 258);
    lv_obj_t *sihint = mk_label(c3, "Leave empty for DHCP.", &lv_font_montserrat_20,
                                lv_color_hex(0x8a93a6), 10, 358);
    lv_obj_set_width(sihint, 640);

    lv_obj_t *save_btn = lv_button_create(s_content);
    lv_obj_set_size(save_btn, 680, 90);
    lv_obj_set_pos(save_btn, 0, 2700);
    lv_obj_set_style_bg_color(save_btn, lv_color_hex(0x166534), 0);
    lv_obj_set_style_radius(save_btn, 20, 0);
    lv_obj_add_event_cb(save_btn, config_save_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *sv = lv_label_create(save_btn);
    lv_label_set_text(sv, "Save & Reboot");
    lv_obj_set_style_text_font(sv, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(sv, lv_color_white(), 0);
    lv_obj_center(sv);

    s_cfg_err = mk_label(s_content, "", &lv_font_montserrat_20, lv_color_hex(0xff5252), 0, 2800);
    lv_obj_set_width(s_cfg_err, 680);
    lv_obj_set_style_text_align(s_cfg_err, LV_TEXT_ALIGN_CENTER, 0);

    /* --- Device --- */
    lv_obj_t *cdev = mk_card(s_content, 2870, 300);
    mk_label(cdev, "Device", &lv_font_montserrat_32, lv_color_hex(0x00d9ff), 10, 8);
    lv_obj_t *rb = lv_button_create(cdev);
    lv_obj_set_size(rb, 320, 80);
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
    lv_obj_set_size(fbtn, 320, 80);
    lv_obj_set_pos(fbtn, 350, 70);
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
    strlcpy(s_scan_ssid, ssid_txt, sizeof(s_scan_ssid));
    s_scan_ssid_set = true;
    page_refresh(PAGE_SETUP);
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


/* ---------- Mappings ---------- */
static uint8_t s_map_mac[6];
static uint32_t s_map_ip;
static uint16_t s_map_port;
static uint8_t s_map_proto;

static void map_mac_str(const uint8_t *mac, char *buf, size_t len)
{
    snprintf(buf, len, "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static void map_ip_str(uint32_t ip, char *buf, size_t len)
{
    if (ip == 0) {
        strlcpy(buf, "N/A", len);
        return;
    }
    esp_ip4_addr_t a;
    a.addr = ip;
    snprintf(buf, len, IPSTR, IP2STR(&a));
}

static bool map_parse_mac(const char *txt, uint8_t mac[6])
{
    unsigned int v[6];
    if (sscanf(txt, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        if (v[i] > 0xFF) return false;
        mac[i] = (uint8_t)v[i];
    }
    return true;
}

static void map_add_dhcp_name_cb(const char *text, void *user)
{
    (void)user;
    add_dhcp_reservation(s_map_mac, s_map_ip, text);
    page_refresh(PAGE_MAPPINGS);
}

static void map_add_dhcp_ip_cb(const char *text, void *user)
{
    (void)user;
    uint32_t ip = esp_ip4addr_aton(text);
    if (ip == 0) {
        page_refresh(PAGE_MAPPINGS);
        return;
    }
    s_map_ip = ip;
    open_keyboard("Name (optional)", "", false, map_add_dhcp_name_cb, NULL);
}

static void map_add_dhcp_mac_cb(const char *text, void *user)
{
    (void)user;
    if (!map_parse_mac(text, s_map_mac)) {
        page_refresh(PAGE_MAPPINGS);
        return;
    }
    open_keyboard("IP address", "", false, map_add_dhcp_ip_cb, NULL);
}

static void map_add_dhcp_cb(lv_event_t *e)
{
    (void)e;
    open_keyboard("MAC address", "", false, map_add_dhcp_mac_cb, NULL);
}

static void map_add_intport_cb(const char *text, void *user)
{
    (void)user;
    int port = atoi(text);
    if (port < 1 || port > 65535) {
        page_refresh(PAGE_MAPPINGS);
        return;
    }
    add_portmap(s_map_proto, s_map_port, s_map_ip, (uint16_t)port, 0);
    page_refresh(PAGE_MAPPINGS);
}

static void map_add_intip_cb(const char *text, void *user)
{
    (void)user;
    uint32_t ip = esp_ip4addr_aton(text);
    if (ip == 0) {
        page_refresh(PAGE_MAPPINGS);
        return;
    }
    s_map_ip = ip;
    open_keyboard("Internal port", "", false, map_add_intport_cb, NULL);
}

static void map_add_port_cb(const char *text, void *user)
{
    (void)user;
    int port = atoi(text);
    if (port < 1 || port > 65535) {
        page_refresh(PAGE_MAPPINGS);
        return;
    }
    s_map_port = (uint16_t)port;
    open_keyboard("Internal IP", "", false, map_add_intip_cb, NULL);
}

static void map_add_tcp_cb(lv_event_t *e)
{
    (void)e;
    s_map_proto = PROTO_TCP;
    open_keyboard("External port", "", false, map_add_port_cb, NULL);
}

static void map_add_udp_cb(lv_event_t *e)
{
    (void)e;
    s_map_proto = PROTO_UDP;
    open_keyboard("External port", "", false, map_add_port_cb, NULL);
}

static void map_del_dhcp_cb(lv_event_t *e)
{
    int i = (int)(uintptr_t)lv_event_get_user_data(e);
    if (i >= 0 && i < MAX_DHCP_RESERVATIONS && dhcp_reservations[i].valid) {
        del_dhcp_reservation(dhcp_reservations[i].mac);
    }
    page_refresh(PAGE_MAPPINGS);
}

static void map_del_port_cb(lv_event_t *e)
{
    int i = (int)(uintptr_t)lv_event_get_user_data(e);
    if (i >= 0 && i < IP_PORTMAP_MAX && portmap_tab[i].valid) {
        del_portmap(portmap_tab[i].proto, portmap_tab[i].mport);
    }
    page_refresh(PAGE_MAPPINGS);
}

static lv_obj_t *map_del_btn(lv_obj_t *parent, int y, lv_event_cb_t cb, int idx)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, 80, 50);
    lv_obj_set_pos(b, 550, y);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x7f1d1d), 0);
    lv_obj_set_style_radius(b, 10, 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, (void *)(uintptr_t)idx);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, "DEL");
    lv_obj_set_style_text_font(l, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_obj_center(l);
    return b;
}

static void build_mappings(void)
{
    get_dhcp_reservations();
    get_portmap_tab();

    connected_client_t clients[AP_MAX_CONNECTIONS];
    int cn = get_connected_clients(clients, AP_MAX_CONNECTIONS);

    int y = 0;
    int h1 = 90 + (cn > 0 ? cn : 1) * 64 + 20;
    lv_obj_t *c1 = mk_card(s_content, y, h1);
    mk_label(c1, "Connected clients", &lv_font_montserrat_32, lv_color_hex(0x00d9ff), 10, 8);
    if (cn == 0) {
        mk_label(c1, "No clients connected", &lv_font_montserrat_24, lv_color_hex(0x8a93a6), 10, 60);
    } else {
        char mac[20], ip[20];
        for (int i = 0; i < cn; i++) {
            map_mac_str(clients[i].mac, mac, sizeof(mac));
            map_ip_str(clients[i].has_ip ? clients[i].ip : 0, ip, sizeof(ip));
            char line[96];
            snprintf(line, sizeof(line), "%s  %s  %s", mac, ip, clients[i].name);
            mk_label(c1, line, &lv_font_montserrat_20, lv_color_white(), 10, 58 + i * 64);
        }
    }
    y += h1 + 16;

    int dc = 0;
    for (int i = 0; i < MAX_DHCP_RESERVATIONS; i++) {
        if (dhcp_reservations[i].valid) dc++;
    }
    int h2 = 90 + (dc > 0 ? dc : 1) * 64 + 100;
    lv_obj_t *c2 = mk_card(s_content, y, h2);
    mk_label(c2, "DHCP reservations", &lv_font_montserrat_32, lv_color_hex(0x00d9ff), 10, 8);
    if (dc == 0) {
        mk_label(c2, "No reservations", &lv_font_montserrat_24, lv_color_hex(0x8a93a6), 10, 60);
    } else {
        int row = 0;
        for (int i = 0; i < MAX_DHCP_RESERVATIONS; i++) {
            if (!dhcp_reservations[i].valid) continue;
            char mac[20], ip[20];
            map_mac_str(dhcp_reservations[i].mac, mac, sizeof(mac));
            map_ip_str(dhcp_reservations[i].ip, ip, sizeof(ip));
            char line[96];
            snprintf(line, sizeof(line), "%s  %s  %s", mac, ip, dhcp_reservations[i].name);
            mk_label(c2, line, &lv_font_montserrat_20, lv_color_white(), 10, 58 + row * 64);
            map_del_btn(c2, 58 + row * 64, map_del_dhcp_cb, i);
            row++;
        }
    }
    lv_obj_t *add_dhcp = lv_button_create(c2);
    lv_obj_set_size(add_dhcp, 300, 70);
    lv_obj_set_pos(add_dhcp, 10, 60 + (dc > 0 ? dc : 1) * 64);
    lv_obj_set_style_bg_color(add_dhcp, lv_color_hex(0x166534), 0);
    lv_obj_set_style_radius(add_dhcp, 14, 0);
    lv_obj_add_event_cb(add_dhcp, map_add_dhcp_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *al = lv_label_create(add_dhcp);
    lv_label_set_text(al, "Add reservation");
    lv_obj_set_style_text_font(al, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(al, lv_color_white(), 0);
    lv_obj_center(al);
    y += h2 + 16;

    int pc = 0;
    for (int i = 0; i < IP_PORTMAP_MAX; i++) {
        if (portmap_tab[i].valid) pc++;
    }
    int h3 = 90 + (pc > 0 ? pc : 1) * 64 + 170;
    lv_obj_t *c3 = mk_card(s_content, y, h3);
    mk_label(c3, "Port forwarding", &lv_font_montserrat_32, lv_color_hex(0x00d9ff), 10, 8);
    if (pc == 0) {
        mk_label(c3, "No port forwards", &lv_font_montserrat_24, lv_color_hex(0x8a93a6), 10, 60);
    } else {
        int row = 0;
        for (int i = 0; i < IP_PORTMAP_MAX; i++) {
            if (!portmap_tab[i].valid) continue;
            char ip[20], line[96];
            map_ip_str(portmap_tab[i].daddr, ip, sizeof(ip));
            snprintf(line, sizeof(line), "%s  %u -> %s:%u  %s",
                     portmap_tab[i].proto == PROTO_TCP ? "TCP" : "UDP",
                     portmap_tab[i].mport, ip, portmap_tab[i].dport,
                     portmap_tab[i].iface ? "VPN" : "STA");
            mk_label(c3, line, &lv_font_montserrat_20, lv_color_white(), 10, 58 + row * 64);
            map_del_btn(c3, 58 + row * 64, map_del_port_cb, i);
            row++;
        }
    }
    int by = 60 + (pc > 0 ? pc : 1) * 64;
    lv_obj_t *at = lv_button_create(c3);
    lv_obj_set_size(at, 300, 70);
    lv_obj_set_pos(at, 10, by);
    lv_obj_set_style_bg_color(at, lv_color_hex(0x0f3460), 0);
    lv_obj_set_style_radius(at, 14, 0);
    lv_obj_add_event_cb(at, map_add_tcp_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *atl = lv_label_create(at);
    lv_label_set_text(atl, "Add TCP forward");
    lv_obj_set_style_text_font(atl, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(atl, lv_color_white(), 0);
    lv_obj_center(atl);

    lv_obj_t *au = lv_button_create(c3);
    lv_obj_set_size(au, 300, 70);
    lv_obj_set_pos(au, 330, by);
    lv_obj_set_style_bg_color(au, lv_color_hex(0x0f3460), 0);
    lv_obj_set_style_radius(au, 14, 0);
    lv_obj_add_event_cb(au, map_add_udp_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *aul = lv_label_create(au);
    lv_label_set_text(aul, "Add UDP forward");
    lv_obj_set_style_text_font(aul, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(aul, lv_color_white(), 0);
    lv_obj_center(aul);
}


/* ---------- Firewall (ACL) ---------- */
typedef struct {
    acl_entry_t e;
    int idx;
} acl_snap_t;

static uint8_t s_acl_list;
static uint8_t s_acl_action;
static uint32_t s_acl_src, s_acl_smask, s_acl_dst, s_acl_dmask;
static uint8_t s_acl_proto;
static uint16_t s_acl_dport;

static int acl_snapshot(uint8_t list, acl_snap_t *out, int max)
{
    int n = 0;
    acl_lock();
    acl_entry_t *rules = acl_get_rules(list);
    if (rules) {
        for (int i = 0; i < MAX_ACL_ENTRIES && n < max; i++) {
            if (rules[i].valid) {
                out[n].e = rules[i];
                out[n].idx = i;
                n++;
            }
        }
    }
    acl_unlock();
    return n;
}

static void acl_add_port_cb(const char *text, void *user)
{
    (void)user;
    int port = atoi(text);
    if (port < 0 || port > 65535) {
        page_refresh(PAGE_FIREWALL);
        return;
    }
    s_acl_dport = (uint16_t)port;
    acl_add(s_acl_list, s_acl_src, s_acl_smask, s_acl_dst, s_acl_dmask,
            s_acl_proto, 0, s_acl_dport, s_acl_action);
    save_acl_rules();
    page_refresh(PAGE_FIREWALL);
}

static void acl_add_proto_cb(const char *text, void *user)
{
    (void)user;
    if (strcasecmp(text, "tcp") == 0) s_acl_proto = PROTO_TCP;
    else if (strcasecmp(text, "udp") == 0) s_acl_proto = PROTO_UDP;
    else if (strcasecmp(text, "icmp") == 0) s_acl_proto = 1;
    else if (strcasecmp(text, "any") == 0) s_acl_proto = 0;
    else {
        page_refresh(PAGE_FIREWALL);
        return;
    }
    open_keyboard("Destination port (0=any)", "0", false, acl_add_port_cb, NULL);
}

static void acl_add_dst_cb(const char *text, void *user)
{
    (void)user;
    if (!acl_parse_ip(text, &s_acl_dst, &s_acl_dmask)) {
        page_refresh(PAGE_FIREWALL);
        return;
    }
    open_keyboard("Protocol (tcp/udp/icmp/any)", "tcp", false, acl_add_proto_cb, NULL);
}

static void acl_add_src_cb(const char *text, void *user)
{
    (void)user;
    if (!acl_parse_ip(text, &s_acl_src, &s_acl_smask)) {
        page_refresh(PAGE_FIREWALL);
        return;
    }
    open_keyboard("Destination IP or CIDR", "any", false, acl_add_dst_cb, NULL);
}

static void acl_add_start(uint8_t list, uint8_t action)
{
    s_acl_list = list;
    s_acl_action = action;
    open_keyboard("Source IP or CIDR", "any", false, acl_add_src_cb, NULL);
}

static void acl_add_allow_cb(lv_event_t *e)
{
    acl_add_start((uint8_t)(uintptr_t)lv_event_get_user_data(e), ACL_ALLOW);
}

static void acl_add_deny_cb(lv_event_t *e)
{
    acl_add_start((uint8_t)(uintptr_t)lv_event_get_user_data(e), ACL_DENY);
}

static void acl_del_cb(lv_event_t *e)
{
    uintptr_t v = (uintptr_t)lv_event_get_user_data(e);
    uint8_t list = (uint8_t)(v >> 8);
    uint8_t idx = (uint8_t)(v & 0xFF);
    acl_delete(list, idx);
    save_acl_rules();
    page_refresh(PAGE_FIREWALL);
}

static void acl_add_buttons(lv_obj_t *card, uint8_t list, int y)
{
    lv_obj_t *a = lv_button_create(card);
    lv_obj_set_size(a, 300, 70);
    lv_obj_set_pos(a, 10, y);
    lv_obj_set_style_bg_color(a, lv_color_hex(0x166534), 0);
    lv_obj_set_style_radius(a, 14, 0);
    lv_obj_add_event_cb(a, acl_add_allow_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)list);
    lv_obj_t *al = lv_label_create(a);
    lv_label_set_text(al, "Allow rule");
    lv_obj_set_style_text_font(al, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(al, lv_color_white(), 0);
    lv_obj_center(al);

    lv_obj_t *d = lv_button_create(card);
    lv_obj_set_size(d, 300, 70);
    lv_obj_set_pos(d, 330, y);
    lv_obj_set_style_bg_color(d, lv_color_hex(0x7f1d1d), 0);
    lv_obj_set_style_radius(d, 14, 0);
    lv_obj_add_event_cb(d, acl_add_deny_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)list);
    lv_obj_t *dl = lv_label_create(d);
    lv_label_set_text(dl, "Deny rule");
    lv_obj_set_style_text_font(dl, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(dl, lv_color_white(), 0);
    lv_obj_center(dl);
}

static void build_firewall(void)
{
    int y = 0;
    for (uint8_t list = 0; list < MAX_ACL_LISTS; list++) {
        acl_snap_t snaps[MAX_ACL_ENTRIES];
        int n = acl_snapshot(list, snaps, MAX_ACL_ENTRIES);
        int h = 90 + (n > 0 ? n : 1) * 64 + 100;
        lv_obj_t *card = mk_card(s_content, y, h);
        char title[64];
        snprintf(title, sizeof(title), "%s (%d)", acl_get_name(list), n);
        mk_label(card, title, &lv_font_montserrat_32, lv_color_hex(0x00d9ff), 10, 8);

        if (n == 0) {
            mk_label(card, "No rules", &lv_font_montserrat_24, lv_color_hex(0x8a93a6), 10, 58);
        } else {
            for (int i = 0; i < n; i++) {
                char src[32], dst[32], line[128];
                acl_format_ip(snaps[i].e.src, snaps[i].e.s_mask, src, sizeof(src));
                acl_format_ip(snaps[i].e.dest, snaps[i].e.d_mask, dst, sizeof(dst));
                const char *proto = snaps[i].e.proto == PROTO_TCP ? "TCP" :
                                    snaps[i].e.proto == PROTO_UDP ? "UDP" :
                                    snaps[i].e.proto == 1 ? "ICMP" : "ANY";
                const char *act = (snaps[i].e.allow & ACL_MONITOR) ? "MON" :
                                  (snaps[i].e.allow & ACL_ALLOW) ? "ALLOW" : "DENY";
                snprintf(line, sizeof(line), "%s %s -> %s  %s", proto, src, dst, act);
                mk_label(card, line, &lv_font_montserrat_20, lv_color_white(), 10, 58 + i * 64);

                lv_obj_t *del = lv_button_create(card);
                lv_obj_set_size(del, 80, 50);
                lv_obj_set_pos(del, 550, 58 + i * 64);
                lv_obj_set_style_bg_color(del, lv_color_hex(0x7f1d1d), 0);
                lv_obj_set_style_radius(del, 10, 0);
                lv_obj_add_event_cb(del, acl_del_cb, LV_EVENT_CLICKED,
                                    (void *)(uintptr_t)(((uintptr_t)list << 8) | snaps[i].idx));
                lv_obj_t *dl = lv_label_create(del);
                lv_label_set_text(dl, "DEL");
                lv_obj_set_style_text_font(dl, &lv_font_montserrat_20, 0);
                lv_obj_set_style_text_color(dl, lv_color_white(), 0);
                lv_obj_center(dl);
            }
        }

        acl_add_buttons(card, list, 90 + (n > 0 ? n : 1) * 64);
        y += h + 16;
    }
}


/* ---------- VPN ---------- */
static lv_obj_t *s_vpn_err;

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

static void vpn_row(lv_obj_t *card, const char *label, const char *value, int y)
{
    mk_label(card, label, &lv_font_montserrat_24, lv_color_hex(0x8a93a6), 10, y);
    lv_obj_t *v = mk_label(card, value, &lv_font_montserrat_24, lv_color_white(), 240, y);
    lv_obj_set_width(v, 400);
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

static void build_vpn(void)
{
    s_vpn_err = NULL;

    lv_obj_t *card = mk_card(s_content, 0, 420);
    mk_label(card, "WireGuard VPN", &lv_font_montserrat_32, lv_color_hex(0x00d9ff), 10, 8);

    char buf[160];
    vpn_row(card, "Enabled", vpn_enabled ? "Yes" : "No", 60);

    const char *state;
    if (!vpn_enabled) state = "Off";
    else if (vpn_is_connected()) state = "Connected";
    else if (vpn_connected) state = "Handshake pending";
    else state = "Disconnected";
    vpn_row(card, "State", state, 124);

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
static lv_obj_t *s_vm_priv, *s_vm_addr, *s_vm_dns, *s_vm_mtu;
static lv_obj_t *s_vm_pub, *s_vm_psk, *s_vm_endpoint, *s_vm_allowed, *s_vm_ka;
static lv_obj_t *s_vm_err;

static void vpn_manual_save_cb(lv_event_t *e)
{
    (void)e;

    char addr[80];
    const char *a = lv_textarea_get_text(s_vm_addr);
    if (strchr(a, '/') != NULL) {
        strlcpy(addr, a, sizeof(addr));
    } else {
        snprintf(addr, sizeof(addr), "%s/32", a);
    }

    char endpoint[96];
    const char *ep = lv_textarea_get_text(s_vm_endpoint);
    if (strchr(ep, ':') != NULL) {
        strlcpy(endpoint, ep, sizeof(endpoint));
    } else {
        snprintf(endpoint, sizeof(endpoint), "%s:%ld", ep, (long)vpn_port);
    }

    char cfg[1024];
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
        lv_textarea_get_text(s_vm_allowed),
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
    set_config_param_int("vpn_enabled", 1);
    tab5_vpn_apply_async();
}

static void build_vpn_manual(void)
{
    s_vm_err = NULL;

    char addr[64], mtu[16], endpoint[80], allowed[64], ka[16];
    const char *a = (vpn_address && vpn_address[0]) ? vpn_address : "";
    if (strchr(a, '/') != NULL) strlcpy(addr, a, sizeof(addr));
    else snprintf(addr, sizeof(addr), "%s/32", a);
    snprintf(mtu, sizeof(mtu), "%ld", (long)vpn_mtu);
    if (vpn_endpoint && vpn_endpoint[0]) {
        if (strchr(vpn_endpoint, ':') != NULL) strlcpy(endpoint, vpn_endpoint, sizeof(endpoint));
        else snprintf(endpoint, sizeof(endpoint), "%s:%ld", vpn_endpoint, (long)vpn_port);
    } else {
        endpoint[0] = '\0';
    }
    strlcpy(allowed, vpn_route_all ? "0.0.0.0/0" : "", sizeof(allowed));
    snprintf(ka, sizeof(ka), "%ld", (long)vpn_keepalive);

    lv_obj_t *c1 = mk_card(s_content, 0, 490);
    mk_label(c1, "Interface", &lv_font_montserrat_32, lv_color_hex(0x00d9ff), 10, 8);
    s_vm_priv = mk_field(c1, "Private key", vpn_private_key, true, 50);
    s_vm_addr = mk_field(c1, "Address (IP/prefix)", addr, false, 150);
    s_vm_dns = mk_field(c1, "DNS (optional)", vpn_dns, false, 250);
    s_vm_mtu = mk_field(c1, "MTU", mtu, false, 350);

    lv_obj_t *c2 = mk_card(s_content, 510, 590);
    mk_label(c2, "Peer", &lv_font_montserrat_32, lv_color_hex(0x00d9ff), 10, 8);
    s_vm_pub = mk_field(c2, "Public key", vpn_public_key, false, 50);
    s_vm_psk = mk_field(c2, "Preshared key (optional)", vpn_preshared_key, true, 150);
    s_vm_endpoint = mk_field(c2, "Endpoint (host:port)", endpoint, false, 250);
    s_vm_allowed = mk_field(c2, "Allowed IPs", allowed, false, 350);
    s_vm_ka = mk_field(c2, "Persistent keepalive", ka, false, 450);

    lv_obj_t *save = lv_button_create(s_content);
    lv_obj_set_size(save, 680, 90);
    lv_obj_set_pos(save, 0, 1120);
    lv_obj_set_style_bg_color(save, lv_color_hex(0x166534), 0);
    lv_obj_set_style_radius(save, 20, 0);
    lv_obj_add_event_cb(save, vpn_manual_save_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *sl = lv_label_create(save);
    lv_label_set_text(sl, "Save VPN config");
    lv_obj_set_style_text_font(sl, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(sl, lv_color_white(), 0);
    lv_obj_center(sl);

    s_vm_err = mk_label(s_content, "", &lv_font_montserrat_20, lv_color_hex(0xff5252), 0, 1220);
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
    s_setup_err = NULL;
    s_ap_ssid_ta = s_ap_pw_ta = s_sta_ssid_ta = s_sta_pw_ta = NULL;
    s_scan_list = NULL;
    s_cfg_err = NULL;
    s_cfg_ap_ssid = s_cfg_ap_pw = s_cfg_ap_ip = s_cfg_hostname = s_cfg_dns = NULL;
    s_cfg_hidden = s_cfg_nat = s_cfg_ap_enabled = NULL;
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
        } else if (page == PAGE_CONFIG) {
            build_config();
        } else if (page == PAGE_MAPPINGS) {
            build_mappings();
        } else if (page == PAGE_FIREWALL) {
            build_firewall();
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
    bsp_set_wifi_power_enable(true);
    bsp_reset_tp();

    s_disp = bsp_display_start();
    if (s_disp == NULL) {
        ESP_LOGE(TAG, "display init failed");
        return;
    }
    bsp_display_backlight_on();
    ESP_LOGI(TAG, "display ready: %dx%d", BSP_LCD_H_RES, BSP_LCD_V_RES);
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
    lv_obj_t *il = lv_label_create(s_icon);
    lv_label_set_text(il, LV_SYMBOL_WIFI);
    lv_obj_set_style_text_font(il, &lv_font_montserrat_32, 0);
    lv_obj_set_style_text_color(il, lv_color_white(), 0);
    lv_obj_center(il);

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

    bsp_display_unlock();
}

#else

void tab5_ui_init(void) {}
void tab5_ui_start(void) {}

#endif
