#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "vocat_shm.h"

vocat_shm_t *vocat_bridge_get(void);

uint16_t *vocat_bridge_fb(void);
void vocat_bridge_commit_frame(void);
void vocat_bridge_set_brightness(uint32_t percent);
void vocat_bridge_set_led(bool on);

bool vocat_bridge_get_touch(int *x, int *y);
bool vocat_bridge_get_pad(int pad_idx);

void vocat_bridge_audio_set_format(uint32_t rate, uint32_t channels);
void vocat_bridge_audio_set_vol(uint32_t percent, bool muted);
size_t vocat_bridge_speaker_push(const int16_t *samples, size_t count);
size_t vocat_bridge_mic_pop(int16_t *samples, size_t max_count);
