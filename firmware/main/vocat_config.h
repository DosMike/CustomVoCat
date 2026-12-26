#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char     device_name[48];
    char     wifi_ssid[64];
    char     wifi_pass[64];

    /* Realtime API (OpenAI Cloud wss:// or Local Laptop ws://) */
    char     realtime_url[192];
    char     openai_api_key[256];
    char     openai_model[64];
    char     openai_voice[32];
    char     system_prompt[1024];

    /* WakeWord & Auth */
    bool     wakeword_enabled;
    char     mcp_token[128];

    /* Timezone & Alarm */
    char     timezone_name[64];    /* e.g. "Europe/Berlin" */
    char     timezone_posix[64];   /* e.g. "CET-1CEST,M3.5.0,M10.5.0/3" */
    char     alarm_audio_uri[256]; /* optional HTTP/SPIFFS/UPnP audio URL; empty = built-in crescendo beep */

    /* Hardware & Idle Sleep Defaults */
    uint8_t  volume;          /* 0..100 */
    uint8_t  brightness;      /* 0..100 */
    uint8_t  idle_sleep_mode; /* 0 = clock (50% brightness), 1 = off (0% backlight), 2 = never */
} vocat_config_t;

esp_err_t vocat_config_init(void);
void      vocat_config_get(vocat_config_t *out);
esp_err_t vocat_config_save(const vocat_config_t *cfg);
bool      vocat_config_is_wakeword_enabled(void);
uint8_t   vocat_config_get_idle_sleep_mode(void);

/* Returns persistent UUID string for UPnP UDN (derived from chip MAC) */
const char *vocat_config_get_uuid(void);

#ifdef __cplusplus
}
#endif
