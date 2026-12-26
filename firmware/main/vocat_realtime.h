#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t vocat_realtime_init(void);
esp_err_t vocat_realtime_start_session(void);
esp_err_t vocat_realtime_start_session_with_prompt(const char *wakeup_prompt);
void      vocat_realtime_stop_session(void);
bool      vocat_realtime_is_active(void);
void      vocat_realtime_set_mic_muted(bool muted);
bool      vocat_realtime_is_mic_muted(void);

/* Called by vocat_audio mic task when realtime is active (16 kHz mono PCM16) */
void      vocat_realtime_send_mic_16k(const int16_t *pcm_16k, size_t samples);

/* Trigger immediate local + server barge-in (flushes TTS speaker, sends response.cancel, prepends pre-roll speech) */
void      vocat_realtime_barge_in(const int16_t *preroll_16k, size_t preroll_samples);

#ifdef __cplusplus
}
#endif
