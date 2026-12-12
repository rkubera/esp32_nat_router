/* M5Stack Tab5 UI: portrait 720x1280 router shell.
 *
 * SPDX-License-Identifier: MIT
 */
#include "sdkconfig.h"
#include "tab5_ui.h"

#if CONFIG_IDF_TARGET_ESP32P4

#include <stdio.h>
#include <string.h>
#include "bsp/m5stack_tab5.h"
#include "bsp/display.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "lvgl.h"
#include "router_globals.h"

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
} ui_page_t;

static ui_page_t s_page = PAGE_INDEX;
static lv_obj_t *s_content;
static lv_obj_t *s_title;
static lv_obj_t *s_back;
static lv_obj_t *s_title_row;
static lv_obj_t *s_icon;

/* Live Index values */
static lv_obj_t *v_ap_ssid, *v_ap_ip, *v_clients, *v_uplink;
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
    v_ap_ssid = v_ap_ip = v_clients = v_uplink = NULL;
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
        "AP SSID", "AP IP", "AP Clients", "Uplink",
        "STA IP", "VPN", "Bytes up/down", "Uptime",
    };
    lv_obj_t **vals[] = {
        &v_ap_ssid, &v_ap_ip, &v_clients, &v_uplink,
        &v_sta_ip, &v_vpn, &v_bytes, &v_uptime,
    };

    for (int i = 0; i < 8; i++) {
        int y = 6 + i * 68;
        mk_label(card, labels[i], &lv_font_montserrat_24, lv_color_hex(0x8a93a6), 8, y);
        *vals[i] = mk_label(card, "-", &lv_font_montserrat_24, lv_color_hex(0xffffff), 250, y);
    }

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

static void page_refresh(ui_page_t page)
{
    lv_obj_clean(s_content);
    clear_index_ptrs();
    s_page = page;
    lv_label_set_text(s_title, page_title(page));
    if (page == PAGE_INDEX) {
        lv_obj_add_flag(s_back, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(s_icon, LV_OBJ_FLAG_HIDDEN);
        build_index();
    } else {
        lv_obj_clear_flag(s_back, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_icon, LV_OBJ_FLAG_HIDDEN);
        build_placeholder(page);
    }
    lv_obj_update_layout(s_title_row);
    lv_obj_align(s_title_row, LV_ALIGN_LEFT_MID, 100, 0);
}

static void back_cb(lv_event_t *e)
{
    (void)e;
    page_refresh(PAGE_INDEX);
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
    s_title_row = lv_obj_create(bar);
    lv_obj_set_size(s_title_row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(s_title_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_title_row, 0, 0);
    lv_obj_set_style_pad_all(s_title_row, 0, 0);
    lv_obj_set_style_pad_column(s_title_row, 10, 0);
    lv_obj_set_flex_flow(s_title_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_title_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_align(s_title_row, LV_ALIGN_LEFT_MID, 100, 0);

    s_icon = mk_label(s_title_row, LV_SYMBOL_WIFI, &lv_font_montserrat_32,
                      lv_color_hex(0x00d9ff), 0, 0);
    s_title = mk_label(s_title_row, "ESP32 NAT Router", &lv_font_montserrat_28,
                       lv_color_hex(0x00d9ff), 0, 0);

    s_content = lv_obj_create(scr);
    lv_obj_set_size(s_content, 720, 1140);
    lv_obj_set_pos(s_content, 0, 120);
    lv_obj_set_style_bg_opa(s_content, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_content, 0, 0);
    lv_obj_set_style_pad_all(s_content, 20, 0);
    lv_obj_set_scrollbar_mode(s_content, LV_SCROLLBAR_MODE_AUTO);

    page_refresh(PAGE_INDEX);
    lv_timer_create(index_refresh_cb, 1000, NULL);

    bsp_display_unlock();
}

#else

void tab5_ui_init(void) {}
void tab5_ui_start(void) {}

#endif
