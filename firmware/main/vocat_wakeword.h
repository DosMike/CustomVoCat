#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Custom locally trained "Hey, VoCat!" Int8 DS-CNN WakeWord engine (16 kHz mono PCM16).
 * Pure portable C + PSRAM buffers -> runs identically on real ESP32-S3 hardware AND QEMU! */
bool  vocat_wakeword_init(void);
void  vocat_wakeword_reset(void);

/* Feed arbitrary 16 kHz mono PCM16 chunk (e.g. 512 samples).
 * Returns latest inference probability [0..1] (or -1.0f if no inference ran on this chunk).
 * Sets *detected_out = true when "Hey, VoCat!" is confirmed. */
float vocat_wakeword_feed(const int16_t *pcm_16k, size_t samples, bool *detected_out);

/* Standalone single-window scorer (24080 samples = 1.505s) for host parity testing */
float vocat_wakeword_score_window(const int16_t *pcm_24080);

#ifdef __cplusplus
}
#endif
