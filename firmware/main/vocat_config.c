#include "vocat_config.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "vocat_cfg";
static const char *NVS_NS = "vocat_cfg";

static vocat_config_t s_cfg;
static SemaphoreHandle_t s_cfg_mux = NULL;
static char s_uuid[48] = {0};

static void set_defaults(vocat_config_t *c)
{
    memset(c, 0, sizeof(*c));
    strlcpy(c->device_name, "CustomVoCat", sizeof(c->device_name));
    strlcpy(c->realtime_url, "wss://api.openai.com/v1/realtime", sizeof(c->realtime_url));
    strlcpy(c->openai_model, "gpt-realtime-1.5", sizeof(c->openai_model));
    strlcpy(c->openai_voice, "alloy", sizeof(c->openai_voice));
    strlcpy(c->system_prompt,
            "You are VoCat, a friendly, concise smart desktop companion. "
            "Reply briefly in the user's language. You can display images, set timers/alarms, and play audio. "
            "When the user asks to play or listen to music, audiobooks (Hoerbuch) or radio plays (Hoerspiel), "
            "ALWAYS search the local UPnP/DLNA media servers first (upnp_search_audio / upnp_browse) before searching the web, "
            "and play found audio URLs via media_play_url.",
            sizeof(c->system_prompt));
    c->wakeword_enabled = true;
    strlcpy(c->timezone_name, "Europe/Berlin", sizeof(c->timezone_name));
    strlcpy(c->timezone_posix, "CET-1CEST,M3.5.0,M10.5.0/3", sizeof(c->timezone_posix));
    c->alarm_audio_uri[0] = '\0';
    c->volume = 75;
    c->brightness = 90;
    c->idle_sleep_mode = 0; /* 0 = clock @ 50% brightness, 1 = display off, 2 = never */
}

static void load_str(nvs_handle_t h, const char *key, char *dst, size_t max_len)
{
    size_t len = max_len;
    if (nvs_get_str(h, key, dst, &len) != ESP_OK) {
        /* keep default */
    }
}

esp_err_t vocat_config_init(void)
{
    if (!s_cfg_mux) {
        s_cfg_mux = xSemaphoreCreateMutex();
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    /* Derive stable UPnP UUID from base MAC */
    uint8_t mac[6] = {0x02, 0xCA, 0x70, 0x00, 0x00, 0x01};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_uuid, sizeof(s_uuid),
             "vocat-1234-5678-90ab-%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    set_defaults(&s_cfg);

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        load_str(h, "dev_name",  s_cfg.device_name,    sizeof(s_cfg.device_name));
        load_str(h, "wifi_ssid", s_cfg.wifi_ssid,      sizeof(s_cfg.wifi_ssid));
        load_str(h, "wifi_pass", s_cfg.wifi_pass,      sizeof(s_cfg.wifi_pass));
        load_str(h, "rt_url",    s_cfg.realtime_url,   sizeof(s_cfg.realtime_url));
        load_str(h, "oa_key",    s_cfg.openai_api_key, sizeof(s_cfg.openai_api_key));
        load_str(h, "oa_model",  s_cfg.openai_model,   sizeof(s_cfg.openai_model));
        load_str(h, "oa_voice",  s_cfg.openai_voice,   sizeof(s_cfg.openai_voice));
        load_str(h, "prompt",    s_cfg.system_prompt,  sizeof(s_cfg.system_prompt));
        load_str(h, "mcp_tok",   s_cfg.mcp_token,      sizeof(s_cfg.mcp_token));
        load_str(h, "tz_name",   s_cfg.timezone_name,  sizeof(s_cfg.timezone_name));
        load_str(h, "tz_posix",  s_cfg.timezone_posix, sizeof(s_cfg.timezone_posix));
        load_str(h, "alarm_uri", s_cfg.alarm_audio_uri, sizeof(s_cfg.alarm_audio_uri));

        uint8_t u8 = 0;
        if (nvs_get_u8(h, "ww_en", &u8) == ESP_OK) s_cfg.wakeword_enabled = (u8 != 0);
        if (nvs_get_u8(h, "vol", &u8) == ESP_OK)       s_cfg.volume = (u8 <= 100) ? u8 : 75;
        if (nvs_get_u8(h, "bri", &u8) == ESP_OK)       s_cfg.brightness = (u8 <= 100) ? u8 : 90;
        if (nvs_get_u8(h, "idle_mode", &u8) == ESP_OK) s_cfg.idle_sleep_mode = (u8 <= 2) ? u8 : 0;
        nvs_close(h);
        ESP_LOGI(TAG, "Loaded NVS config (device=%s, ssid=%s, key=%s)",
                 s_cfg.device_name,
                 s_cfg.wifi_ssid[0] ? s_cfg.wifi_ssid : "<unset>",
                 s_cfg.openai_api_key[0] ? "<configured>" : "<unset>");
    } else {
        ESP_LOGI(TAG, "Using default config (no NVS entry yet)");
    }

    return ESP_OK;
}

void vocat_config_get(vocat_config_t *out)
{
    if (!out) return;
    xSemaphoreTake(s_cfg_mux, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_cfg_mux);
}

esp_err_t vocat_config_save(const vocat_config_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_cfg_mux, portMAX_DELAY);
    s_cfg = *cfg;
    if (s_cfg.volume > 100) s_cfg.volume = 100;
    if (s_cfg.brightness > 100) s_cfg.brightness = 100;

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        nvs_set_str(h, "dev_name",  s_cfg.device_name);
        nvs_set_str(h, "wifi_ssid", s_cfg.wifi_ssid);
        nvs_set_str(h, "wifi_pass", s_cfg.wifi_pass);
        nvs_set_str(h, "rt_url",    s_cfg.realtime_url);
        nvs_set_str(h, "oa_key",    s_cfg.openai_api_key);
        nvs_set_str(h, "oa_model",  s_cfg.openai_model);
        nvs_set_str(h, "oa_voice",  s_cfg.openai_voice);
        nvs_set_str(h, "prompt",    s_cfg.system_prompt);
        nvs_set_str(h, "mcp_tok",   s_cfg.mcp_token);
        nvs_set_str(h, "tz_name",   s_cfg.timezone_name);
        nvs_set_str(h, "tz_posix",  s_cfg.timezone_posix);
        nvs_set_str(h, "alarm_uri", s_cfg.alarm_audio_uri);
        nvs_set_u8(h, "ww_en",      s_cfg.wakeword_enabled ? 1 : 0);
        nvs_set_u8(h, "vol",        s_cfg.volume);
        nvs_set_u8(h, "bri",        s_cfg.brightness);
        nvs_set_u8(h, "idle_mode",  s_cfg.idle_sleep_mode <= 2 ? s_cfg.idle_sleep_mode : 0);
        err = nvs_commit(h);
        nvs_close(h);
    }
    xSemaphoreGive(s_cfg_mux);
    ESP_LOGI(TAG, "Saved config to NVS (err=%s)", esp_err_to_name(err));
    return err;
}

const char *vocat_config_get_uuid(void)
{
    return s_uuid;
}

bool vocat_config_is_wakeword_enabled(void)
{
    return s_cfg.wakeword_enabled;
}

uint8_t vocat_config_get_idle_sleep_mode(void)
{
    return s_cfg.idle_sleep_mode;
}
