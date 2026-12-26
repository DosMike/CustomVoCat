/*
 * Host-side SHM + PortAudio Bridge for ESP-VoCat QEMU Machine.
 * Exposes the same vocat_emu_* ctypes interface as hal_emulator.c so
 * emulator/ui/vocat_emu.py can drive EITHER the native HAL simulator
 * OR real ESP32-S3 firmware running inside QEMU!
 */

#define _POSIX_C_SOURCE 200809L

#include "../../qemu/vocat_hw/vocat_shm.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifdef VOCAT_EMU_PORTAUDIO
#include <portaudio.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static vocat_shm_t   *s_shm = NULL;
static bool           s_enable_audio = true;
static bool           s_audio_active = false;
static uint32_t       s_cur_rate = 0;
static uint32_t       s_cur_ch = 0;
static atomic_int     s_mic_muted = 0;
static atomic_int     s_mic_test_tone = 0;
static float          s_mic_phase = 0.0f;
static float          s_dc_prev_x[2] = {0.0f, 0.0f};
static float          s_dc_prev_y[2] = {0.0f, 0.0f};
static bool           s_spk_primed = false;
static int16_t        s_spk_last = 0;
static _Atomic float  s_spk_rms = 0.0f;
static _Atomic float  s_mic_rms = 0.0f;

static size_t shm_spk_avail(const vocat_shm_t *shm)
{
    uint32_t tail = atomic_load_explicit(&shm->spk_tail, memory_order_relaxed);
    uint32_t head = atomic_load_explicit(&shm->spk_head, memory_order_acquire);
    return (head - tail) & VOCAT_SHM_AUDIO_MASK;
}

static size_t shm_mic_avail(const vocat_shm_t *shm)
{
    uint32_t head = atomic_load_explicit(&shm->mic_head, memory_order_relaxed);
    uint32_t tail = atomic_load_explicit(&shm->mic_tail, memory_order_acquire);
    return (head - tail) & VOCAT_SHM_AUDIO_MASK;
}

#ifdef VOCAT_EMU_PORTAUDIO
static PaStream      *s_pa_stream = NULL;
static bool           s_pa_init = false;
#endif

static size_t shm_spk_pop(vocat_shm_t *shm, int16_t *dst, size_t max_count)
{
    uint32_t tail = atomic_load_explicit(&shm->spk_tail, memory_order_relaxed);
    uint32_t head = atomic_load_explicit(&shm->spk_head, memory_order_acquire);
    size_t avail = (head - tail) & VOCAT_SHM_AUDIO_MASK;
    if (max_count > avail) max_count = avail;
    for (size_t i = 0; i < max_count; ++i) {
        dst[i] = shm->spk_rb[(tail + i) & VOCAT_SHM_AUDIO_MASK];
    }
    atomic_store_explicit(&shm->spk_tail, (tail + (uint32_t)max_count) & VOCAT_SHM_AUDIO_MASK,
                          memory_order_release);
    return max_count;
}

static size_t shm_mic_push(vocat_shm_t *shm, const int16_t *src, size_t count)
{
    uint32_t head = atomic_load_explicit(&shm->mic_head, memory_order_relaxed);
    uint32_t tail = atomic_load_explicit(&shm->mic_tail, memory_order_acquire);
    size_t free_sp = (VOCAT_SHM_AUDIO_RB - 1U) - ((head - tail) & VOCAT_SHM_AUDIO_MASK);
    if (count > free_sp) count = free_sp;
    for (size_t i = 0; i < count; ++i) {
        shm->mic_rb[(head + i) & VOCAT_SHM_AUDIO_MASK] = src[i];
    }
    atomic_store_explicit(&shm->mic_head, (head + (uint32_t)count) & VOCAT_SHM_AUDIO_MASK,
                          memory_order_release);
    return count;
}

#ifdef VOCAT_EMU_PORTAUDIO
static int pa_cb(const void *input_buf, void *output_buf,
                 unsigned long frames, const PaStreamCallbackTimeInfo *ti,
                 PaStreamCallbackFlags flags, void *ud)
{
    (void)ti; (void)flags; (void)ud;
    if (!s_shm) return paContinue;

    size_t ch = s_cur_ch ? s_cur_ch : 2;
    size_t n = (size_t)frames * ch;

    /* 1. Speaker output (QEMU I2S TX -> Host Speaker) with 80ms anti-pop jitter buffer */
    if (output_buf) {
        int16_t *out = (int16_t *)output_buf;
        uint32_t rate = s_cur_rate ? s_cur_rate : 16000;
        size_t prefill = (size_t)((rate * ch * 80U) / 1000U); /* 80 ms cushion */
        size_t avail = shm_spk_avail(s_shm);
        size_t got = 0;

        if (!s_spk_primed) {
            if (avail >= prefill) {
                s_spk_primed = true;
            }
        }
        if (s_spk_primed) {
            got = shm_spk_pop(s_shm, out, n);
            if (got == 0) {
                s_spk_primed = false;
            }
        }

        uint32_t vol = atomic_load_explicit(&s_shm->speaker_vol, memory_order_relaxed);
        uint32_t muted = atomic_load_explicit(&s_shm->speaker_muted, memory_order_relaxed);
        float gain = muted ? 0.0f : ((float)vol / 100.0f);
        double sum_sq = 0.0;
        for (size_t i = 0; i < got; ++i) {
            int32_t v = (int32_t)((float)out[i] * gain);
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            out[i] = (int16_t)v;
            s_spk_last = out[i];
            float fv = (float)out[i] / 32768.0f;
            sum_sq += (double)(fv * fv);
        }
        /* Smooth ramp to 0 on brief underrun instead of hard step -> eliminates pops */
        for (size_t i = got; i < n; ++i) {
            s_spk_last = (int16_t)((int32_t)s_spk_last * 15 / 16);
            out[i] = s_spk_last;
            float fv = (float)out[i] / 32768.0f;
            sum_sq += (double)(fv * fv);
        }
        float rms = (float)sqrt(sum_sq / (double)(n ? n : 1));
        float prev = atomic_load_explicit(&s_spk_rms, memory_order_relaxed);
        atomic_store_explicit(&s_spk_rms, prev * 0.7f + rms * 0.3f, memory_order_relaxed);
    }

    /* 2. Microphone input (Host Mic -> QEMU I2S RX) */
    if (atomic_load_explicit(&s_mic_test_tone, memory_order_relaxed)) {
        int16_t synth[2048];
        size_t cnt = n < 2048 ? n : 2048;
        float rate = (float)(s_cur_rate ? s_cur_rate : 48000);
        float step = 2.0f * (float)M_PI * 440.0f / rate;
        double sum_sq = 0.0;
        for (size_t f = 0; f < cnt / ch; ++f) {
            float fv = sinf(s_mic_phase) * 0.25f;
            s_mic_phase += step;
            if (s_mic_phase > 2.0f * (float)M_PI) s_mic_phase -= 2.0f * (float)M_PI;
            int16_t s16 = (int16_t)(fv * 32767.0f);
            for (size_t c = 0; c < ch; ++c) {
                synth[f * ch + c] = s16;
            }
            sum_sq += (double)(fv * fv);
        }
        shm_mic_push(s_shm, synth, cnt);
        atomic_store_explicit(&s_mic_rms, (float)sqrt(sum_sq / (double)((cnt / ch) ? (cnt / ch) : 1)),
                              memory_order_relaxed);
    } else if (input_buf && !atomic_load_explicit(&s_mic_muted, memory_order_relaxed)) {
        const int16_t *in = (const int16_t *)input_buf;
        int16_t clean[2048];
        size_t cnt = n < 2048 ? n : 2048;
        double sum_sq = 0.0;
        for (size_t i = 0; i < cnt; ++i) {
            size_t c = (ch > 1) ? (i % 2) : 0;
            float x = (float)in[i];
            /* 1-pole DC blocker (~12 Hz @ 16 kHz): strips AMD ACP DMIC DC bias */
            float y = x - s_dc_prev_x[c] + 0.995f * s_dc_prev_y[c];
            s_dc_prev_x[c] = x;
            s_dc_prev_y[c] = y;
            if (y > 32767.0f) y = 32767.0f;
            if (y < -32768.0f) y = -32768.0f;
            clean[i] = (int16_t)y;
            float fv = y / 32768.0f;
            sum_sq += (double)(fv * fv);
        }
        /* Keep a small 48ms cushion in mic_rb so QEMU's 32ms I2S RX timer never underruns! */
        uint32_t rate = s_cur_rate ? s_cur_rate : 16000;
        size_t cushion = (size_t)((rate * ch * 48U) / 1000U);
        if (shm_mic_avail(s_shm) == 0 && cushion <= 2048) {
            int16_t zeros[2048] = {0};
            shm_mic_push(s_shm, zeros, cushion);
        }
        shm_mic_push(s_shm, clean, cnt);
        float rms = (float)sqrt(sum_sq / (double)(cnt ? cnt : 1));
        float prev = atomic_load_explicit(&s_mic_rms, memory_order_relaxed);
        atomic_store_explicit(&s_mic_rms, prev * 0.7f + rms * 0.3f, memory_order_relaxed);
    } else {
        atomic_store_explicit(&s_mic_rms, 0.0f, memory_order_relaxed);
    }

    return paContinue;
}

static void reopen_portaudio(uint32_t rate, uint32_t ch)
{
    if (!s_enable_audio) return;
    if (rate == s_cur_rate && ch == s_cur_ch && s_audio_active) return;

    if (s_pa_stream) {
        Pa_StopStream(s_pa_stream);
        Pa_CloseStream(s_pa_stream);
        s_pa_stream = NULL;
        s_audio_active = false;
    }
    if (!s_pa_init) {
        if (Pa_Initialize() != paNoError) {
            return;
        }
        s_pa_init = true;
    }

    s_cur_rate = rate ? rate : 48000;
    s_cur_ch = (ch == 1) ? 1 : 2;

    s_spk_primed = false;
    s_spk_last = 0;
    PaError err = Pa_OpenDefaultStream(&s_pa_stream, (int)s_cur_ch, (int)s_cur_ch,
                                       paInt16, (double)s_cur_rate, 128, pa_cb, NULL);
    if (err != paNoError) {
        err = Pa_OpenDefaultStream(&s_pa_stream, 0, (int)s_cur_ch,
                                   paInt16, (double)s_cur_rate, 128, pa_cb, NULL);
    }
    if (err == paNoError && s_pa_stream) {
        if (Pa_StartStream(s_pa_stream) == paNoError) {
            s_audio_active = true;
            fprintf(stderr, "[qemu_bridge] PortAudio active (%u Hz, %u ch)\n", s_cur_rate, s_cur_ch);
        } else {
            Pa_CloseStream(s_pa_stream);
            s_pa_stream = NULL;
        }
    }
}
#endif

void vocat_emu_init(int enable_audio)
{
    s_enable_audio = (enable_audio != 0);
    const char *path = getenv("VOCAT_SHM_PATH");
    if (!path || !path[0]) {
        path = VOCAT_SHM_DEFAULT_PATH;
    }

    int fd = open(path, O_RDWR | O_CREAT, 0666);
    if (fd >= 0) {
        if (ftruncate(fd, (off_t)sizeof(vocat_shm_t)) != 0) {
            perror("ftruncate");
        }
        void *mem = mmap(NULL, sizeof(vocat_shm_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (mem != MAP_FAILED) {
            s_shm = (vocat_shm_t *)mem;
        }
    }

    if (!s_shm) {
        s_shm = calloc(1, sizeof(vocat_shm_t));
    }
    if (s_shm->magic != VOCAT_SHM_MAGIC || s_shm->version != VOCAT_SHM_VERSION) {
        memset(s_shm, 0, sizeof(vocat_shm_t));
        s_shm->magic = VOCAT_SHM_MAGIC;
        s_shm->version = VOCAT_SHM_VERSION;
        s_shm->disp_w = VOCAT_SHM_DISP_W;
        s_shm->disp_h = VOCAT_SHM_DISP_H;
        atomic_store(&s_shm->brightness, 100);
        atomic_store(&s_shm->speaker_vol, 75);
        atomic_store(&s_shm->audio_rate, 48000);
        atomic_store(&s_shm->audio_channels, 2);
    }

#ifdef VOCAT_EMU_PORTAUDIO
    if (s_enable_audio) {
        reopen_portaudio(atomic_load(&s_shm->audio_rate), atomic_load(&s_shm->audio_channels));
    }
#endif
}

void vocat_emu_shutdown(void)
{
#ifdef VOCAT_EMU_PORTAUDIO
    if (s_pa_stream) {
        Pa_StopStream(s_pa_stream);
        Pa_CloseStream(s_pa_stream);
        s_pa_stream = NULL;
        s_audio_active = false;
    }
    if (s_pa_init) {
        Pa_Terminate();
        s_pa_init = false;
    }
#endif
    if (s_shm) {
        munmap(s_shm, sizeof(vocat_shm_t));
        s_shm = NULL;
    }
}

void vocat_emu_step(void)
{
    if (!s_shm) return;
#ifdef VOCAT_EMU_PORTAUDIO
    if (s_enable_audio) {
        uint32_t rate = atomic_load_explicit(&s_shm->audio_rate, memory_order_relaxed);
        uint32_t ch = atomic_load_explicit(&s_shm->audio_channels, memory_order_relaxed);
        if (rate && ch && (rate != s_cur_rate || ch != s_cur_ch)) {
            reopen_portaudio(rate, ch);
        }
    }
#endif
    if (!s_audio_active && atomic_load_explicit(&s_mic_test_tone, memory_order_relaxed)) {
        int16_t synth[640];
        float step = 2.0f * (float)M_PI * 440.0f / 16000.0f;
        for (size_t i = 0; i < 640; ++i) {
            float v = sinf(s_mic_phase) * 0.25f;
            s_mic_phase += step;
            if (s_mic_phase > 2.0f * (float)M_PI) s_mic_phase -= 2.0f * (float)M_PI;
            synth[i] = (int16_t)(v * 32767.0f);
        }
        shm_mic_push(s_shm, synth, 640);
        atomic_store_explicit(&s_mic_rms, 0.18f, memory_order_relaxed);
    }
}

void vocat_emu_copy_rgba(uint8_t *dst_rgba32)
{
    if (!dst_rgba32 || !s_shm) return;
    const int cx = VOCAT_SHM_DISP_W / 2;
    const int cy = VOCAT_SHM_DISP_H / 2;
    const int r2 = cx * cx;
    const uint32_t bright = atomic_load_explicit(&s_shm->brightness, memory_order_relaxed);

    uint8_t *out = dst_rgba32;
    for (int y = 0; y < (int)VOCAT_SHM_DISP_H; ++y) {
        int dy = y - cy;
        int dy2 = dy * dy;
        const uint16_t *row = &s_shm->fb[y * VOCAT_SHM_DISP_W];
        for (int x = 0; x < (int)VOCAT_SHM_DISP_W; ++x) {
            int dx = x - cx;
            if (dx * dx + dy2 <= r2) {
                uint16_t p = row[x];
                uint32_t r = ((p >> 11) & 0x1F) * 255 / 31;
                uint32_t g = ((p >> 5)  & 0x3F) * 255 / 63;
                uint32_t b = (p         & 0x1F) * 255 / 31;
                out[0] = (uint8_t)((r * bright) / 100);
                out[1] = (uint8_t)((g * bright) / 100);
                out[2] = (uint8_t)((b * bright) / 100);
                out[3] = 255;
            } else {
                out[0] = out[1] = out[2] = out[3] = 0;
            }
            out += 4;
        }
    }
}

void vocat_emu_set_touch(int pressed, int x, int y)
{
    if (!s_shm) return;
    if (x < 0) x = 0;
    if (x >= (int)VOCAT_SHM_DISP_W) x = (int)VOCAT_SHM_DISP_W - 1;
    if (y < 0) y = 0;
    if (y >= (int)VOCAT_SHM_DISP_H) y = (int)VOCAT_SHM_DISP_H - 1;
    atomic_store_explicit(&s_shm->touch_x, x, memory_order_relaxed);
    atomic_store_explicit(&s_shm->touch_y, y, memory_order_relaxed);
    atomic_store_explicit(&s_shm->touch_pressed, pressed ? 1U : 0U, memory_order_release);
    atomic_fetch_add_explicit(&s_shm->touch_seq, 1, memory_order_release);
}

void vocat_emu_set_pad(int pad_id, int pressed)
{
    if (!s_shm) return;
    if (pad_id == 0) atomic_store_explicit(&s_shm->pad1_pressed, pressed ? 1U : 0U, memory_order_relaxed);
    if (pad_id == 1) atomic_store_explicit(&s_shm->pad2_pressed, pressed ? 1U : 0U, memory_order_relaxed);
}

void vocat_emu_set_mic_muted(int muted)
{
    atomic_store_explicit(&s_mic_muted, muted ? 1 : 0, memory_order_relaxed);
}

void vocat_emu_inject_mic_tone(int enable)
{
    atomic_store_explicit(&s_mic_test_tone, enable ? 1 : 0, memory_order_relaxed);
}

int vocat_emu_get_led(void)        { return s_shm ? (int)atomic_load(&s_shm->led_green) : 0; }
int vocat_emu_get_brightness(void) { return s_shm ? (int)atomic_load(&s_shm->brightness) : 0; }
int vocat_emu_get_volume(void)     { return s_shm ? (int)atomic_load(&s_shm->speaker_vol) : 0; }
float vocat_emu_get_mic_rms(void)  { return atomic_load_explicit(&s_mic_rms, memory_order_relaxed); }
float vocat_emu_get_speaker_rms(void) { return atomic_load_explicit(&s_spk_rms, memory_order_relaxed); }
int vocat_emu_audio_is_active(void) { return s_audio_active ? 1 : 0; }
