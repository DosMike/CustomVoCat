#include <stdio.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_spiffs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "vocat_audio.h"
#include "vocat_battery.h"
#include "vocat_config.h"
#include "vocat_diag.h"
#include "vocat_display.h"
#include "vocat_hal.h"
#include "vocat_net.h"
#include "vocat_realtime.h"
#include "vocat_time.h"
#include "vocat_upnp.h"
#include "vocat_web.h"

static const char *TAG = "vocat_main";

extern esp_err_t vocat_platform_init(void);

static void mount_storage_spiffs(void)
{
    esp_vfs_spiffs_conf_t conf = {
        .base_path = "/spiffs",
        .partition_label = "storage",
        .max_files = 8,
        .format_if_mount_failed = true,
    };
    esp_err_t err = esp_vfs_spiffs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SPIFFS mount failed (%s)", esp_err_to_name(err));
    } else {
        size_t total = 0, used = 0;
        esp_spiffs_info("storage", &total, &used);
        ESP_LOGI(TAG, "SPIFFS /spiffs mounted (%u/%u KB used)",
                 (unsigned)(used / 1024), (unsigned)(total / 1024));
    }
}

static void on_wakeword_detected(void)
{
    ESP_LOGI(TAG, "WakeWord 'Hey, VoCat!' triggered -> starting Realtime session");
    vocat_realtime_start_session();
}

static void on_mic_pcm(const int16_t *pcm_16k, size_t samples)
{
    vocat_realtime_send_mic_16k(pcm_16k, samples);
}

static void on_pad_press(int gesture)
{
    if (gesture == 0) {
        /* Unified Head Sensor — SHORT TAP (<800ms): unambiguous context action */
        if (vocat_time_is_alarm_ringing()) {
            ESP_LOGI(TAG, "Head tap -> Stop alarm");
            vocat_time_stop_alarm();
        } else if (vocat_display_is_showing_error()) {
            ESP_LOGI(TAG, "Head tap -> Dismiss error");
            vocat_display_clear_error();
        } else if (vocat_display_is_showing_image()) {
            ESP_LOGI(TAG, "Head tap -> Clear image");
            vocat_display_clear_image();
        } else if (vocat_display_is_menu_open()) {
            ESP_LOGI(TAG, "Head tap -> Close menu");
            vocat_display_close_menu();
        } else if (vocat_realtime_is_active()) {
            ESP_LOGI(TAG, "Head tap -> Stop Realtime session");
            vocat_realtime_stop_session();
        } else {
            ESP_LOGI(TAG, "Head tap -> Start Realtime session");
            vocat_realtime_start_session();
        }
    } else if (gesture == 1) {
        /* Unified Head Sensor — LONG HOLD (>=800ms): stop media if active, else toggle mic/wakeword mute */
        vocat_media_status_t ms;
        vocat_media_get_status(&ms);
        if (!vocat_realtime_is_active() &&
            (ms.state == VOCAT_MEDIA_PLAYING || ms.state == VOCAT_MEDIA_PAUSED)) {
            ESP_LOGI(TAG, "Head long hold -> Stop media");
            vocat_media_stop();
            vocat_audio_play_chime(1);
        } else {
            bool next_muted = !vocat_realtime_is_mic_muted();
            ESP_LOGI(TAG, "Head long hold -> Toggle mic mute (%s)", next_muted ? "MUTED" : "ACTIVE");
            vocat_realtime_set_mic_muted(next_muted);
            vocat_audio_play_chime(next_muted ? 1 : 0);
        }
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "=== CustomVoCat Firmware v1.0.0 starting ===");

    /* 1. Persistent configuration (NVS) & Production Diagnostics */
    ESP_ERROR_CHECK(vocat_config_init());
    vocat_diag_init();
    vocat_diag_log(VOCAT_DIAG_INFO, "SYSTEM", "BOOT", "CustomVoCat Firmware v1.0.0 gestartet");

    /* 2. Hardware BSP (ST77916 Display, CST816S Touch, Pads, LED) & BQ27220 Fuel Gauge */
    ESP_ERROR_CHECK(vocat_platform_init());
    vocat_battery_init();
    mount_storage_spiffs();

    /* 3. Display UI & Image Presenter */
    ESP_ERROR_CHECK(vocat_display_init(on_pad_press));
    vocat_display_set_mood(VOCAT_UI_THINKING, "Booting...");

    /* 4. Audio Engine (ES8311 + ES7210 + 'Hey, VoCat!' WakeWord + MP3/WAV Player) */
    ESP_ERROR_CHECK(vocat_audio_init(on_wakeword_detected, on_mic_pcm));

    /* 5. Time, SNTP & Persistent Timers/Alarms (max 3) */
    ESP_ERROR_CHECK(vocat_time_init());

    /* 6. OpenAI Realtime API client (buffers in PSRAM) */
    ESP_ERROR_CHECK(vocat_realtime_init());

    /* 6. Networking (QEMU OpenETH or Wi-Fi STA + Captive Portal fallback) */
    ESP_ERROR_CHECK(vocat_net_init());

    /* 7. Unified HTTP Server (Web Config UI + MCP /mcp + UPnP AV /upnp/) */
    ESP_ERROR_CHECK(vocat_web_start());

    /* 8. UPnP SSDP Multicast Discovery responder */
    ESP_ERROR_CHECK(vocat_upnp_start_ssdp());

    /* Wait briefly for IP, then update status banner */
    if (vocat_net_wait_connected(12000)) {
        vocat_time_start_sntp();
        char ip[32];
        vocat_net_get_ip(ip, sizeof(ip));
        vocat_display_set_mood(VOCAT_UI_IDLE, "");
        ESP_LOGI(TAG, "Ready! Open Web UI at http://%s/ | MCP at http://%s/mcp", ip, ip);
    } else if (vocat_net_get_state() == VOCAT_NET_AP_SETUP) {
        vocat_display_set_mood(VOCAT_UI_AP_SETUP, "WiFi: VoCat-Setup");
        ESP_LOGI(TAG, "Captive Portal active at http://192.168.4.1/");
    } else {
        vocat_display_set_mood(VOCAT_UI_IDLE, "");
    }

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
