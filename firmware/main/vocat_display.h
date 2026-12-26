#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    VOCAT_UI_IDLE = 0,
    VOCAT_UI_LISTENING,
    VOCAT_UI_THINKING,
    VOCAT_UI_SPEAKING,
    VOCAT_UI_PLAYING_MEDIA,
    VOCAT_UI_ALARM,
    VOCAT_UI_AP_SETUP,
    VOCAT_UI_ERROR,
} vocat_ui_mood_t;

typedef void (*vocat_pad_cb_t)(int pad_idx);

esp_err_t vocat_display_init(vocat_pad_cb_t on_pad_press);
void      vocat_display_set_mood(vocat_ui_mood_t mood, const char *status_text);
void      vocat_display_set_audio_level(float level_0_to_1);
void      vocat_display_set_brightness(uint8_t percent);
uint8_t   vocat_display_get_brightness(void);

/* Image Presentation (MCP & Web UI) — decodes JPEG / PNG / BMP in PSRAM */
esp_err_t vocat_display_show_image_mem(const uint8_t *data, size_t len,
                                       const char *caption, int duration_sec);
esp_err_t vocat_display_show_image_url(const char *url, const char *caption, int duration_sec);
esp_err_t vocat_display_show_image_file(const char *path, const char *caption, int duration_sec);
void      vocat_display_clear_image(void);
bool      vocat_display_is_showing_image(void);
void      vocat_display_get_image_caption(char *buf, size_t len);
void      vocat_display_wake(void);
const char *vocat_display_get_sleep_state(void); /* "awake" | "drowsy" | "sleeping" | "clock" | "off" */
void      vocat_display_debug_set_idle_sec(uint32_t sec);

/* Prominent Error Overlay (stays visible for duration_ms or until tapped) */
void      vocat_display_show_error(const char *title, const char *detail, uint32_t duration_ms);
void      vocat_display_clear_error(void);
bool      vocat_display_is_showing_error(void);

/* Touch Swipe-Down Icon Menu state */
const char *vocat_display_get_menu_state(void); /* "none" | "top" | "settings" | "wifi" | "volume" | "brightness" | "reboot" */
bool        vocat_display_is_menu_open(void);
void        vocat_display_close_menu(void);

#ifdef __cplusplus
}
#endif
