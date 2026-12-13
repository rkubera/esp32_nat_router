/* Battery gauge for the M5Stack Tab5.
 *
 * The Tab5 carries an INA226 (I2C 0x41) on the battery rail with a 5 mOhm
 * shunt: bus voltage = pack voltage and a positive current means the pack
 * is discharging. USB-C presence comes from the PI4IOE2 expender (bit 6),
 * exposed by the BSP as bsp_usb_c_detect().
 *
 * The pack chemistry is selected at build time (menuconfig -> Tab5 battery):
 *   - standard NP-F550 (2S Li-ion): M5 documents 8.23 V full, 6.0 V shutdown;
 *   - 2S LiPo: 4.20 V/cell full (8.40 V), 3.20 V/cell empty (6.40 V).
 * There is no coulomb counter, so the percentage is a linear estimate
 * between those two endpoints.
 */
#include "sdkconfig.h"
#include "tab5_power.h"

#if CONFIG_TAB5_BATTERY_LIPO_2S
#define BAT_TYPE_NAME   "2S LiPo"
#define BAT_FULL_V      8.40f
#define BAT_EMPTY_V     6.40f
#else
#define BAT_TYPE_NAME   "standard NP-F550"
#define BAT_FULL_V      8.23f
#define BAT_EMPTY_V     6.00f
#endif

#if CONFIG_IDF_TARGET_ESP32P4

#include <string.h>
#include "bsp/m5stack_tab5.h"
#include "driver/i2c_master.h"
#include "esp_log.h"

#define INA226_ADDR        0x41
#define INA226_REG_CONFIG     0x00
#define INA226_REG_BUS_V     0x02
#define INA226_REG_CURRENT   0x04
#define INA226_REG_CALIB     0x05

/* 16 averages, 1.1 ms bus+shunt conversion, continuous mode. */
#define INA226_CONFIG_VAL    ((4u << 9) | (4u << 6) | (4u << 3) | 7u)
/* Calibration for 5 mOhm shunt, 8.192 A expected (0.3 mA per LSB). */
#define INA226_CALIB_VAL     3413u

static const char *TAG = "tab5_power";
static i2c_master_dev_handle_t s_ina;
static int s_soc = -1;    /* last state of charge measured on battery */
static int s_idle_ticks = 0; /* USB present but no charge current */
static bool s_usb_present = false; /* latched USB presence */
static bool s_usb_known = false;
static int s_discharge_ticks = 0;

static bool ina_write16(uint8_t reg, uint16_t val)
{
    uint8_t buf[3] = {reg, (uint8_t)(val >> 8), (uint8_t)(val & 0xFF)};
    return s_ina != NULL &&
           i2c_master_transmit(s_ina, buf, sizeof(buf), 50) == ESP_OK;
}

static bool ina_read16(uint8_t reg, uint16_t *out)
{
    uint8_t buf[2] = {0};
    if (s_ina == NULL ||
        i2c_master_transmit_receive(s_ina, &reg, 1, buf, 2, 50) != ESP_OK) {
        return false;
    }
    *out = ((uint16_t)buf[0] << 8) | buf[1];
    return true;
}

void tab5_power_init(void)
{
    if (s_ina != NULL) {
        return;
    }
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (bus == NULL) {
        ESP_LOGW(TAG, "I2C bus not ready");
        return;
    }
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = INA226_ADDR,
        .scl_speed_hz = 400000,
    };
    if (i2c_master_bus_add_device(bus, &cfg, &s_ina) != ESP_OK) {
        ESP_LOGW(TAG, "INA226 not found at 0x%02x", INA226_ADDR);
        s_ina = NULL;
        return;
    }
    ina_write16(INA226_REG_CONFIG, INA226_CONFIG_VAL);
    ina_write16(INA226_REG_CALIB, INA226_CALIB_VAL);
    /* The BSP leaves CHG_EN low; enable the charger so a connected USB-C
     * supply actually charges the pack (and reports its status). */
    bsp_set_charge_en(true);
    ESP_LOGI(TAG, "INA226 ready, battery: %s (%.2f..%.2f V)",
             BAT_TYPE_NAME, BAT_EMPTY_V, BAT_FULL_V);
}

static int soc_from_voltage(float v)
{
    float pct = (v - BAT_EMPTY_V) / (BAT_FULL_V - BAT_EMPTY_V) * 100.0f;
    if (pct < 0.0f) pct = 0.0f;
    if (pct > 100.0f) pct = 100.0f;
    return (int)(pct + 0.5f);
}

void tab5_power_read(tab5_power_state_t *st)
{
    memset(st, 0, sizeof(*st));
    if (s_ina == NULL) {
        return;
    }
    uint16_t bus_raw = 0, cur_raw = 0;
    if (!ina_read16(INA226_REG_BUS_V, &bus_raw)) {
        return;
    }
    ina_read16(INA226_REG_CURRENT, &cur_raw);

    st->voltage = (float)bus_raw * 0.00125f;
    st->current = (float)(int16_t)cur_raw * 0.0003f;

    /* USB presence must not depend on charge current alone: when the pack
     * reaches 100% the charger stops and PI4IOE2 bit 6 can drop, which used
     * to look like "on battery" and armed the 10-minute auto power-off.
     * Latch USB on detection/charging and clear it only on a clear
     * discharge current (the board is actually running from the pack). */
    bool detect = bsp_usb_c_detect();
    bool charging_now = st->current < -0.02f;
    bool discharging_now = st->current > 0.10f;
    if (!s_usb_known) {
        /* First sample: only a real discharge proves we are on battery. */
        s_usb_present = detect || !discharging_now;
        s_usb_known = true;
        s_discharge_ticks = 0;
    } else if (detect || charging_now) {
        s_usb_present = true;
        s_discharge_ticks = 0;
    } else if (discharging_now) {
        /* Clear the latch only after a sustained discharge: at 100% the
         * charger may stop and the rail can look idle for a moment. */
        if (++s_discharge_ticks >= 5) {
            s_usb_present = false;
        }
    } else {
        s_discharge_ticks = 0;
    }
    st->usb = s_usb_present;

    /* While charging the charger holds the rail above the pack's resting
     * voltage, so deriving the SoC from it would make the gauge jump when
     * USB is plugged in. Keep the last on-battery value while current flows
     * into the pack; once the charge current stops (USB still present) the
     * pack is full, so latch 100%. */
    bool charging = charging_now;
    bool external = st->usb || charging;
    if (external) {
        if (charging) {
            if (s_soc < 0) {
                s_soc = soc_from_voltage(st->voltage - 0.35f);
            }
            s_idle_ticks = 0;
        } else if (++s_idle_ticks >= 5) {
            s_soc = 100;   /* charger finished: USB present, no current */
        }
    } else {
        s_idle_ticks = 0;
        s_soc = soc_from_voltage(st->voltage);
    }
    st->charging = charging;
    st->usb = external;
    st->percent = s_soc;
    st->valid = true;
}

#else

void tab5_power_init(void) {}
static int soc_from_voltage(float v)
{
    float pct = (v - BAT_EMPTY_V) / (BAT_FULL_V - BAT_EMPTY_V) * 100.0f;
    if (pct < 0.0f) pct = 0.0f;
    if (pct > 100.0f) pct = 100.0f;
    return (int)(pct + 0.5f);
}

void tab5_power_read(tab5_power_state_t *st) { memset(st, 0, sizeof(*st)); }

#endif
