#include "vocat_wakeword.h"
#include "vocat_wakeword_model.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_log.h"
#define WW_ALLOC(sz)  heap_caps_calloc(1, (sz), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
static const char *TAG = "vocat_ww";
#else
#include <stdio.h>
#define WW_ALLOC(sz)  calloc(1, (sz))
#define ESP_LOGI(tag, fmt, ...) printf("[%s] " fmt "\n", tag, ##__VA_ARGS__)
#define ESP_LOGE(tag, fmt, ...) fprintf(stderr, "[%s] " fmt "\n", tag, ##__VA_ARGS__)
static const char *TAG = "vocat_ww";
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define WW_N_BINS       (VOCAT_WW_N_FFT / 2 + 1) /* 257 */
#define WW_LOG_EPS      1e-6f
#define WW_F_MIN        80.0f
#define WW_F_MAX        7600.0f
#define WW_INFER_STRIDE 5 /* Run DS-CNN every 5 frames = 100 ms (10 Hz) */

/* Sparse triangular Mel filterbank entry */
typedef struct {
    uint16_t start_bin;
    uint16_t len;
    uint16_t offset; /* offset into s_mel_weights */
} mel_bin_t;

static bool      s_inited = false;
static float     s_hann[VOCAT_WW_WIN_LEN];
static mel_bin_t s_mel_bins[VOCAT_WW_N_MELS];
static float    *s_mel_weights = NULL; /* ~1200 floats */

/* FFT scratch (512-point radix-2) */
static float     s_fft_re[VOCAT_WW_N_FFT];
static float     s_fft_im[VOCAT_WW_N_FFT];
static float     s_fft_cos[VOCAT_WW_N_FFT / 2];
static float     s_fft_sin[VOCAT_WW_N_FFT / 2];

/* Streaming state */
static float     s_pcm_buf[VOCAT_WW_WIN_LEN + 1024];
static size_t    s_pcm_len = 0;
static float    *s_mel_ring = NULL; /* [VOCAT_WW_N_FRAMES * VOCAT_WW_N_MELS] */
static int       s_ring_wr = 0;
static int       s_ring_filled = 0;
static int       s_frames_since_infer = 0;
static int       s_consec_hits = 0;
static float     s_recent_energy = 0.0f;

/* DS-CNN ping-pong activation buffers in PSRAM (largest: 32 * 38 * 20 = 24,320 floats = 95 KB) */
static float    *s_act_a = NULL;
static float    *s_act_b = NULL;
#define WW_ACT_CAP (32 * 38 * 20)

/* =========================================================================
 * Exact 512-Point Radix-2 FFT + HTK 40-Bin Log-Mel Filterbank
 * ========================================================================= */

static float hz_to_mel(float hz)  { return 2595.0f * log10f(1.0f + hz / 700.0f); }
static float mel_to_hz(float mel) { return 700.0f * (powf(10.0f, mel / 2595.0f) - 1.0f); }

static void init_dsp_tables(void)
{
    for (int i = 0; i < VOCAT_WW_WIN_LEN; ++i) {
        s_hann[i] = 0.5f * (1.0f - cosf(2.0f * (float)M_PI * (float)i / (float)(VOCAT_WW_WIN_LEN - 1)));
    }
    for (int k = 0; k < VOCAT_WW_N_FFT / 2; ++k) {
        float ang = -2.0f * (float)M_PI * (float)k / (float)VOCAT_WW_N_FFT;
        s_fft_cos[k] = cosf(ang);
        s_fft_sin[k] = sinf(ang);
    }

    float mel_min = hz_to_mel(WW_F_MIN);
    float mel_max = hz_to_mel(WW_F_MAX);
    int bin_pts[VOCAT_WW_N_MELS + 2];
    for (int m = 0; m < VOCAT_WW_N_MELS + 2; ++m) {
        float mel = mel_min + (mel_max - mel_min) * (float)m / (float)(VOCAT_WW_N_MELS + 1);
        float hz = mel_to_hz(mel);
        bin_pts[m] = (int)floorf((float)(VOCAT_WW_N_FFT + 1) * hz / (float)VOCAT_WW_SAMPLE_RATE);
    }

    /* Count total non-zero Mel weights */
    size_t total_w = 0;
    for (int m = 0; m < VOCAT_WW_N_MELS; ++m) {
        int left = bin_pts[m], center = bin_pts[m + 1], right = bin_pts[m + 2];
        if (center <= left) center = left + 1;
        if (right <= center) right = center + 1;
        int lo = left < 0 ? 0 : left;
        int hi = right > WW_N_BINS ? WW_N_BINS : right;
        total_w += (hi > lo) ? (size_t)(hi - lo) : 0;
    }

    s_mel_weights = (float *)WW_ALLOC((total_w + 16) * sizeof(float));
    size_t off = 0;
    for (int m = 0; m < VOCAT_WW_N_MELS; ++m) {
        int left = bin_pts[m], center = bin_pts[m + 1], right = bin_pts[m + 2];
        if (center <= left) center = left + 1;
        if (right <= center) right = center + 1;
        int lo = left < 0 ? 0 : left;
        int hi = right > WW_N_BINS ? WW_N_BINS : right;
        s_mel_bins[m].start_bin = (uint16_t)lo;
        s_mel_bins[m].len = (uint16_t)(hi > lo ? (hi - lo) : 0);
        s_mel_bins[m].offset = (uint16_t)off;
        for (int k = lo; k < hi; ++k) {
            float w = 0.0f;
            if (k < center)      w = (float)(k - left) / (float)(center - left);
            else if (k < right)  w = (float)(right - k) / (float)(right - center);
            s_mel_weights[off++] = w;
        }
    }
}

static void fft_512_inplace(float *re, float *im)
{
    /* Bit-reversal permutation */
    const int n = VOCAT_WW_N_FFT;
    for (int i = 1, j = 0; i < n; ++i) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            float tr = re[i]; re[i] = re[j]; re[j] = tr;
            float ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
    }
    /* Cooley-Tukey butterfly stages */
    for (int len = 2; len <= n; len <<= 1) {
        int half = len >> 1;
        int step = n / len;
        for (int i = 0; i < n; i += len) {
            int idx = 0;
            for (int j = 0; j < half; ++j) {
                float wr = s_fft_cos[idx];
                float wi = s_fft_sin[idx];
                idx += step;
                int u = i + j;
                int v = u + half;
                float tr = wr * re[v] - wi * im[v];
                float ti = wr * im[v] + wi * re[v];
                re[v] = re[u] - tr;
                im[v] = im[u] - ti;
                re[u] += tr;
                im[u] += ti;
            }
        }
    }
}

static void compute_log_mel_frame(const float *frame_400, float *out_40)
{
    for (int i = 0; i < VOCAT_WW_WIN_LEN; ++i) {
        s_fft_re[i] = frame_400[i] * s_hann[i];
        s_fft_im[i] = 0.0f;
    }
    for (int i = VOCAT_WW_WIN_LEN; i < VOCAT_WW_N_FFT; ++i) {
        s_fft_re[i] = 0.0f;
        s_fft_im[i] = 0.0f;
    }
    fft_512_inplace(s_fft_re, s_fft_im);

    float power[WW_N_BINS];
    for (int k = 0; k < WW_N_BINS; ++k) {
        power[k] = s_fft_re[k] * s_fft_re[k] + s_fft_im[k] * s_fft_im[k];
    }

    for (int m = 0; m < VOCAT_WW_N_MELS; ++m) {
        const mel_bin_t *mb = &s_mel_bins[m];
        const float *w = &s_mel_weights[mb->offset];
        const float *p = &power[mb->start_bin];
        float sum = 0.0f;
        for (int j = 0; j < mb->len; ++j) {
            sum += p[j] * w[j];
        }
        out_40[m] = logf(sum + WW_LOG_EPS);
    }
}

/* =========================================================================
 * Pure-C Int8 Quantized DS-CNN Forward Pass (~880k MACs)
 * Layout: CHW (C, H, W)
 * ========================================================================= */

static void conv3x3_stem_s2(const float *in_hw, int h_in, int w_in,
                            float *out_chw, int c_out,
                            const int8_t *w_q, const float *scale, const float *bias)
{
    const int h_out = (h_in + 2 - 3) / 2 + 1; /* 38 */
    const int w_out = (w_in + 2 - 3) / 2 + 1; /* 20 */
    for (int oc = 0; oc < c_out; ++oc) {
        const float sc = scale[oc];
        const float b  = bias[oc];
        const int8_t *kw = &w_q[oc * 9];
        float *dst = &out_chw[oc * h_out * w_out];
        for (int oh = 0; oh < h_out; ++oh) {
            const int ih0 = oh * 2 - 1;
            for (int ow = 0; ow < w_out; ++ow) {
                const int iw0 = ow * 2 - 1;
                float acc = 0.0f;
                for (int ky = 0; ky < 3; ++ky) {
                    int ih = ih0 + ky;
                    if ((unsigned)ih >= (unsigned)h_in) continue;
                    const float *row = &in_hw[ih * w_in];
                    const int8_t *kr = &kw[ky * 3];
                    for (int kx = 0; kx < 3; ++kx) {
                        int iw = iw0 + kx;
                        if ((unsigned)iw < (unsigned)w_in) {
                            acc += row[iw] * (float)kr[kx];
                        }
                    }
                }
                float v = acc * sc + b;
                dst[oh * w_out + ow] = (v > 0.0f) ? v : 0.0f;
            }
        }
    }
}

static void dw_conv3x3(const float *in_chw, int c, int h_in, int w_in, int stride,
                       float *out_chw,
                       const int8_t *w_q, const float *scale, const float *bias)
{
    const int h_out = (h_in + 2 - 3) / stride + 1;
    const int w_out = (w_in + 2 - 3) / stride + 1;
    for (int ch = 0; ch < c; ++ch) {
        const float sc = scale[ch];
        const float b  = bias[ch];
        const int8_t *kw = &w_q[ch * 9];
        const float *src = &in_chw[ch * h_in * w_in];
        float *dst = &out_chw[ch * h_out * w_out];
        for (int oh = 0; oh < h_out; ++oh) {
            const int ih0 = oh * stride - 1;
            for (int ow = 0; ow < w_out; ++ow) {
                const int iw0 = ow * stride - 1;
                float acc = 0.0f;
                for (int ky = 0; ky < 3; ++ky) {
                    int ih = ih0 + ky;
                    if ((unsigned)ih >= (unsigned)h_in) continue;
                    const float *row = &src[ih * w_in];
                    const int8_t *kr = &kw[ky * 3];
                    for (int kx = 0; kx < 3; ++kx) {
                        int iw = iw0 + kx;
                        if ((unsigned)iw < (unsigned)w_in) {
                            acc += row[iw] * (float)kr[kx];
                        }
                    }
                }
                float v = acc * sc + b;
                dst[oh * w_out + ow] = (v > 0.0f) ? v : 0.0f;
            }
        }
    }
}

static void pw_conv1x1(const float *in_chw, int c_in, int h, int w,
                       float *out_chw, int c_out,
                       const int8_t *w_q, const float *scale, const float *bias)
{
    const int hw = h * w;
    for (int oc = 0; oc < c_out; ++oc) {
        const float sc = scale[oc];
        const float b  = bias[oc];
        const int8_t *kw = &w_q[oc * c_in];
        float *dst = &out_chw[oc * hw];
        for (int i = 0; i < hw; ++i) dst[i] = 0.0f;
        for (int ic = 0; ic < c_in; ++ic) {
            float wf = (float)kw[ic];
            if (wf == 0.0f) continue;
            const float *src = &in_chw[ic * hw];
            for (int i = 0; i < hw; ++i) {
                dst[i] += src[i] * wf;
            }
        }
        for (int i = 0; i < hw; ++i) {
            float v = dst[i] * sc + b;
            dst[i] = (v > 0.0f) ? v : 0.0f;
        }
    }
}

static float run_dscnn_on_norm_window(const float *in_75x40)
{
    /* Stem: [1, 75, 40] -> [32, 38, 20] */
    conv3x3_stem_s2(in_75x40, 75, 40, s_act_a, 32, WW_STEM_W, WW_STEM_S, WW_STEM_B);

    /* Block 1: [32, 38, 20] -> DW s2 [32, 19, 10] -> PW [48, 19, 10] */
    dw_conv3x3(s_act_a, 32, 38, 20, 2, s_act_b, WW_B1_DW_W, WW_B1_DW_S, WW_B1_DW_B);
    pw_conv1x1(s_act_b, 32, 19, 10, s_act_a, 48, WW_B1_PW_W, WW_B1_PW_S, WW_B1_PW_B);

    /* Block 2: [48, 19, 10] -> DW s2 [48, 10, 5] -> PW [64, 10, 5] */
    dw_conv3x3(s_act_a, 48, 19, 10, 2, s_act_b, WW_B2_DW_W, WW_B2_DW_S, WW_B2_DW_B);
    pw_conv1x1(s_act_b, 48, 10, 5, s_act_a, 64, WW_B2_PW_W, WW_B2_PW_S, WW_B2_PW_B);

    /* Block 3: [64, 10, 5] -> DW s2 [64, 5, 3] -> PW [64, 5, 3] */
    dw_conv3x3(s_act_a, 64, 10, 5, 2, s_act_b, WW_B3_DW_W, WW_B3_DW_S, WW_B3_DW_B);
    pw_conv1x1(s_act_b, 64, 5, 3, s_act_a, 64, WW_B3_PW_W, WW_B3_PW_S, WW_B3_PW_B);

    /* Block 4: [64, 5, 3] -> DW s1 [64, 5, 3] -> PW [64, 5, 3] */
    dw_conv3x3(s_act_a, 64, 5, 3, 1, s_act_b, WW_B4_DW_W, WW_B4_DW_S, WW_B4_DW_B);
    pw_conv1x1(s_act_b, 64, 5, 3, s_act_a, 64, WW_B4_PW_W, WW_B4_PW_S, WW_B4_PW_B);

    /* Global Average Pool over 5x3 = 15 spatial positions + Linear(64 -> 1) */
    float logit = WW_FC_B;
    for (int c = 0; c < 64; ++c) {
        const float *chp = &s_act_a[c * 15];
        float sum = 0.0f;
        for (int i = 0; i < 15; ++i) sum += chp[i];
        logit += (sum * (1.0f / 15.0f)) * WW_FC_W[c];
    }
    if (logit > 30.0f) logit = 30.0f;
    if (logit < -30.0f) logit = -30.0f;
    return 1.0f / (1.0f + expf(-logit));
}

static void cmvn_normalize(const float *src, float *dst, int n)
{
    double sum = 0.0;
    for (int i = 0; i < n; ++i) sum += (double)src[i];
    float mean = (float)(sum / (double)n);
    double var_sum = 0.0;
    for (int i = 0; i < n; ++i) {
        float d = src[i] - mean;
        var_sum += (double)(d * d);
    }
    float inv_std = 1.0f / (sqrtf((float)(var_sum / (double)n)) + 1e-5f);
    for (int i = 0; i < n; ++i) {
        float v = (src[i] - mean) * inv_std;
        if (v > 4.0f) v = 4.0f;
        else if (v < -4.0f) v = -4.0f;
        dst[i] = v;
    }
}

/* =========================================================================
 * Public API
 * ========================================================================= */

bool vocat_wakeword_init(void)
{
    if (s_inited) return true;
    init_dsp_tables();
    s_mel_ring = (float *)WW_ALLOC(VOCAT_WW_N_FRAMES * VOCAT_WW_N_MELS * sizeof(float));
    s_act_a    = (float *)WW_ALLOC(WW_ACT_CAP * sizeof(float));
    s_act_b    = (float *)WW_ALLOC(WW_ACT_CAP * sizeof(float));
    if (!s_mel_weights || !s_mel_ring || !s_act_a || !s_act_b) {
        ESP_LOGE(TAG, "Failed to allocate custom WakeWord buffers");
        return false;
    }
    vocat_wakeword_reset();
    s_inited = true;
    ESP_LOGI(TAG, "Custom WakeWord 'Hey, VoCat!' ready (DS-CNN Int8, th=%.2f, hits=%d)",
             VOCAT_WW_THRESHOLD, VOCAT_WW_MIN_HITS);
    return true;
}

void vocat_wakeword_reset(void)
{
    s_pcm_len = 0;
    s_ring_wr = 0;
    s_ring_filled = 0;
    s_frames_since_infer = 0;
    s_consec_hits = 0;
    s_recent_energy = 0.0f;
}

float vocat_wakeword_feed(const int16_t *pcm_16k, size_t samples, bool *detected_out)
{
    if (detected_out) *detected_out = false;
    if (!s_inited || !pcm_16k || samples == 0) return -1.0f;

    /* Track lightweight AC RMS for quiet-room CPU saving */
    double mean = 0.0;
    for (size_t i = 0; i < samples; ++i) mean += (double)pcm_16k[i];
    mean /= (double)samples;
    double sq = 0.0;
    for (size_t i = 0; i < samples; ++i) {
        double v = ((double)pcm_16k[i] - mean) / 32768.0;
        sq += v * v;
    }
    float chunk_rms = sqrtf((float)(sq / (double)samples));
    s_recent_energy = s_recent_energy * 0.88f + chunk_rms * 0.12f;

    size_t pos = 0;
    float latest_prob = -1.0f;
    while (pos < samples) {
        size_t cap = (sizeof(s_pcm_buf) / sizeof(s_pcm_buf[0])) - s_pcm_len;
        size_t take = samples - pos;
        if (take > cap) take = cap;
        for (size_t i = 0; i < take; ++i) {
            s_pcm_buf[s_pcm_len + i] = (float)pcm_16k[pos + i] * (1.0f / 32768.0f);
        }
        s_pcm_len += take;
        pos += take;

        while (s_pcm_len >= VOCAT_WW_WIN_LEN) {
            compute_log_mel_frame(s_pcm_buf, &s_mel_ring[s_ring_wr * VOCAT_WW_N_MELS]);
            s_ring_wr = (s_ring_wr + 1) % VOCAT_WW_N_FRAMES;
            if (s_ring_filled < VOCAT_WW_N_FRAMES) s_ring_filled++;
            s_frames_since_infer++;

            /* Slide by HOP_LEN (320 samples = 20 ms) */
            s_pcm_len -= VOCAT_WW_HOP_LEN;
            if (s_pcm_len > 0) {
                memmove(s_pcm_buf, s_pcm_buf + VOCAT_WW_HOP_LEN, s_pcm_len * sizeof(float));
            }

            if (s_ring_filled >= VOCAT_WW_N_FRAMES && s_frames_since_infer >= WW_INFER_STRIDE) {
                s_frames_since_infer = 0;
                /* Skip CNN in complete silence to save CPU & power */
                if (s_recent_energy < 0.004f && chunk_rms < 0.006f) {
                    s_consec_hits = 0;
                    latest_prob = 0.0f;
                    continue;
                }

                /* Linearize 75x40 ringbuffer -> s_act_b -> CMVN -> s_act_b (reusing scratch safely) */
                const int total_f = VOCAT_WW_N_FRAMES * VOCAT_WW_N_MELS;
                float *raw_win = s_act_b;
                float *norm_win = s_act_b + total_f;
                for (int f = 0; f < VOCAT_WW_N_FRAMES; ++f) {
                    int idx = (s_ring_wr + f) % VOCAT_WW_N_FRAMES;
                    memcpy(&raw_win[f * VOCAT_WW_N_MELS],
                           &s_mel_ring[idx * VOCAT_WW_N_MELS],
                           VOCAT_WW_N_MELS * sizeof(float));
                }
                cmvn_normalize(raw_win, norm_win, total_f);
                latest_prob = run_dscnn_on_norm_window(norm_win);

                if (latest_prob >= VOCAT_WW_THRESHOLD) {
                    s_consec_hits++;
                    if (s_consec_hits >= VOCAT_WW_MIN_HITS) {
                        if (detected_out) *detected_out = true;
                        vocat_wakeword_reset();
                        return latest_prob;
                    }
                } else {
                    s_consec_hits = 0;
                }
            }
        }
    }
    return latest_prob;
}

float vocat_wakeword_score_window(const int16_t *pcm_24080)
{
    if (!s_inited || !pcm_24080) return -1.0f;
    const int total_f = VOCAT_WW_N_FRAMES * VOCAT_WW_N_MELS;
    float *raw_win = s_act_b;
    float *norm_win = s_act_b + total_f;
    float frame[VOCAT_WW_WIN_LEN];
    for (int f = 0; f < VOCAT_WW_N_FRAMES; ++f) {
        const int16_t *src = pcm_24080 + f * VOCAT_WW_HOP_LEN;
        for (int i = 0; i < VOCAT_WW_WIN_LEN; ++i) {
            frame[i] = (float)src[i] * (1.0f / 32768.0f);
        }
        compute_log_mel_frame(frame, &raw_win[f * VOCAT_WW_N_MELS]);
    }
    cmvn_normalize(raw_win, norm_win, total_f);
    return run_dscnn_on_norm_window(norm_win);
}
