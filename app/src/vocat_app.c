#include "vocat_app.h"
#include "vocat_hal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static const char *TAG = "vocat_app";

/* =========================================================================
 * Application State
 * ========================================================================= */

typedef struct {
    bool     initialized;
    uint32_t last_tick_ms;

    /* Interactive eye gaze & expression */
    float    gaze_x;        /* -1.0 .. +1.0 */
    float    gaze_y;        /* -1.0 .. +1.0 */
    float    target_gaze_x;
    float    target_gaze_y;
    float    blink_amount;  /* 0 = open, 1 = closed */
    uint32_t next_blink_ms;
    bool     blinking;

    /* Touch & Pad edge detection */
    bool     prev_touch;
    int16_t  last_touch_x;
    int16_t  last_touch_y;
    float    ripple_radius;
    bool     prev_pad1;
    bool     prev_pad2;

    /* Accent color themes */
    uint8_t  theme_idx;

    /* Audio state */
    bool     mic_loopback;
    float    mic_level;     /* Smoothed 0.0 .. 1.0 */
    float    synth_phase;
    int      synth_samples_left;
    float    synth_freq_hz;
    int      chime_step;
} app_state_t;

static app_state_t s_app;

static const uint8_t THEME_COLORS[][3] = {
    {  56, 224, 255 }, /* Cyan */
    {  96, 255, 160 }, /* Mint */
    { 255, 176,  64 }, /* Amber */
    { 210, 120, 255 }, /* Violet */
};
#define THEME_COUNT (sizeof(THEME_COLORS) / sizeof(THEME_COLORS[0]))

/* =========================================================================
 * Minimal Software 2D Drawing Primitives (360x360 RGB565)
 * ========================================================================= */

static inline void put_pixel(uint16_t *fb, int x, int y, uint16_t color)
{
    if ((unsigned)x < VOCAT_DISPLAY_WIDTH && (unsigned)y < VOCAT_DISPLAY_HEIGHT) {
        fb[y * VOCAT_DISPLAY_WIDTH + x] = color;
    }
}

static void fill_screen(uint16_t *fb, uint16_t color)
{
    size_t n = VOCAT_DISPLAY_WIDTH * VOCAT_DISPLAY_HEIGHT;
    for (size_t i = 0; i < n; ++i) {
        fb[i] = color;
    }
}

static void fill_circle(uint16_t *fb, int cx, int cy, int r, uint16_t color)
{
    if (r <= 0) {
        return;
    }
    int r2 = r * r;
    int y0 = cy - r < 0 ? 0 : cy - r;
    int y1 = cy + r >= VOCAT_DISPLAY_HEIGHT ? VOCAT_DISPLAY_HEIGHT - 1 : cy + r;
    for (int y = y0; y <= y1; ++y) {
        int dy = y - cy;
        int dx_max = (int)sqrtf((float)(r2 - dy * dy));
        int x0 = cx - dx_max < 0 ? 0 : cx - dx_max;
        int x1 = cx + dx_max >= VOCAT_DISPLAY_WIDTH ? VOCAT_DISPLAY_WIDTH - 1 : cx + dx_max;
        uint16_t *row = &fb[y * VOCAT_DISPLAY_WIDTH];
        for (int x = x0; x <= x1; ++x) {
            row[x] = color;
        }
    }
}

static void draw_ring(uint16_t *fb, int cx, int cy, int r_inner, int r_outer, uint16_t color)
{
    int ri2 = r_inner * r_inner;
    int ro2 = r_outer * r_outer;
    int y0 = cy - r_outer < 0 ? 0 : cy - r_outer;
    int y1 = cy + r_outer >= VOCAT_DISPLAY_HEIGHT ? VOCAT_DISPLAY_HEIGHT - 1 : cy + r_outer;
    for (int y = y0; y <= y1; ++y) {
        int dy = y - cy;
        int dy2 = dy * dy;
        int x0 = cx - r_outer < 0 ? 0 : cx - r_outer;
        int x1 = cx + r_outer >= VOCAT_DISPLAY_WIDTH ? VOCAT_DISPLAY_WIDTH - 1 : cx + r_outer;
        uint16_t *row = &fb[y * VOCAT_DISPLAY_WIDTH];
        for (int x = x0; x <= x1; ++x) {
            int dx = x - cx;
            int d2 = dx * dx + dy2;
            if (d2 >= ri2 && d2 <= ro2) {
                row[x] = color;
            }
        }
    }
}

static void fill_rounded_rect(uint16_t *fb, int x, int y, int w, int h, int rad, uint16_t color)
{
    if (w <= 0 || h <= 0) {
        return;
    }
    if (rad * 2 > w) rad = w / 2;
    if (rad * 2 > h) rad = h / 2;

    for (int py = y; py < y + h; ++py) {
        if ((unsigned)py >= VOCAT_DISPLAY_HEIGHT) continue;
        uint16_t *row = &fb[py * VOCAT_DISPLAY_WIDTH];
        for (int px = x; px < x + w; ++px) {
            if ((unsigned)px >= VOCAT_DISPLAY_WIDTH) continue;
            int dx = 0, dy = 0;
            if (px < x + rad) dx = (x + rad) - px;
            else if (px >= x + w - rad) dx = px - (x + w - rad - 1);
            if (py < y + rad) dy = (y + rad) - py;
            else if (py >= y + h - rad) dy = py - (y + h - rad - 1);
            if (dx * dx + dy * dy <= rad * rad) {
                row[px] = color;
            }
        }
    }
}

/* =========================================================================
 * Audio Processing (Mic RMS + Optional Loopback + Chime Synth)
 * ========================================================================= */

static void trigger_tone(float freq_hz, int duration_ms)
{
    s_app.synth_freq_hz = freq_hz;
    s_app.synth_samples_left = (VOCAT_AUDIO_DEFAULT_SAMPLE_RATE * duration_ms) / 1000;
}

static void process_audio(void)
{
    int16_t mic_buf[512];
    size_t read_n = vocat_hal_mic_read(mic_buf, 512);
    if (read_n > 0) {
        double sum_sq = 0.0;
        for (size_t i = 0; i < read_n; ++i) {
            float v = (float)mic_buf[i] / 32768.0f;
            sum_sq += (double)(v * v);
        }
        float rms = (float)sqrt(sum_sq / (double)read_n);
        float scaled = rms * 4.5f;
        if (scaled > 1.0f) scaled = 1.0f;
        s_app.mic_level = s_app.mic_level * 0.72f + scaled * 0.28f;

        if (s_app.mic_loopback) {
            vocat_hal_speaker_write(mic_buf, read_n);
        }
    } else {
        s_app.mic_level *= 0.92f;
    }

    /* Advance 3-note chime sequence if active */
    if (s_app.synth_samples_left <= 0 && s_app.chime_step > 0) {
        static const float chime_notes[3] = { 523.25f, 659.25f, 783.99f }; /* C5, E5, G5 */
        int idx = 3 - s_app.chime_step;
        s_app.chime_step--;
        trigger_tone(chime_notes[idx], 110);
    }

    /* Synthesize speaker tone chunk (~20 ms = 320 samples @ 16 kHz) */
    if (s_app.synth_samples_left > 0) {
        int16_t out_buf[320];
        int chunk = s_app.synth_samples_left < 320 ? s_app.synth_samples_left : 320;
        float step = 2.0f * (float)M_PI * s_app.synth_freq_hz / (float)VOCAT_AUDIO_DEFAULT_SAMPLE_RATE;
        for (int i = 0; i < chunk; ++i) {
            float env = 1.0f;
            if (s_app.synth_samples_left - i < 160) {
                env = (float)(s_app.synth_samples_left - i) / 160.0f;
            }
            float sample = sinf(s_app.synth_phase) * 0.35f * env;
            s_app.synth_phase += step;
            if (s_app.synth_phase > 2.0f * (float)M_PI) {
                s_app.synth_phase -= 2.0f * (float)M_PI;
            }
            out_buf[i] = (int16_t)(sample * 32767.0f);
        }
        size_t written = vocat_hal_speaker_write(out_buf, (size_t)chunk);
        s_app.synth_samples_left -= (int)written;
    }
}

/* =========================================================================
 * UI Rendering (360x360 Circular VoCat Companion Face)
 * ========================================================================= */

static void render_frame(uint32_t now_ms)
{
    uint16_t *fb = vocat_hal_display_get_framebuffer();
    if (!fb) {
        return;
    }

    const uint8_t ar = THEME_COLORS[s_app.theme_idx][0];
    const uint8_t ag = THEME_COLORS[s_app.theme_idx][1];
    const uint8_t ab = THEME_COLORS[s_app.theme_idx][2];

    const uint16_t bg_color     = vocat_rgb565(12, 16, 26);
    const uint16_t accent_color = vocat_rgb565(ar, ag, ab);
    const uint16_t dim_ring     = vocat_rgb565(ar / 4, ag / 4, ab / 4);
    const uint16_t pupil_color  = vocat_rgb565(10, 14, 24);
    const uint16_t shine_color  = vocat_rgb565(245, 252, 255);

    fill_screen(fb, bg_color);

    /* Outer circular ring reacting to live microphone level */
    int ring_thickness = 4 + (int)(s_app.mic_level * 14.0f);
    draw_ring(fb, 180, 180, 178 - ring_thickness, 178,
              s_app.mic_loopback ? vocat_rgb565(80, 255, 130) : dim_ring);

    /* Reactive radial audio bars around bottom arc */
    int bar_count = 15;
    for (int i = 0; i < bar_count; ++i) {
        float t = (float)i / (float)(bar_count - 1); /* 0..1 */
        float angle = (float)M_PI * (0.22f + t * 0.56f);
        float wave = 0.5f + 0.5f * sinf((float)now_ms * 0.008f + (float)i * 0.7f);
        int bar_h = 6 + (int)(s_app.mic_level * 36.0f * (0.4f + 0.6f * wave));
        int bx = 180 + (int)(cosf(angle) * 132.0f);
        int by = 180 + (int)(sinf(angle) * 132.0f);
        fill_circle(fb, bx, by, 3 + bar_h / 8, accent_color);
    }

    /* Eyes with smooth gaze & blinking */
    int eye_w = 64;
    int eye_h = (int)(84.0f * (1.0f - s_app.blink_amount * 0.90f));
    if (eye_h < 8) eye_h = 8;

    int offset_x = (int)(s_app.gaze_x * 24.0f);
    int offset_y = (int)(s_app.gaze_y * 20.0f);

    int left_cx  = 124 + offset_x;
    int right_cx = 236 + offset_x;
    int eye_cy   = 158 + offset_y;

    fill_rounded_rect(fb, left_cx - eye_w / 2, eye_cy - eye_h / 2, eye_w, eye_h, 24, accent_color);
    fill_rounded_rect(fb, right_cx - eye_w / 2, eye_cy - eye_h / 2, eye_w, eye_h, 24, accent_color);

    if (eye_h > 26) {
        int px_off = (int)(s_app.gaze_x * 8.0f);
        int py_off = (int)(s_app.gaze_y * 8.0f);
        fill_circle(fb, left_cx + px_off, eye_cy + py_off, 12, pupil_color);
        fill_circle(fb, right_cx + px_off, eye_cy + py_off, 12, pupil_color);
        fill_circle(fb, left_cx + px_off - 6, eye_cy + py_off - 8, 5, shine_color);
        fill_circle(fb, right_cx + px_off - 6, eye_cy + py_off - 8, 5, shine_color);
    }

    /* Small mouth reacting to mic or loopback */
    int mouth_w = 42 + (int)(s_app.mic_level * 34.0f);
    int mouth_h = 10 + (int)(s_app.mic_level * 24.0f);
    fill_rounded_rect(fb, 180 - mouth_w / 2, 232 - mouth_h / 2, mouth_w, mouth_h, mouth_h / 2,
                      s_app.mic_loopback ? vocat_rgb565(120, 255, 160) : accent_color);

    /* Touch ripple indicator */
    if (s_app.ripple_radius > 1.0f && s_app.ripple_radius < 48.0f) {
        int r = (int)s_app.ripple_radius;
        draw_ring(fb, s_app.last_touch_x, s_app.last_touch_y, r - 2, r, shine_color);
    }

    /* Loopback active dot near top */
    if (s_app.mic_loopback) {
        fill_circle(fb, 180, 44, 7, vocat_rgb565(90, 255, 130));
    }

    vocat_hal_display_flush(0, 0, VOCAT_DISPLAY_WIDTH - 1, VOCAT_DISPLAY_HEIGHT - 1);
}

/* =========================================================================
 * Public Application Entrypoints
 * ========================================================================= */

void vocat_app_init(void)
{
    memset(&s_app, 0, sizeof(s_app));
    s_app.initialized = true;
    s_app.last_tick_ms = vocat_hal_millis();
    s_app.next_blink_ms = s_app.last_tick_ms + 2200;

    vocat_audio_config_t audio_cfg = {
        .sample_rate = VOCAT_AUDIO_DEFAULT_SAMPLE_RATE,
        .channels = VOCAT_AUDIO_DEFAULT_CHANNELS,
    };
    vocat_hal_audio_init(&audio_cfg);
    vocat_hal_audio_set_volume(75);
    vocat_hal_display_set_brightness(90);
    vocat_hal_led_set(false);

    /* Play a gentle boot chime */
    s_app.chime_step = 3;

    vocat_hal_log(TAG, "CustomVoCat app initialized (360x360 display, touch, audio @ %lu Hz)",
                  (unsigned long)audio_cfg.sample_rate);
}

void vocat_app_tick(void)
{
    if (!s_app.initialized) {
        vocat_app_init();
    }

    uint32_t now = vocat_hal_millis();
    float dt = (float)(now - s_app.last_tick_ms) / 1000.0f;
    if (dt < 0.0f || dt > 0.25f) {
        dt = 0.033f;
    }
    s_app.last_tick_ms = now;

    /* 1. Poll touchscreen */
    vocat_touch_point_t tp = {0};
    bool touched = vocat_hal_touch_read(&tp);
    if (touched) {
        s_app.target_gaze_x = ((float)tp.x - 180.0f) / 180.0f;
        s_app.target_gaze_y = ((float)tp.y - 180.0f) / 180.0f;
        s_app.last_touch_x = tp.x;
        s_app.last_touch_y = tp.y;

        if (!s_app.prev_touch) {
            s_app.ripple_radius = 4.0f;
            s_app.theme_idx = (uint8_t)((s_app.theme_idx + 1) % THEME_COUNT);
            trigger_tone(880.0f, 55);
            vocat_hal_log(TAG, "Touch down at (%d, %d) -> theme %u",
                          tp.x, tp.y, (unsigned)s_app.theme_idx);
        }
    } else {
        /* Gentle idle look-around */
        s_app.target_gaze_x = 0.25f * sinf((float)now * 0.0007f);
        s_app.target_gaze_y = 0.12f * cosf((float)now * 0.0005f);
    }
    s_app.prev_touch = touched;

    /* 2. Poll capacitive housing touch pads */
    bool pad1 = vocat_hal_pad_is_pressed(VOCAT_PAD_1);
    bool pad2 = vocat_hal_pad_is_pressed(VOCAT_PAD_2);

    if (pad1 && !s_app.prev_pad1) {
        s_app.chime_step = 3;
        vocat_hal_log(TAG, "PAD 1 pressed -> playing speaker test chime");
    }
    if (pad2 && !s_app.prev_pad2) {
        s_app.mic_loopback = !s_app.mic_loopback;
        vocat_hal_led_set(s_app.mic_loopback);
        trigger_tone(s_app.mic_loopback ? 660.0f : 440.0f, 80);
        vocat_hal_log(TAG, "PAD 2 pressed -> mic loopback %s",
                      s_app.mic_loopback ? "ON" : "OFF");
    }
    s_app.prev_pad1 = pad1;
    s_app.prev_pad2 = pad2;

    /* 3. Smooth gaze, blink & touch ripple animations */
    float lerp = dt * 10.0f;
    if (lerp > 1.0f) lerp = 1.0f;
    s_app.gaze_x += (s_app.target_gaze_x - s_app.gaze_x) * lerp;
    s_app.gaze_y += (s_app.target_gaze_y - s_app.gaze_y) * lerp;

    if (s_app.ripple_radius > 0.0f) {
        s_app.ripple_radius += dt * 140.0f;
        if (s_app.ripple_radius >= 48.0f) {
            s_app.ripple_radius = 0.0f;
        }
    }

    if (!s_app.blinking && now >= s_app.next_blink_ms) {
        s_app.blinking = true;
    }
    if (s_app.blinking) {
        s_app.blink_amount += dt * 11.0f;
        if (s_app.blink_amount >= 1.0f) {
            s_app.blink_amount = 1.0f;
            s_app.blinking = false;
            s_app.next_blink_ms = now + 2600 + (now % 1800);
        }
    } else if (s_app.blink_amount > 0.0f) {
        s_app.blink_amount -= dt * 11.0f;
        if (s_app.blink_amount < 0.0f) s_app.blink_amount = 0.0f;
    }

    /* 4. Audio I/O & render */
    process_audio();
    render_frame(now);
}
