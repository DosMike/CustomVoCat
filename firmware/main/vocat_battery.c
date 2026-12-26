#include "vocat_battery.h"
#include "vocat_net.h"

#include <string.h>

#include "bsp/esp_vocat.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "vocat_bat";

/* TI BQ27220 Single-Cell CEDV Fuel Gauge on ESP-VoCat v1.2 shared I2C bus */
#define BQ27220_I2C_ADDR          0x55
#define BQ27220_REG_TEMP          0x06 /* 0.1 K */
#define BQ27220_REG_VOLTAGE       0x08 /* mV (u16) */
#define BQ27220_REG_BAT_STATUS    0x0A /* flags (u16): bit0=DSG, bit3=BATTPRES, bit9=FC */
#define BQ27220_REG_CURRENT       0x0C /* mA (i16) */
#define BQ27220_REG_REM_CAP       0x10 /* mAh (u16) */
#define BQ27220_REG_FULL_CAP      0x12 /* mAh (u16) */
#define BQ27220_REG_AVG_CURRENT   0x14 /* mA (i16) */
#define BQ27220_REG_TTE           0x16 /* min (u16, 0xFFFF=N/A) */
#define BQ27220_REG_TTF           0x18 /* min (u16, 0xFFFF=N/A) */
#define BQ27220_REG_SOC           0x2C /* % (u16, 0..100) */

#define BQ27220_STATUS_DSG        (1U << 0)
#define BQ27220_STATUS_BATTPRES   (1U << 3)
#define BQ27220_STATUS_FC         (1U << 9)

static SemaphoreHandle_t       s_bat_mux = NULL;
static i2c_master_dev_handle_t s_bq_dev = NULL;
static vocat_battery_status_t  s_status = {
    .time_to_empty_min = -1,
    .time_to_full_min  = -1,
};
static bool                    s_debug_override = false;
static vocat_battery_status_t  s_debug_status = {
    .time_to_empty_min = -1,
    .time_to_full_min  = -1,
};

static bool bq_read_u16(uint8_t reg, uint16_t *out)
{
    if (!s_bq_dev || !out) return false;
    uint8_t rx[2] = {0, 0};
    esp_err_t err = i2c_master_transmit_receive(s_bq_dev, &reg, 1, rx, 2, 100);
    if (err != ESP_OK) return false;
    *out = (uint16_t)rx[0] | ((uint16_t)rx[1] << 8);
    return true;
}

static bool poll_bq27220_once(vocat_battery_status_t *st)
{
    uint16_t volt = 0, soc = 0, flags = 0, tte = 0xFFFF, ttf = 0xFFFF;
    uint16_t rem = 0, full = 0, temp_k10 = 0, cur_raw = 0, avg_raw = 0;

    if (!bq_read_u16(BQ27220_REG_VOLTAGE, &volt) ||
        !bq_read_u16(BQ27220_REG_SOC, &soc)) {
        return false;
    }
    bq_read_u16(BQ27220_REG_BAT_STATUS, &flags);
    bq_read_u16(BQ27220_REG_AVG_CURRENT, &avg_raw);
    if (avg_raw == 0) {
        bq_read_u16(BQ27220_REG_CURRENT, &cur_raw);
        avg_raw = cur_raw;
    }
    bq_read_u16(BQ27220_REG_REM_CAP, &rem);
    bq_read_u16(BQ27220_REG_FULL_CAP, &full);
    bq_read_u16(BQ27220_REG_TTE, &tte);
    bq_read_u16(BQ27220_REG_TTF, &ttf);
    bq_read_u16(BQ27220_REG_TEMP, &temp_k10);

    int16_t avg_ma = (int16_t)avg_raw;
    if (soc > 100) soc = 100;

    bool dsg = (flags & BQ27220_STATUS_DSG) != 0;
    bool fc  = (flags & BQ27220_STATUS_FC) != 0;
    bool pres = (flags & BQ27220_STATUS_BATTPRES) != 0 || (volt >= 2500);
    bool charging = (!dsg && avg_ma > 10) || (ttf != 0xFFFF && ttf > 0 && ttf < 60000);

    int32_t tte_min = -1;
    if (!charging) {
        if (tte != 0xFFFF && tte < 60000) {
            tte_min = (int32_t)tte;
        } else if (rem > 0 && avg_ma < -15) {
            /* Fallback runtime estimate from remaining mAh and average discharge mA */
            int32_t draw = -(int32_t)avg_ma;
            tte_min = ((int32_t)rem * 60) / draw;
            if (tte_min > 59999) tte_min = 59999;
        }
    }

    int32_t ttf_min = -1;
    if (charging && ttf != 0xFFFF && ttf < 60000) {
        ttf_min = (int32_t)ttf;
    }

    memset(st, 0, sizeof(*st));
    st->available         = true;
    st->battery_present   = pres;
    st->charging          = charging;
    st->full              = fc || (!dsg && soc >= 99);
    st->percent           = (uint8_t)soc;
    st->voltage_mv        = volt;
    st->current_ma        = avg_ma;
    st->remaining_mah     = rem;
    st->full_mah          = full;
    st->time_to_empty_min = tte_min;
    st->time_to_full_min  = ttf_min;
    st->temp_decidegc     = (temp_k10 >= 2000) ? (int16_t)((int32_t)temp_k10 - 2731) : 0;
    return true;
}

static void battery_poll_task(void *arg)
{
    (void)arg;
    while (1) {
        vocat_battery_status_t next = { .time_to_empty_min = -1, .time_to_full_min = -1 };
        if (poll_bq27220_once(&next)) {
            xSemaphoreTake(s_bat_mux, portMAX_DELAY);
            s_status = next;
            xSemaphoreGive(s_bat_mux);
        }
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

esp_err_t vocat_battery_init(void)
{
    if (!s_bat_mux) {
        s_bat_mux = xSemaphoreCreateMutex();
    }

    if (vocat_net_is_qemu()) {
        ESP_LOGI(TAG, "QEMU detected: skipping BQ27220 I2C probe (use /api/battery/debug to simulate)");
        return ESP_OK;
    }

    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (!bus) {
        ESP_LOGW(TAG, "I2C bus handle unavailable; battery fuel gauge disabled");
        return ESP_OK;
    }

    if (i2c_master_probe(bus, BQ27220_I2C_ADDR, 80) != ESP_OK) {
        ESP_LOGI(TAG, "BQ27220 not detected at I2C 0x%02X (USB-only or unsupported revision)", BQ27220_I2C_ADDR);
        return ESP_OK;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = BQ27220_I2C_ADDR,
        .scl_speed_hz    = 100000,
    };
    esp_err_t err = i2c_master_bus_add_device(bus, &dev_cfg, &s_bq_dev);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to add BQ27220 I2C device: %s", esp_err_to_name(err));
        return ESP_OK;
    }

    vocat_battery_status_t initial = { .time_to_empty_min = -1, .time_to_full_min = -1 };
    if (poll_bq27220_once(&initial)) {
        xSemaphoreTake(s_bat_mux, portMAX_DELAY);
        s_status = initial;
        xSemaphoreGive(s_bat_mux);
        ESP_LOGI(TAG, "BQ27220 Fuel Gauge ready: %u%% (%u mV, %d mA, %s, TTE=%ld min)",
                 (unsigned)initial.percent, (unsigned)initial.voltage_mv,
                 (int)initial.current_ma, initial.charging ? "charging" : "discharging",
                 (long)initial.time_to_empty_min);
    } else {
        ESP_LOGW(TAG, "BQ27220 probed at 0x%02X but initial read failed; will retry", BQ27220_I2C_ADDR);
    }

    xTaskCreatePinnedToCore(battery_poll_task, "vocat_bat", 3072, NULL, 2, NULL, 0);
    return ESP_OK;
}

void vocat_battery_get_status(vocat_battery_status_t *out)
{
    if (!out) return;
    if (!s_bat_mux) {
        memset(out, 0, sizeof(*out));
        out->time_to_empty_min = -1;
        out->time_to_full_min  = -1;
        return;
    }
    xSemaphoreTake(s_bat_mux, portMAX_DELAY);
    *out = s_debug_override ? s_debug_status : s_status;
    xSemaphoreGive(s_bat_mux);
}

void vocat_battery_debug_set(const vocat_battery_status_t *override_status)
{
    if (!s_bat_mux) return;
    xSemaphoreTake(s_bat_mux, portMAX_DELAY);
    if (!override_status || !override_status->available) {
        s_debug_override = false;
    } else {
        s_debug_status = *override_status;
        if (s_debug_status.percent > 100) s_debug_status.percent = 100;
        s_debug_override = true;
    }
    xSemaphoreGive(s_bat_mux);
}
