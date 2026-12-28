#include "vocat_hal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_err.h"
#include "bsp/esp_vocat.h"
#include "bsp/display.h"
#include "bsp/touch.h"
#include "driver/touch_sens.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_touch.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "vocat_diag.h"

static const char *TAG = "hal_vocat";

/* Display state */
static uint16_t              *s_fb = NULL;
static uint16_t              *s_tx_buf = NULL; /* Big-endian swap buffer for ST77916 QSPI */
static esp_lcd_panel_handle_t s_panel = NULL;
static esp_lcd_panel_io_handle_t s_panel_io = NULL;
static SemaphoreHandle_t      s_disp_flush_mux = NULL;
static SemaphoreHandle_t      s_trans_done = NULL;
static uint8_t                s_brightness = 100;

static bool IRAM_ATTR lcd_on_color_trans_done(esp_lcd_panel_io_handle_t panel_io,
                                              esp_lcd_panel_io_event_data_t *edata,
                                              void *user_ctx)
{
    (void)panel_io;
    (void)edata;
    (void)user_ctx;
    BaseType_t woken = pdFALSE;
    if (s_trans_done) {
        xSemaphoreGiveFromISR(s_trans_done, &woken);
    }
    return woken == pdTRUE;
}

/* Touch & Capacitive Head Pads (CH6 & CH7) */
static esp_lcd_touch_handle_t s_touch = NULL;
static touch_sensor_handle_t  s_touch_sens = NULL;
static touch_channel_handle_t s_pad_ch[2] = { NULL, NULL };
static float                  s_pad_base[2] = { 0.0f, 0.0f };
static bool                   s_pad_state[2] = { false, false };
static uint32_t               s_pad_press_since_ms[2] = { 0, 0 };

static esp_err_t init_capacitive_head_pads(void)
{
    /* Direct ESP32-S3 Touch Sensor V2 init with slow environmental baseline & hysteresis.
     * Avoids espressif/esp_vocat bsp_button.c's 5 ms baseline-chasing bug where slow finger
     * capacitance ramps get absorbed into last_val before crossing threshold. */
    touch_sensor_sample_config_t sample_cfgs[] = {
        TOUCH_SENSOR_V2_DEFAULT_SAMPLE_CONFIG(500, TOUCH_VOLT_LIM_L_0V5, TOUCH_VOLT_LIM_H_2V2),
    };
    touch_sensor_config_t sens_cfg = TOUCH_SENSOR_DEFAULT_BASIC_CONFIG(1, sample_cfgs);
    esp_err_t err = touch_sensor_new_controller(&sens_cfg, &s_touch_sens);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Touch sensor controller init failed: %s", esp_err_to_name(err));
        return err;
    }

    touch_channel_config_t chan_cfg = {
        .active_thresh = {2000},
        .charge_speed = TOUCH_CHARGE_SPEED_7,
        .init_charge_volt = TOUCH_INIT_CHARGE_VOLT_DEFAULT,
    };
    const int ch_ids[2] = { BSP_BUTTON_1_CH, BSP_BUTTON_2_CH };
    for (int i = 0; i < 2; ++i) {
        err = touch_sensor_new_channel(s_touch_sens, ch_ids[i], &chan_cfg, &s_pad_ch[i]);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Touch channel CH%d init failed: %s", ch_ids[i], esp_err_to_name(err));
            return err;
        }
    }

    touch_sensor_filter_config_t filter_cfg = TOUCH_SENSOR_DEFAULT_FILTER_CONFIG();
    touch_sensor_config_filter(s_touch_sens, &filter_cfg);

    err = touch_sensor_enable(s_touch_sens);
    if (err != ESP_OK) return err;

    /* Settle filter with several oneshot scans before recording initial baseline */
    for (int k = 0; k < 5; ++k) {
        touch_sensor_trigger_oneshot_scanning(s_touch_sens, 500);
    }
    for (int i = 0; i < 2; ++i) {
        uint32_t data[1] = {0};
        if (touch_channel_read_data(s_pad_ch[i], TOUCH_CHAN_DATA_TYPE_SMOOTH, data) == ESP_OK && data[0] > 0) {
            s_pad_base[i] = (float)data[0];
        }
    }

    err = touch_sensor_start_continuous_scanning(s_touch_sens);
    if (err != ESP_OK) return err;

    ESP_LOGI(TAG, "Capacitive head pads ready (CH%d base=%.0f, CH%d base=%.0f)",
             ch_ids[0], s_pad_base[0], ch_ids[1], s_pad_base[1]);
    char tmsg[80];
    snprintf(tmsg, sizeof(tmsg), "Kopf-Touch bereit (CH%d=%.0f, CH%d=%.0f)",
             ch_ids[0], s_pad_base[0], ch_ids[1], s_pad_base[1]);
    vocat_diag_log(VOCAT_DIAG_INFO, "TOUCH", "PADS_READY", tmsg);
    return ESP_OK;
}

/* LED */
static led_indicator_handle_t s_leds[BSP_LED_NUM] = {0};
static bool                   s_led_on = false;

/* Audio */
static esp_codec_dev_handle_t s_spk_dev = NULL;
static esp_codec_dev_handle_t s_mic_dev = NULL;
static SemaphoreHandle_t      s_spk_mux = NULL;
static uint8_t                s_volume = 75;
static bool                   s_audio_ready = false;

#define TX_CHUNK_LINES 20

/* =========================================================================
 * Platform Bootstrap (called from firmware/main/main.c before vocat_app_init)
 * ========================================================================= */

esp_err_t vocat_platform_init(void)
{
    /* 1. Allocate 360x360 RGB565 framebuffer in PSRAM + DMA line buffer in internal RAM */
    size_t fb_bytes = VOCAT_DISPLAY_WIDTH * VOCAT_DISPLAY_HEIGHT * sizeof(uint16_t);
    s_fb = heap_caps_calloc(1, fb_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_fb) {
        s_fb = calloc(1, fb_bytes);
    }
    s_tx_buf = heap_caps_malloc(VOCAT_DISPLAY_WIDTH * TX_CHUNK_LINES * sizeof(uint16_t),
                                MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!s_fb || !s_tx_buf) {
        ESP_LOGE(TAG, "Failed to allocate display buffers");
        return ESP_ERR_NO_MEM;
    }

    /* 2. Init ST77916 QSPI Display */
    s_disp_flush_mux = xSemaphoreCreateMutex();
    s_trans_done = xSemaphoreCreateBinary();
    bsp_display_config_t disp_cfg = {
        .max_transfer_sz = VOCAT_DISPLAY_WIDTH * TX_CHUNK_LINES * sizeof(uint16_t),
    };
    ESP_ERROR_CHECK(bsp_display_new(&disp_cfg, &s_panel, &s_panel_io));
    esp_lcd_panel_io_callbacks_t io_cbs = {
        .on_color_trans_done = lcd_on_color_trans_done,
    };
    ESP_ERROR_CHECK(esp_lcd_panel_io_register_event_callbacks(s_panel_io, &io_cbs, NULL));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel, true));
    ESP_ERROR_CHECK(bsp_display_brightness_set(s_brightness));

    /* 3. Init CST816S Touchscreen (also initializes shared I2C bus) */
    ESP_ERROR_CHECK(bsp_touch_new(NULL, &s_touch));

    /* 4. Init Capacitive Housing Touch Pads (CH6 & CH7) with proper hysteresis & frozen-on-approach baseline */
    if (init_capacitive_head_pads() != ESP_OK) {
        ESP_LOGW(TAG, "Continuing without capacitive head touch pads");
    }

    /* 5. Init MicBoard Green Status LED (GPIO43) */
    int led_cnt = 0;
    ESP_ERROR_CHECK(bsp_led_indicator_create(s_leds, &led_cnt, BSP_LED_NUM));
    vocat_hal_led_set(false);

    ESP_LOGI(TAG, "ESP-VoCat hardware initialized");
    return ESP_OK;
}

/* =========================================================================
 * vocat_hal.h Implementation
 * ========================================================================= */

uint16_t *vocat_hal_display_get_framebuffer(void)
{
    return s_fb;
}

void vocat_hal_display_flush(int x1, int y1, int x2, int y2)
{
    if (!s_panel || !s_fb || !s_tx_buf) {
        return;
    }
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 >= VOCAT_DISPLAY_WIDTH) x2 = VOCAT_DISPLAY_WIDTH - 1;
    if (y2 >= VOCAT_DISPLAY_HEIGHT) y2 = VOCAT_DISPLAY_HEIGHT - 1;
    if (x2 < x1 || y2 < y1) {
        return;
    }

    if (s_disp_flush_mux) {
        xSemaphoreTake(s_disp_flush_mux, portMAX_DELAY);
    }
    int w = x2 - x1 + 1;
    for (int y = y1; y <= y2; y += TX_CHUNK_LINES) {
        int h = (y + TX_CHUNK_LINES - 1 <= y2) ? TX_CHUNK_LINES : (y2 - y + 1);
        for (int row = 0; row < h; ++row) {
            const uint16_t *src = &s_fb[(y + row) * VOCAT_DISPLAY_WIDTH + x1];
            uint16_t *dst = &s_tx_buf[row * w];
            for (int col = 0; col < w; ++col) {
#if BSP_LCD_BIGENDIAN
                uint16_t px = src[col];
                dst[col] = (uint16_t)((px >> 8) | (px << 8));
#else
                dst[col] = src[col];
#endif
            }
        }
        if (s_trans_done) {
            xSemaphoreTake(s_trans_done, 0); /* clear any stale token */
        }
        if (esp_lcd_panel_draw_bitmap(s_panel, x1, y, x2 + 1, y + h, s_tx_buf) == ESP_OK && s_trans_done) {
            xSemaphoreTake(s_trans_done, pdMS_TO_TICKS(200));
        }
    }
    if (s_disp_flush_mux) {
        xSemaphoreGive(s_disp_flush_mux);
    }
}

void vocat_hal_display_set_brightness(uint8_t percent)
{
    if (percent > 100) percent = 100;
    s_brightness = percent;
    bsp_display_brightness_set(s_brightness);
}

uint8_t vocat_hal_display_get_brightness(void)
{
    return s_brightness;
}

bool vocat_hal_touch_read(vocat_touch_point_t *out)
{
    if (!s_touch) {
        if (out) out->pressed = false;
        return false;
    }

    esp_lcd_touch_read_data(s_touch);
    uint16_t x[1] = {0};
    uint16_t y[1] = {0};
    uint8_t cnt = 0;
    bool pressed = esp_lcd_touch_get_coordinates(s_touch, x, y, NULL, &cnt, 1) && (cnt > 0);
    if (out) {
        out->pressed = pressed;
        out->x = (int16_t)x[0];
        out->y = (int16_t)y[0];
    }
    return pressed;
}

bool vocat_hal_pad_is_pressed(vocat_pad_id_t pad)
{
    int idx = (int)pad;
    if (idx < 0 || idx >= 2 || s_pad_ch[idx] == NULL) {
        return false;
    }

    uint32_t data[1] = {0};
    if (touch_channel_read_data(s_pad_ch[idx], TOUCH_CHAN_DATA_TYPE_SMOOTH, data) != ESP_OK || data[0] == 0) {
        return s_pad_state[idx];
    }

    float val = (float)data[0];
    if (s_pad_base[idx] < 1.0f) {
        s_pad_base[idx] = val;
        return false;
    }

    /* On ESP32-S3 Touch Sensor V2, finger capacitance increases count above baseline */
    float ratio = (val - s_pad_base[idx]) / s_pad_base[idx];
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000ULL);

    if (!s_pad_state[idx]) {
        if (ratio >= 0.015f) {
            /* +1.5% rise above baseline -> finger detected! */
            s_pad_state[idx] = true;
            s_pad_press_since_ms[idx] = now;
            ESP_LOGI(TAG, "Head pad %d DOWN (val=%.0f, base=%.0f, +%.2f%%)",
                     idx, val, s_pad_base[idx], ratio * 100.0f);
        } else if (ratio < 0.006f) {
            /* Only adapt baseline slowly when clearly untouched (never chase an approaching finger!) */
            s_pad_base[idx] = s_pad_base[idx] * 0.995f + val * 0.005f;
        }
    } else {
        if (ratio <= 0.008f) {
            /* Clean Schmitt-trigger release hysteresis */
            s_pad_state[idx] = false;
        } else if ((now - s_pad_press_since_ms[idx]) > 15000U) {
            /* Stuck-touch safety (e.g. booted while held): re-baseline after 15 s */
            s_pad_base[idx] = val;
            s_pad_state[idx] = false;
            ESP_LOGW(TAG, "Head pad %d re-baselined after 15s hold (base=%.0f)", idx, val);
        }
    }
    return s_pad_state[idx];
}

bool vocat_hal_audio_init(const vocat_audio_config_t *cfg)
{
    uint32_t sample_rate = (cfg && cfg->sample_rate > 0) ? cfg->sample_rate : VOCAT_AUDIO_DEFAULT_SAMPLE_RATE;
    uint8_t channels = (cfg && cfg->channels == 2) ? 2 : 1;

    i2s_std_config_t i2s_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate),
        .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BSP_I2S_MCLK,
            .bclk = BSP_I2S_SCLK,
            .ws   = BSP_I2S_LCLK,
            .dout = BSP_I2S_DOUT,
            .din  = BSP_I2S_DSIN,
            .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
        },
    };

    if (bsp_audio_init(&i2s_cfg) != ESP_OK) {
        ESP_LOGE(TAG, "bsp_audio_init failed");
        return false;
    }

    s_spk_dev = bsp_audio_codec_speaker_init();
    s_mic_dev = bsp_audio_codec_microphone_init();
    if (!s_spk_dev || !s_mic_dev) {
        ESP_LOGE(TAG, "Audio codec init failed (spk=%p, mic=%p)", s_spk_dev, s_mic_dev);
        return false;
    }

    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = channels,
        .sample_rate = sample_rate,
    };

    esp_codec_dev_open(s_spk_dev, &fs);
    esp_codec_dev_set_out_vol(s_spk_dev, s_volume);

    esp_codec_dev_open(s_mic_dev, &fs);
    esp_codec_dev_set_in_gain(s_mic_dev, 30.0f);

    if (!s_spk_mux) {
        s_spk_mux = xSemaphoreCreateMutex();
    }
    s_audio_ready = true;
    ESP_LOGI(TAG, "Audio codecs ready (ES8311 + ES7210 @ %lu Hz, %u ch)",
             (unsigned long)sample_rate, (unsigned)channels);
    return true;
}

void vocat_hal_audio_set_volume(uint8_t percent)
{
    if (percent > 100) percent = 100;
    s_volume = percent;
    if (s_spk_dev) {
        esp_codec_dev_set_out_vol(s_spk_dev, s_volume);
    }
}

uint8_t vocat_hal_audio_get_volume(void)
{
    return s_volume;
}

size_t vocat_hal_speaker_write(const int16_t *samples, size_t sample_count)
{
    if (!s_audio_ready || !s_spk_dev || !samples || sample_count == 0) {
        return 0;
    }
    int bytes = (int)(sample_count * sizeof(int16_t));
    size_t written = 0;
    if (!s_spk_mux || xSemaphoreTake(s_spk_mux, pdMS_TO_TICKS(200)) == pdTRUE) {
        if (esp_codec_dev_write(s_spk_dev, (void *)samples, bytes) == ESP_CODEC_DEV_OK) {
            written = sample_count;
        }
        if (s_spk_mux) xSemaphoreGive(s_spk_mux);
    }
    return written;
}

size_t vocat_hal_mic_read(int16_t *samples, size_t max_samples)
{
    if (!s_audio_ready || !s_mic_dev || !samples || max_samples == 0) {
        return 0;
    }
    int bytes = (int)(max_samples * sizeof(int16_t));
    int err = esp_codec_dev_read(s_mic_dev, samples, bytes);
    if (err == ESP_CODEC_DEV_OK) {
        return max_samples;
    }
    ESP_LOGW(TAG, "esp_codec_dev_read failed: %d", err);
    return 0;
}

void vocat_hal_led_set(bool on)
{
    s_led_on = on;
    if (s_leds[BSP_LED_1]) {
        bsp_led_set(s_leds[BSP_LED_1], on);
    }
}

bool vocat_hal_led_get(void)
{
    return s_led_on;
}

uint32_t vocat_hal_millis(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

void vocat_hal_delay_ms(uint32_t ms)
{
    vTaskDelay(pdMS_TO_TICKS(ms));
}

void vocat_hal_log(const char *tag, const char *fmt, ...)
{
    char buf[256];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    ESP_LOGI(tag ? tag : TAG, "%s", buf);
}
