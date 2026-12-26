#define _POSIX_C_SOURCE 200809L

#include "vocat_app.h"
#include "vocat_hal.h"

#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef VOCAT_EMU_PORTAUDIO
#include <portaudio.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* =========================================================================
 * Lock-Free SPSC Ring Buffer for Real-Time Audio
 * ========================================================================= */

#define AUDIO_RB_SIZE 16384 /* Power of two */
#define AUDIO_RB_MASK (AUDIO_RB_SIZE - 1)

typedef struct {
    int16_t      data[AUDIO_RB_SIZE];
    atomic_uint  head; /* written by producer */
    atomic_uint  tail; /* written by consumer */
} ringbuf_t;

static void rb_reset(ringbuf_t *rb)
{
    atomic_store(&rb->head, 0);
    atomic_store(&rb->tail, 0);
}

static size_t rb_write(ringbuf_t *rb, const int16_t *src, size_t count)
{
    unsigned int head = atomic_load_explicit(&rb->head, memory_order_relaxed);
    unsigned int tail = atomic_load_explicit(&rb->tail, memory_order_acquire);
    size_t free_space = (AUDIO_RB_SIZE - 1) - ((head - tail) & AUDIO_RB_MASK);
    if (count > free_space) {
        count = free_space;
    }
    for (size_t i = 0; i < count; ++i) {
        rb->data[(head + i) & AUDIO_RB_MASK] = src[i];
    }
    atomic_store_explicit(&rb->head, (head + (unsigned int)count) & AUDIO_RB_MASK, memory_order_release);
    return count;
}

static size_t rb_read(ringbuf_t *rb, int16_t *dst, size_t max_count)
{
    unsigned int tail = atomic_load_explicit(&rb->tail, memory_order_relaxed);
    unsigned int head = atomic_load_explicit(&rb->head, memory_order_acquire);
    size_t avail = (head - tail) & AUDIO_RB_MASK;
    if (max_count > avail) {
        max_count = avail;
    }
    for (size_t i = 0; i < max_count; ++i) {
        dst[i] = rb->data[(tail + i) & AUDIO_RB_MASK];
    }
    atomic_store_explicit(&rb->tail, (tail + (unsigned int)max_count) & AUDIO_RB_MASK, memory_order_release);
    return max_count;
}

/* =========================================================================
 * Emulator Internal State
 * ========================================================================= */

static uint16_t        s_fb[VOCAT_DISPLAY_WIDTH * VOCAT_DISPLAY_HEIGHT];
static uint8_t         s_brightness = 100;
static bool            s_led_on = false;
static vocat_touch_point_t s_touch = {0};
static bool            s_pads[VOCAT_PAD_COUNT] = {false, false};

static uint32_t        s_sample_rate = VOCAT_AUDIO_DEFAULT_SAMPLE_RATE;
static uint8_t         s_channels = VOCAT_AUDIO_DEFAULT_CHANNELS;
static atomic_int      s_volume = 75;
static atomic_int      s_mic_muted = 0;
static atomic_int      s_mic_test_tone = 0;
static bool            s_enable_host_audio = true;
static bool            s_audio_stream_active = false;
static float           s_mic_test_phase = 0.0f;

static ringbuf_t       s_spk_rb;
static ringbuf_t       s_mic_rb;
static _Atomic float   s_spk_rms = 0.0f;
static _Atomic float   s_mic_rms = 0.0f;

static uint64_t        s_start_ns = 0;

#ifdef VOCAT_EMU_PORTAUDIO
static PaStream       *s_pa_stream = NULL;
static bool            s_pa_initialized = false;
#endif

static uint64_t monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* =========================================================================
 * PortAudio Real-Time Callback
 * ========================================================================= */

#ifdef VOCAT_EMU_PORTAUDIO
static int pa_audio_callback(const void *input_buf,
                             void *output_buf,
                             unsigned long frames_per_buffer,
                             const PaStreamCallbackTimeInfo *time_info,
                             PaStreamCallbackFlags status_flags,
                             void *user_data)
{
    (void)time_info;
    (void)status_flags;
    (void)user_data;

    size_t sample_count = (size_t)frames_per_buffer * (size_t)s_channels;

    /* 1. Speaker output */
    if (output_buf != NULL) {
        int16_t *out = (int16_t *)output_buf;
        size_t got = rb_read(&s_spk_rb, out, sample_count);
        if (got < sample_count) {
            memset(out + got, 0, (sample_count - got) * sizeof(int16_t));
        }

        int vol = atomic_load_explicit(&s_volume, memory_order_relaxed);
        float gain = (float)vol / 100.0f;
        double sum_sq = 0.0;
        for (size_t i = 0; i < sample_count; ++i) {
            int32_t scaled = (int32_t)((float)out[i] * gain);
            if (scaled > 32767) scaled = 32767;
            if (scaled < -32768) scaled = -32768;
            out[i] = (int16_t)scaled;
            float fv = (float)out[i] / 32768.0f;
            sum_sq += (double)(fv * fv);
        }
        float rms = (float)sqrt(sum_sq / (double)(sample_count > 0 ? sample_count : 1));
        float prev = atomic_load_explicit(&s_spk_rms, memory_order_relaxed);
        atomic_store_explicit(&s_spk_rms, prev * 0.7f + rms * 0.3f, memory_order_relaxed);
    }

    /* 2. Microphone input */
    if (atomic_load_explicit(&s_mic_test_tone, memory_order_relaxed)) {
        int16_t synth[1024];
        size_t n = sample_count < 1024 ? sample_count : 1024;
        float step = 2.0f * (float)M_PI * 440.0f / (float)s_sample_rate;
        double sum_sq = 0.0;
        for (size_t i = 0; i < n; ++i) {
            float v = sinf(s_mic_test_phase) * 0.25f;
            s_mic_test_phase += step;
            if (s_mic_test_phase > 2.0f * (float)M_PI) {
                s_mic_test_phase -= 2.0f * (float)M_PI;
            }
            synth[i] = (int16_t)(v * 32767.0f);
            sum_sq += (double)(v * v);
        }
        rb_write(&s_mic_rb, synth, n);
        atomic_store_explicit(&s_mic_rms, (float)sqrt(sum_sq / (double)(n > 0 ? n : 1)), memory_order_relaxed);
    } else if (input_buf != NULL && !atomic_load_explicit(&s_mic_muted, memory_order_relaxed)) {
        const int16_t *in = (const int16_t *)input_buf;
        rb_write(&s_mic_rb, in, sample_count);
        double sum_sq = 0.0;
        for (size_t i = 0; i < sample_count; ++i) {
            float fv = (float)in[i] / 32768.0f;
            sum_sq += (double)(fv * fv);
        }
        float rms = (float)sqrt(sum_sq / (double)(sample_count > 0 ? sample_count : 1));
        float prev = atomic_load_explicit(&s_mic_rms, memory_order_relaxed);
        atomic_store_explicit(&s_mic_rms, prev * 0.7f + rms * 0.3f, memory_order_relaxed);
    } else {
        atomic_store_explicit(&s_mic_rms, 0.0f, memory_order_relaxed);
    }

    return paContinue;
}
#endif

/* =========================================================================
 * vocat_hal.h Implementation
 * ========================================================================= */

uint16_t *vocat_hal_display_get_framebuffer(void)
{
    return s_fb;
}

void vocat_hal_display_flush(int x1, int y1, int x2, int y2)
{
    /* Framebuffer is read directly by the emulator GUI via vocat_emu_copy_rgba */
    (void)x1; (void)y1; (void)x2; (void)y2;
}

void vocat_hal_display_set_brightness(uint8_t percent)
{
    s_brightness = percent > 100 ? 100 : percent;
}

uint8_t vocat_hal_display_get_brightness(void)
{
    return s_brightness;
}

bool vocat_hal_touch_read(vocat_touch_point_t *out)
{
    if (out) {
        *out = s_touch;
    }
    return s_touch.pressed;
}

bool vocat_hal_pad_is_pressed(vocat_pad_id_t pad)
{
    if ((unsigned)pad >= VOCAT_PAD_COUNT) {
        return false;
    }
    return s_pads[pad];
}

bool vocat_hal_audio_init(const vocat_audio_config_t *cfg)
{
    rb_reset(&s_spk_rb);
    rb_reset(&s_mic_rb);

    if (cfg) {
        s_sample_rate = cfg->sample_rate > 0 ? cfg->sample_rate : VOCAT_AUDIO_DEFAULT_SAMPLE_RATE;
        s_channels = (cfg->channels == 2) ? 2 : 1;
    } else {
        s_sample_rate = VOCAT_AUDIO_DEFAULT_SAMPLE_RATE;
        s_channels = VOCAT_AUDIO_DEFAULT_CHANNELS;
    }

    if (!s_enable_host_audio) {
        vocat_hal_log("hal_emu", "Audio initialized in headless/stub mode (%u Hz, %u ch)",
                      s_sample_rate, s_channels);
        return true;
    }

#ifdef VOCAT_EMU_PORTAUDIO
    if (s_pa_stream) {
        Pa_StopStream(s_pa_stream);
        Pa_CloseStream(s_pa_stream);
        s_pa_stream = NULL;
        s_audio_stream_active = false;
    }
    if (!s_pa_initialized) {
        PaError err = Pa_Initialize();
        if (err != paNoError) {
            vocat_hal_log("hal_emu", "PortAudio init failed: %s (falling back to stub)",
                          Pa_GetErrorText(err));
            return false;
        }
        s_pa_initialized = true;
    }

    /* Try full-duplex first (speaker + mic) */
    PaError err = Pa_OpenDefaultStream(&s_pa_stream,
                                       s_channels,
                                       s_channels,
                                       paInt16,
                                       (double)s_sample_rate,
                                       256,
                                       pa_audio_callback,
                                       NULL);
    if (err != paNoError) {
        vocat_hal_log("hal_emu", "Full-duplex audio unavailable (%s); retrying output-only",
                      Pa_GetErrorText(err));
        err = Pa_OpenDefaultStream(&s_pa_stream,
                                   0,
                                   s_channels,
                                   paInt16,
                                   (double)s_sample_rate,
                                   256,
                                   pa_audio_callback,
                                   NULL);
    }

    if (err == paNoError && s_pa_stream) {
        err = Pa_StartStream(s_pa_stream);
        if (err == paNoError) {
            s_audio_stream_active = true;
            vocat_hal_log("hal_emu", "PortAudio active (%u Hz, %u ch, 16-bit PCM)",
                          s_sample_rate, s_channels);
            return true;
        }
        Pa_CloseStream(s_pa_stream);
        s_pa_stream = NULL;
    }

    vocat_hal_log("hal_emu", "Could not start PortAudio stream (%s); running without host audio",
                  Pa_GetErrorText(err));
    return false;
#else
    vocat_hal_log("hal_emu", "Built without PortAudio; running audio in stub mode");
    return false;
#endif
}

void vocat_hal_audio_set_volume(uint8_t percent)
{
    if (percent > 100) percent = 100;
    atomic_store_explicit(&s_volume, (int)percent, memory_order_relaxed);
}

uint8_t vocat_hal_audio_get_volume(void)
{
    return (uint8_t)atomic_load_explicit(&s_volume, memory_order_relaxed);
}

size_t vocat_hal_speaker_write(const int16_t *samples, size_t sample_count)
{
    if (!samples || sample_count == 0) {
        return 0;
    }
    if (!s_audio_stream_active) {
        /* Compute RMS even in headless/stub mode so UI & tests see speaker output */
        double sum_sq = 0.0;
        for (size_t i = 0; i < sample_count; ++i) {
            float fv = (float)samples[i] / 32768.0f;
            sum_sq += (double)(fv * fv);
        }
        atomic_store_explicit(&s_spk_rms, (float)sqrt(sum_sq / (double)sample_count), memory_order_relaxed);
        return sample_count;
    }
    return rb_write(&s_spk_rb, samples, sample_count);
}

size_t vocat_hal_mic_read(int16_t *samples, size_t max_samples)
{
    if (!samples || max_samples == 0) {
        return 0;
    }
    if (!s_audio_stream_active && atomic_load_explicit(&s_mic_test_tone, memory_order_relaxed)) {
        size_t n = max_samples < 320 ? max_samples : 320;
        float step = 2.0f * (float)M_PI * 440.0f / (float)s_sample_rate;
        double sum_sq = 0.0;
        for (size_t i = 0; i < n; ++i) {
            float v = sinf(s_mic_test_phase) * 0.25f;
            s_mic_test_phase += step;
            if (s_mic_test_phase > 2.0f * (float)M_PI) s_mic_test_phase -= 2.0f * (float)M_PI;
            samples[i] = (int16_t)(v * 32767.0f);
            sum_sq += (double)(v * v);
        }
        atomic_store_explicit(&s_mic_rms, (float)sqrt(sum_sq / (double)n), memory_order_relaxed);
        return n;
    }
    return rb_read(&s_mic_rb, samples, max_samples);
}

void vocat_hal_led_set(bool on)
{
    s_led_on = on;
}

bool vocat_hal_led_get(void)
{
    return s_led_on;
}

uint32_t vocat_hal_millis(void)
{
    if (s_start_ns == 0) {
        s_start_ns = monotonic_ns();
    }
    return (uint32_t)((monotonic_ns() - s_start_ns) / 1000000ULL);
}

void vocat_hal_delay_ms(uint32_t ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

void vocat_hal_log(const char *tag, const char *fmt, ...)
{
    uint32_t ms = vocat_hal_millis();
    fprintf(stderr, "[%7u ms] [%s] ", ms, tag ? tag : "vocat");
    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    fputc('\n', stderr);
}

/* =========================================================================
 * Emulator Host Bridge API (called by emulator/ui/vocat_emu.py via ctypes)
 * ========================================================================= */

void vocat_emu_init(int enable_audio)
{
    s_start_ns = monotonic_ns();
    s_enable_host_audio = (enable_audio != 0);
    memset(s_fb, 0, sizeof(s_fb));
    memset(&s_touch, 0, sizeof(s_touch));
    s_pads[0] = false;
    s_pads[1] = false;
    s_led_on = false;
    vocat_app_init();
}

void vocat_emu_shutdown(void)
{
#ifdef VOCAT_EMU_PORTAUDIO
    if (s_pa_stream) {
        Pa_StopStream(s_pa_stream);
        Pa_CloseStream(s_pa_stream);
        s_pa_stream = NULL;
        s_audio_stream_active = false;
    }
    if (s_pa_initialized) {
        Pa_Terminate();
        s_pa_initialized = false;
    }
#endif
}

void vocat_emu_step(void)
{
    vocat_app_tick();
}

void vocat_emu_copy_rgba(uint8_t *dst_rgba32)
{
    if (!dst_rgba32) return;
    const int cx = VOCAT_DISPLAY_WIDTH / 2;
    const int cy = VOCAT_DISPLAY_HEIGHT / 2;
    const int r2 = VOCAT_DISPLAY_RADIUS * VOCAT_DISPLAY_RADIUS;
    const uint32_t bright = s_brightness;

    uint8_t *out = dst_rgba32;
    for (int y = 0; y < VOCAT_DISPLAY_HEIGHT; ++y) {
        int dy = y - cy;
        int dy2 = dy * dy;
        const uint16_t *row = &s_fb[y * VOCAT_DISPLAY_WIDTH];
        for (int x = 0; x < VOCAT_DISPLAY_WIDTH; ++x) {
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
                out[0] = 0;
                out[1] = 0;
                out[2] = 0;
                out[3] = 0;
            }
            out += 4;
        }
    }
}

void vocat_emu_set_touch(int pressed, int x, int y)
{
    s_touch.pressed = (pressed != 0);
    if (x < 0) x = 0;
    if (x >= VOCAT_DISPLAY_WIDTH) x = VOCAT_DISPLAY_WIDTH - 1;
    if (y < 0) y = 0;
    if (y >= VOCAT_DISPLAY_HEIGHT) y = VOCAT_DISPLAY_HEIGHT - 1;
    s_touch.x = (int16_t)x;
    s_touch.y = (int16_t)y;
}

void vocat_emu_set_pad(int pad_id, int pressed)
{
    if (pad_id >= 0 && pad_id < VOCAT_PAD_COUNT) {
        s_pads[pad_id] = (pressed != 0);
    }
}

void vocat_emu_set_mic_muted(int muted)
{
    atomic_store_explicit(&s_mic_muted, muted ? 1 : 0, memory_order_relaxed);
}

void vocat_emu_inject_mic_tone(int enable)
{
    atomic_store_explicit(&s_mic_test_tone, enable ? 1 : 0, memory_order_relaxed);
}

int vocat_emu_get_led(void)        { return s_led_on ? 1 : 0; }
int vocat_emu_get_brightness(void) { return (int)s_brightness; }
int vocat_emu_get_volume(void)     { return atomic_load_explicit(&s_volume, memory_order_relaxed); }
float vocat_emu_get_mic_rms(void)  { return atomic_load_explicit(&s_mic_rms, memory_order_relaxed); }
float vocat_emu_get_speaker_rms(void) { return atomic_load_explicit(&s_spk_rms, memory_order_relaxed); }
int vocat_emu_audio_is_active(void) { return s_audio_stream_active ? 1 : 0; }
