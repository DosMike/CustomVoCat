#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * ESP-VoCat Hardware Constants
 * ========================================================================= */

#define VOCAT_DISPLAY_WIDTH             360
#define VOCAT_DISPLAY_HEIGHT            360
#define VOCAT_DISPLAY_RADIUS            180

#define VOCAT_AUDIO_DEFAULT_SAMPLE_RATE 16000
#define VOCAT_AUDIO_DEFAULT_CHANNELS    1

/* Convert 8-bit R, G, B to native RGB565 (little-endian uint16_t) */
static inline uint16_t vocat_rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((uint16_t)(r & 0xF8) << 8) |
                      ((uint16_t)(g & 0xFC) << 3) |
                      ((uint16_t)(b >> 3)));
}

/* =========================================================================
 * Display (1.85" 360x360 Circular IPS LCD — ST77916)
 * ========================================================================= */

/**
 * @brief Return pointer to the 360x360 RGB565 framebuffer (host native uint16_t).
 *        The HAL converts endianness on flush when targeting ST77916 QSPI.
 */
uint16_t *vocat_hal_display_get_framebuffer(void);

/**
 * @brief Flush a rectangular region [x1..x2, y1..y2] (inclusive) to the display.
 */
void vocat_hal_display_flush(int x1, int y1, int x2, int y2);

/**
 * @brief Set backlight brightness (0..100%).
 */
void vocat_hal_display_set_brightness(uint8_t percent);

/**
 * @brief Get current backlight brightness (0..100%).
 */
uint8_t vocat_hal_display_get_brightness(void);

/* =========================================================================
 * Touchscreen (CST816S over I2C)
 * ========================================================================= */

typedef struct {
    bool    pressed;
    int16_t x;
    int16_t y;
} vocat_touch_point_t;

/**
 * @brief Poll current touch state. Returns true if the screen is currently touched.
 */
bool vocat_hal_touch_read(vocat_touch_point_t *out);

/* =========================================================================
 * Capacitive Housing Touch Pads (ESP32-S3 Touch CH6 & CH7)
 * ========================================================================= */

typedef enum {
    VOCAT_PAD_1 = 0, /* TOUCH_PAD1 (GPIO 6 / CH6) */
    VOCAT_PAD_2 = 1, /* TOUCH_PAD2 (GPIO 7 / CH7) */
    VOCAT_PAD_COUNT = 2
} vocat_pad_id_t;

bool vocat_hal_pad_is_pressed(vocat_pad_id_t pad);

/* =========================================================================
 * Audio (Speaker: ES8311 + NS4150B | Mic Array: ES7210)
 * ========================================================================= */

typedef struct {
    uint32_t sample_rate; /* e.g., 16000 or 48000 Hz */
    uint8_t  channels;    /* 1 = mono (recommended default), 2 = stereo */
} vocat_audio_config_t;

/**
 * @brief Initialize full-duplex audio subsystem (speaker + mic).
 *        Pass NULL for default (16 kHz, 1 channel, 16-bit signed PCM).
 */
bool vocat_hal_audio_init(const vocat_audio_config_t *cfg);

void    vocat_hal_audio_set_volume(uint8_t percent); /* 0..100 */
uint8_t vocat_hal_audio_get_volume(void);

/**
 * @brief Write signed 16-bit PCM samples to speaker output buffer.
 * @return Number of samples actually queued/written.
 */
size_t vocat_hal_speaker_write(const int16_t *samples, size_t sample_count);

/**
 * @brief Read signed 16-bit PCM samples from microphone input buffer.
 * @return Number of samples actually read (0 if no new samples available).
 */
size_t vocat_hal_mic_read(int16_t *samples, size_t max_samples);

/* =========================================================================
 * Status LED (MicBoard Green LED — GPIO 43, active-LOW)
 * ========================================================================= */

void vocat_hal_led_set(bool on);
bool vocat_hal_led_get(void);

/* =========================================================================
 * Time & Logging
 * ========================================================================= */

uint32_t vocat_hal_millis(void);
void     vocat_hal_delay_ms(uint32_t ms);
void     vocat_hal_log(const char *tag, const char *fmt, ...);

#ifdef __cplusplus
}
#endif
