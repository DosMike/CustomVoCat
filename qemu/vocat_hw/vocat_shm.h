#pragma once

#include <stdatomic.h>
#include <stdint.h>

#define VOCAT_SHM_MAGIC       0x564F4341U /* "VOCA" */
#define VOCAT_SHM_VERSION     1U
#define VOCAT_SHM_DEFAULT_PATH "/dev/shm/vocat_qemu.shm"

#define VOCAT_SHM_DISP_W      360U
#define VOCAT_SHM_DISP_H      360U
#define VOCAT_SHM_AUDIO_RB    32768U /* Power of two (int16_t samples) */
#define VOCAT_SHM_AUDIO_MASK  (VOCAT_SHM_AUDIO_RB - 1U)

typedef struct vocat_shm_t {
    uint32_t magic;
    uint32_t version;
    uint32_t disp_w;
    uint32_t disp_h;

    /* QEMU -> Host display & hardware state */
    _Atomic uint32_t frame_seq;
    _Atomic uint32_t brightness;      /* 0..100 (%) from LEDC PWM on GPIO44 */
    _Atomic uint32_t led_green;       /* 0/1 from GPIO43 (active-LOW on HW) */
    _Atomic uint32_t speaker_vol;     /* 0..100 (%) from ES8311 DAC volume */
    _Atomic uint32_t speaker_muted;   /* 0/1 from ES8311 / PA GPIO15 */
    _Atomic uint32_t audio_rate;      /* Sample rate in Hz (e.g. 16000, 48000) */
    _Atomic uint32_t audio_channels;  /* 1 or 2 */

    /* Host -> QEMU inputs */
    _Atomic uint32_t touch_pressed;   /* 0/1 */
    _Atomic int32_t  touch_x;         /* 0..359 */
    _Atomic int32_t  touch_y;         /* 0..359 */
    _Atomic uint32_t touch_seq;       /* Incremented on every touch update */
    _Atomic uint32_t pad1_pressed;    /* TOUCH_PAD1 (GPIO6 / CH6) */
    _Atomic uint32_t pad2_pressed;    /* TOUCH_PAD2 (GPIO7 / CH7) */

    /* Lock-free SPSC ring buffer: QEMU I2S TX -> Host Speaker (16-bit PCM) */
    _Atomic uint32_t spk_head;
    _Atomic uint32_t spk_tail;
    int16_t spk_rb[VOCAT_SHM_AUDIO_RB];

    /* Lock-free SPSC ring buffer: Host Mic -> QEMU I2S RX (16-bit PCM) */
    _Atomic uint32_t mic_head;
    _Atomic uint32_t mic_tail;
    int16_t mic_rb[VOCAT_SHM_AUDIO_RB];

    /* 360x360 native-endian RGB565 framebuffer (ST77916 GRAM) */
    uint16_t fb[VOCAT_SHM_DISP_W * VOCAT_SHM_DISP_H];
} vocat_shm_t;
