#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    VOCAT_MEDIA_STOPPED = 0,
    VOCAT_MEDIA_PLAYING,
    VOCAT_MEDIA_PAUSED,
} vocat_media_state_t;

#define VOCAT_MEDIA_MAX_PLAYLIST 64

typedef struct {
    vocat_media_state_t state;
    char                uri[384];
    char                title[64];
    uint16_t            track_index;
    uint16_t            track_count;
    uint8_t             volume;
    bool                muted;
    uint32_t            position_sec;
    uint32_t            duration_sec;
    uint32_t            sample_rate;
} vocat_media_status_t;

typedef struct {
    char uri[256];
    char title[64];
} vocat_media_track_t;

typedef void (*vocat_wake_cb_t)(void);
typedef void (*vocat_mic_pcm_cb_t)(const int16_t *pcm_16k_mono, size_t samples);

esp_err_t vocat_audio_init(vocat_wake_cb_t on_wakeword, vocat_mic_pcm_cb_t on_mic_pcm);

/* Media Player & UPnP AVTransport / RenderingControl backend */
esp_err_t vocat_media_set_uri(const char *uri);
esp_err_t vocat_media_play_uri(const char *uri);
esp_err_t vocat_media_play_uri_titled(const char *uri, const char *title);
esp_err_t vocat_media_play_playlist(const vocat_media_track_t *tracks, size_t count, size_t start_idx);
esp_err_t vocat_media_play(void);
esp_err_t vocat_media_pause(void);
esp_err_t vocat_media_set_paused(bool paused);
esp_err_t vocat_media_voice_duck(bool duck);
esp_err_t vocat_media_next(void);
esp_err_t vocat_media_prev(void);
esp_err_t vocat_media_stop(void);
void      vocat_media_set_volume(uint8_t percent);
uint8_t   vocat_media_get_volume(void);
void      vocat_media_set_mute(bool muted);
bool      vocat_media_get_mute(void);
void      vocat_media_get_status(vocat_media_status_t *out);

/* Voice / OpenAI Realtime Audio hooks */
void      vocat_audio_set_realtime_active(bool active);
void      vocat_audio_set_ai_speaking(bool speaking);
void      vocat_audio_play_pcm_24k_mono(const int16_t *pcm_24k, size_t samples);
void      vocat_audio_play_chime(int type); /* 0 = wake, 1 = done/beep */

#ifdef __cplusplus
}
#endif
