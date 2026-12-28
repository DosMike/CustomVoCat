#include "vocat_audio.h"
#include "vocat_config.h"
#include "vocat_diag.h"
#include "vocat_display.h"
#include "vocat_hal.h"
#include "vocat_net.h"
#include "vocat_realtime.h"
#include "vocat_wakeword.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_aec.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_vad.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define MINIMP3_ONLY_MP3
#define MINIMP3_NO_SIMD
#define MINIMP3_IMPLEMENTATION
#include "third_party/minimp3.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static const char *TAG = "vocat_audio";

static SemaphoreHandle_t   s_audio_mux = NULL;
static vocat_wake_cb_t     s_wake_cb = NULL;
static vocat_mic_pcm_cb_t  s_mic_cb = NULL;

static volatile bool       s_realtime_active = false;
static volatile bool       s_ai_speaking = false;
static volatile bool       s_voice_ducked = false;
static volatile uint32_t   s_ai_speak_start_ms = 0;
static volatile uint32_t   s_echo_tail_until_ms = 0;

/* Synchronized 16 kHz mono speaker reference ringbuffer for ESP-SR AEC */
#define AEC_REF_RB_SIZE    8192U /* 512 ms @ 16 kHz */
#define AEC_REF_RB_MASK    (AEC_REF_RB_SIZE - 1U)
#define AEC_REF_MAX_LAG    2048U /* Cap queued lag to 128 ms */
static int16_t            *s_aec_ref_rb = NULL;
static volatile uint32_t   s_aec_ref_head = 0;
static volatile uint32_t   s_aec_ref_tail = 0;

static void aec_ref_push_16k(const int16_t *pcm, size_t count)
{
    if (!s_aec_ref_rb || !pcm || count == 0 || !s_realtime_active) return;
    uint32_t head = s_aec_ref_head;
    uint32_t tail = s_aec_ref_tail;
    uint32_t used = (head - tail) & AEC_REF_RB_MASK;
    if (used + count > AEC_REF_MAX_LAG) {
        /* Keep reference tightly time-aligned with live I2S RX */
        uint32_t drop = (used + (uint32_t)count) - AEC_REF_MAX_LAG;
        s_aec_ref_tail = (tail + drop) & AEC_REF_RB_MASK;
    }
    for (size_t i = 0; i < count; ++i) {
        s_aec_ref_rb[(head + i) & AEC_REF_RB_MASK] = pcm[i];
    }
    s_aec_ref_head = (head + (uint32_t)count) & AEC_REF_RB_MASK;
    s_echo_tail_until_ms = vocat_hal_millis() + 220U;
}

static void aec_ref_pop_16k(int16_t *dst, size_t count)
{
    if (!dst || count == 0) return;
    if (!s_aec_ref_rb) {
        memset(dst, 0, count * sizeof(int16_t));
        return;
    }
    uint32_t head = s_aec_ref_head;
    uint32_t tail = s_aec_ref_tail;
    uint32_t avail = (head - tail) & AEC_REF_RB_MASK;
    size_t n = (count < avail) ? count : avail;
    for (size_t i = 0; i < n; ++i) {
        dst[i] = s_aec_ref_rb[(tail + i) & AEC_REF_RB_MASK];
    }
    s_aec_ref_tail = (tail + (uint32_t)n) & AEC_REF_RB_MASK;
    if (n < count) {
        memset(dst + n, 0, (count - n) * sizeof(int16_t));
    }
}

static vocat_media_status_t s_media = {
    .state = VOCAT_MEDIA_STOPPED,
    .volume = 75,
    .muted = false,
    .sample_rate = 16000,
};
static vocat_media_track_t *s_playlist = NULL;
static size_t               s_playlist_count = 0;
static volatile bool        s_stop_requested = false;
static volatile bool        s_track_jump_req = false;
static volatile size_t      s_track_jump_idx = 0;
static TaskHandle_t         s_player_task = NULL;

static void fallback_title_from_uri(const char *uri, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    if (!uri || !uri[0]) {
        strlcpy(out, "MEDIA", out_sz);
        return;
    }
    const char *slash = strrchr(uri, '/');
    const char *name = (slash && slash[1]) ? (slash + 1) : uri;
    strlcpy(out, name, out_sz);
    char *dot = strrchr(out, '.');
    if (dot && dot > out) *dot = '\0';
}

/* =========================================================================
 * Simple PCM Resampler (Linear) -> Always feeds HAL at 16000 Hz Mono
 * ========================================================================= */

static void write_resampled_to_speaker(const int16_t *in, size_t in_frames,
                                       uint32_t in_rate, uint8_t in_channels)
{
    if (!in || in_frames == 0 || s_media.muted) return;

    const uint32_t out_rate = VOCAT_AUDIO_DEFAULT_SAMPLE_RATE; /* 16000 Hz */
    int16_t out_buf[512];
    double ratio = (double)in_rate / (double)out_rate;
    double pos = 0.0;
    size_t out_idx = 0;

    /* Compute RMS for UI visualizer */
    double sum_sq = 0.0;
    size_t rms_cnt = 0;

    while (pos < (double)in_frames) {
        size_t i0 = (size_t)pos;
        size_t i1 = (i0 + 1 < in_frames) ? (i0 + 1) : i0;
        double frac = pos - (double)i0;

        int32_t s0, s1;
        if (in_channels >= 2) {
            s0 = ((int32_t)in[i0 * 2] + (int32_t)in[i0 * 2 + 1]) / 2;
            s1 = ((int32_t)in[i1 * 2] + (int32_t)in[i1 * 2 + 1]) / 2;
        } else {
            s0 = in[i0];
            s1 = in[i1];
        }
        int16_t sample = (int16_t)(s0 + (int32_t)((double)(s1 - s0) * frac));
        out_buf[out_idx++] = sample;
        float fv = (float)sample / 32768.0f;
        sum_sq += (double)(fv * fv);
        rms_cnt++;

        if (out_idx == 512) {
            aec_ref_push_16k(out_buf, out_idx);
            vocat_hal_speaker_write(out_buf, out_idx);
            out_idx = 0;
        }
        pos += ratio;
    }
    if (out_idx > 0) {
        aec_ref_push_16k(out_buf, out_idx);
        vocat_hal_speaker_write(out_buf, out_idx);
    }
    if (rms_cnt > 0) {
        float rms = (float)sqrt(sum_sq / (double)rms_cnt);
        vocat_display_set_audio_level(rms * 3.5f);
    }
}

void vocat_audio_play_pcm_24k_mono(const int16_t *pcm_24k, size_t samples)
{
    write_resampled_to_speaker(pcm_24k, samples, 24000, 1);
}

void vocat_audio_play_chime(int type)
{
    const float notes_wake[2] = { 587.33f, 880.0f };
    const float notes_done[2] = { 659.25f, 523.25f };
    const float *notes = (type == 0) ? notes_wake : notes_done;

    int16_t buf[320];
    for (int n = 0; n < 2; ++n) {
        float phase = 0.0f;
        float step = 2.0f * (float)M_PI * notes[n] / (float)VOCAT_AUDIO_DEFAULT_SAMPLE_RATE;
        for (int b = 0; b < 4; ++b) { /* 80 ms per note */
            for (int i = 0; i < 320; ++i) {
                float env = (b == 3) ? (1.0f - (float)i / 320.0f) : 1.0f;
                buf[i] = (int16_t)(sinf(phase) * 0.30f * env * 32767.0f);
                phase += step;
            }
            vocat_hal_speaker_write(buf, 320);
        }
    }
}

/* =========================================================================
 * Media Player Task (HTTP/HTTPS + SPIFFS WAV & MP3 Streaming)
 * ========================================================================= */

typedef struct {
    bool is_http;
    esp_http_client_handle_t http;
    FILE *fp;
} stream_src_t;

static int src_read(stream_src_t *src, uint8_t *dst, size_t max_len)
{
    if (src->is_http) {
        return esp_http_client_read(src->http, (char *)dst, (int)max_len);
    }
    size_t n = fread(dst, 1, max_len, src->fp);
    return (int)n;
}

static void play_wav_stream(stream_src_t *src, const uint8_t *hdr, size_t hdr_len)
{
    uint16_t ch = 1, bits = 16;
    uint32_t rate = 16000, data_bytes = 0;

    /* Parse WAV fmt & data chunks */
    size_t off = 12;
    while (off + 8 <= hdr_len) {
        uint32_t chunk_sz = (uint32_t)hdr[off + 4] | ((uint32_t)hdr[off + 5] << 8) |
                            ((uint32_t)hdr[off + 6] << 16) | ((uint32_t)hdr[off + 7] << 24);
        if (memcmp(hdr + off, "fmt ", 4) == 0 && off + 24 <= hdr_len) {
            ch   = (uint16_t)(hdr[off + 10] | (hdr[off + 11] << 8));
            rate = (uint32_t)hdr[off + 12] | ((uint32_t)hdr[off + 13] << 8) |
                   ((uint32_t)hdr[off + 14] << 16) | ((uint32_t)hdr[off + 15] << 24);
            bits = (uint16_t)(hdr[off + 22] | (hdr[off + 23] << 8));
        } else if (memcmp(hdr + off, "data", 4) == 0) {
            data_bytes = chunk_sz;
            off += 8;
            break;
        }
        off += 8 + chunk_sz;
    }
    if (ch < 1 || ch > 2) ch = 1;
    if (rate < 8000 || rate > 96000) rate = 16000;
    s_media.sample_rate = rate;
    if (data_bytes > 0) {
        s_media.duration_sec = data_bytes / (rate * ch * (bits / 8));
    }
    ESP_LOGI(TAG, "Playing WAV: %lu Hz, %u ch, %u-bit", (unsigned long)rate, ch, bits);

    uint32_t bytes_played = 0;
    if (off < hdr_len) {
        size_t rem = (hdr_len - off) & ~((size_t)(ch * 2 - 1));
        if (rem > 0) {
            write_resampled_to_speaker((const int16_t *)(hdr + off), rem / (ch * 2), rate, (uint8_t)ch);
            bytes_played += (uint32_t)rem;
        }
    }

    uint8_t buf[2048];
    while (!s_stop_requested && !s_track_jump_req) {
        if (s_media.state == VOCAT_MEDIA_PAUSED || s_ai_speaking || s_voice_ducked) {
            vocat_display_set_audio_level(0.0f);
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        int r = src_read(src, buf, sizeof(buf));
        if (r <= 0) break;
        size_t frames = (size_t)r / (ch * 2);
        if (frames > 0) {
            write_resampled_to_speaker((const int16_t *)buf, frames, rate, (uint8_t)ch);
            bytes_played += (uint32_t)r;
            s_media.position_sec = bytes_played / (rate * ch * 2);
        }
    }
}

static void play_mp3_stream(stream_src_t *src, const uint8_t *initial, size_t initial_len)
{
    mp3dec_t *dec = heap_caps_calloc(1, sizeof(mp3dec_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *inbuf = heap_caps_malloc(16384, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *pcm = heap_caps_malloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!dec || !inbuf || !pcm) {
        free(dec); free(inbuf); free(pcm);
        return;
    }
    mp3dec_init(dec);

    size_t filled = initial_len < 16384 ? initial_len : 16384;
    memcpy(inbuf, initial, filled);
    uint64_t total_frames = 0;
    uint32_t last_rate = 44100;
    bool eof = false;

    /* Skip ID3v2 header (including large embedded cover art) so minimp3 starts on real MP3 sync */
    if (filled >= 10 && memcmp(inbuf, "ID3", 3) == 0) {
        size_t id3_len = 10U +
                         (((size_t)(inbuf[6] & 0x7F) << 21) |
                          ((size_t)(inbuf[7] & 0x7F) << 14) |
                          ((size_t)(inbuf[8] & 0x7F) << 7)  |
                          ((size_t)(inbuf[9] & 0x7F)));
        if (inbuf[5] & 0x10) id3_len += 10U; /* optional footer */
        ESP_LOGI(TAG, "Skipping ID3v2 tag (%u bytes)", (unsigned)id3_len);
        if (id3_len <= filled) {
            filled -= id3_len;
            if (filled > 0) memmove(inbuf, inbuf + id3_len, filled);
        } else {
            size_t to_skip = id3_len - filled;
            filled = 0;
            while (to_skip > 0 && !s_stop_requested && !s_track_jump_req) {
                size_t want = to_skip > 16384 ? 16384 : to_skip;
                int r = src_read(src, inbuf, want);
                if (r <= 0) { eof = true; break; }
                to_skip -= (size_t)r;
            }
        }
    }

    ESP_LOGI(TAG, "Playing MP3 stream...");
    while (!s_stop_requested && !s_track_jump_req) {
        if (s_media.state == VOCAT_MEDIA_PAUSED || s_ai_speaking || s_voice_ducked) {
            vocat_display_set_audio_level(0.0f);
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        while (!eof && filled < 4096 && !s_stop_requested && !s_track_jump_req) {
            size_t want = 16384 - filled;
            if (want > 4096) want = 4096;
            int r = src_read(src, inbuf + filled, want);
            if (r > 0) {
                filled += (size_t)r;
            } else {
                eof = true;
                break;
            }
        }
        if (filled == 0) break;

        mp3dec_frame_info_t info = {0};
        int samples = mp3dec_decode_frame(dec, inbuf, (int)filled, pcm, &info);
        if (info.frame_bytes > 0) {
            filled -= (size_t)info.frame_bytes;
            if (filled > 0) memmove(inbuf, inbuf + info.frame_bytes, filled);
        } else if (!eof) {
            /* No sync frame yet in current window — advance past non-audio padding */
            size_t drop = (filled > 4096) ? (filled - 4096) : filled;
            filled -= drop;
            if (filled > 0) memmove(inbuf, inbuf + drop, filled);
            continue;
        } else {
            break;
        }
        if (samples > 0 && info.hz > 0) {
            last_rate = (uint32_t)info.hz;
            s_media.sample_rate = last_rate;
            write_resampled_to_speaker(pcm, (size_t)samples, last_rate, (uint8_t)info.channels);
            total_frames += (uint64_t)samples;
            s_media.position_sec = (uint32_t)(total_frames / last_rate);
            /* Yield briefly (2 ms per 26 ms MP3 frame) so lwIP & Realtime WS never starve */
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }

    free(dec);
    free(inbuf);
    free(pcm);
}

static void media_player_task(void *arg)
{
    (void)arg;
    vocat_hal_led_set(true);

    while (!s_stop_requested) {
        char uri[384];
        char title[64];

        xSemaphoreTake(s_audio_mux, portMAX_DELAY);
        if (s_track_jump_req) {
            if (s_playlist_count > 0 && s_track_jump_idx < s_playlist_count) {
                s_media.track_index = (uint16_t)s_track_jump_idx;
                strlcpy(s_media.uri, s_playlist[s_media.track_index].uri, sizeof(s_media.uri));
                strlcpy(s_media.title, s_playlist[s_media.track_index].title, sizeof(s_media.title));
            }
            s_track_jump_req = false;
        }
        strlcpy(uri, s_media.uri, sizeof(uri));
        strlcpy(title, s_media.title[0] ? s_media.title : "PLAYING MEDIA", sizeof(title));
        s_media.state = VOCAT_MEDIA_PLAYING;
        s_media.position_sec = 0;
        s_media.duration_sec = 0;
        xSemaphoreGive(s_audio_mux);

        if (!s_realtime_active) {
            vocat_display_set_mood(VOCAT_UI_PLAYING_MEDIA, title);
        }
        ESP_LOGI(TAG, "Track %u/%u: %s (%s)",
                 (unsigned)(s_media.track_index + 1),
                 (unsigned)(s_media.track_count ? s_media.track_count : 1),
                 title, uri);

        stream_src_t src = {0};
        bool opened = false;
        int http_status = 0;
        if (strncmp(uri, "http://", 7) == 0 || strncmp(uri, "https://", 8) == 0) {
            src.is_http = true;
            esp_http_client_config_t cfg = {
                .url = uri,
                .timeout_ms = 10000,
                .crt_bundle_attach = esp_crt_bundle_attach,
                .buffer_size = 4096,
                .buffer_size_tx = 1024,
                .user_agent = "CustomVoCat/1.0",
            };
            src.http = esp_http_client_init(&cfg);
            if (src.http) {
                /* Follow up to 4 HTTP 301/302/307/308 redirects (common for Internet Radio streams!) */
                for (int redir = 0; redir < 5 && !s_stop_requested && !s_track_jump_req; ++redir) {
                    if (esp_http_client_open(src.http, 0) != ESP_OK) break;
                    esp_http_client_fetch_headers(src.http);
                    int code = esp_http_client_get_status_code(src.http);
                    http_status = code;
                    if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308) {
                        esp_http_client_close(src.http);
                        if (esp_http_client_set_redirection(src.http) != ESP_OK) {
                            ESP_LOGE(TAG, "Media redirect %d failed for %s", code, uri);
                            break;
                        }
                        ESP_LOGI(TAG, "Following media HTTP %d redirect #%d...", code, redir + 1);
                        continue;
                    }
                    if (code >= 200 && code < 300) {
                        opened = true;
                    } else {
                        ESP_LOGE(TAG, "Media HTTP status %d for %s", code, uri);
                    }
                    break;
                }
            }
        } else {
            src.fp = fopen(uri, "rb");
            opened = (src.fp != NULL);
        }

        if (opened) {
            vocat_diag_clear_error("MEDIA");
            uint8_t probe[128];
            int n = src_read(&src, probe, sizeof(probe));
            if (n >= 12 && memcmp(probe, "RIFF", 4) == 0 && memcmp(probe + 8, "WAVE", 4) == 0) {
                play_wav_stream(&src, probe, (size_t)n);
            } else if (n > 0) {
                play_mp3_stream(&src, probe, (size_t)n);
            }
        } else if (!s_stop_requested && !s_track_jump_req) {
            ESP_LOGE(TAG, "Failed to open media URI: %s", uri);
            char emsg[160];
            if (http_status > 0) {
                snprintf(emsg, sizeof(emsg), "Audio-Stream fehlgeschlagen (HTTP %d): %.90s", http_status, uri);
            } else {
                snprintf(emsg, sizeof(emsg), "Audio-Quelle nicht erreichbar: %.110s", uri);
            }
            vocat_diag_report_error("MEDIA", "MEDIA_OPEN_ERR", "STREAM FEHLER", emsg, !s_realtime_active, 5500);
        }

        if (src.is_http && src.http) {
            esp_http_client_close(src.http);
            esp_http_client_cleanup(src.http);
        } else if (src.fp) {
            fclose(src.fp);
        }

        if (s_stop_requested) break;
        if (s_track_jump_req) continue;

        /* Auto-advance to next track in playlist on natural EOF */
        bool has_next = false;
        xSemaphoreTake(s_audio_mux, portMAX_DELAY);
        if (s_playlist && s_playlist_count > 1 && (size_t)(s_media.track_index + 1) < s_playlist_count) {
            s_media.track_index++;
            strlcpy(s_media.uri, s_playlist[s_media.track_index].uri, sizeof(s_media.uri));
            strlcpy(s_media.title, s_playlist[s_media.track_index].title, sizeof(s_media.title));
            has_next = true;
        }
        xSemaphoreGive(s_audio_mux);
        if (!has_next) break;
    }

    xSemaphoreTake(s_audio_mux, portMAX_DELAY);
    s_media.state = VOCAT_MEDIA_STOPPED;
    s_player_task = NULL;
    s_stop_requested = false;
    s_track_jump_req = false;
    xSemaphoreGive(s_audio_mux);

    vocat_hal_led_set(false);
    vocat_display_set_audio_level(0.0f);
    if (!s_realtime_active) {
        vocat_display_set_mood(VOCAT_UI_IDLE, "");
    }
    vTaskDelete(NULL);
}

/* =========================================================================
 * Microphone, ESP-SR AEC Barge-In & Custom "Hey, VoCat!" WakeWord Task (16 kHz Mono)
 * ========================================================================= */

static float compute_ac_rms(const int16_t *pcm, size_t n)
{
    if (!pcm || n == 0) return 0.0f;
    double mean = 0.0;
    for (size_t i = 0; i < n; ++i) mean += (double)pcm[i];
    mean /= (double)n;
    double sum_sq = 0.0;
    for (size_t i = 0; i < n; ++i) {
        double v = ((double)pcm[i] - mean) / 32768.0;
        sum_sq += v * v;
    }
    return (float)sqrt(sum_sq / (double)n);
}

static void mic_wakeword_task(void *arg)
{
    (void)arg;
    const int wn_chunk = 512; /* 32 ms @ 16 kHz */
    bool in_qemu = vocat_net_is_qemu();

    /* Initialize our custom locally trained "Hey, VoCat!" Int8 DS-CNN WakeWord engine */
    bool ww_ready = vocat_wakeword_init();
    if (!ww_ready) {
        ESP_LOGW(TAG, "Custom WakeWord init failed (use Head Touch Sensor to trigger voice)");
    }

    /* Initialize ESP-SR Acoustic Echo Canceller (AEC) on real ESP32-S3 hardware for full-duplex barge-in */
    aec_handle_t *aec = NULL;
    int aec_chunk = 256;
    if (!in_qemu) {
        aec_config_t aec_cfg = {
            .mic_num       = 1,
            .ref_num       = 1,
            .out_num       = 1,
            .filter_length = 8, /* ~128 ms adaptive echo tail (I2S TX/RX DMA + enclosure echo) */
            .sample_rate   = VOCAT_AUDIO_DEFAULT_SAMPLE_RATE,
            .caps          = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
            .mode          = AEC_MODE_FD_LOW_COST,   /* Dedicated full-duplex double-talk mode */
            .nlp_level     = AEC_NLP_LEVEL_VERYAGGR, /* Suppress strong close-proximity enclosure echo */
        };
        aec = aec_create_from_config(&aec_cfg);
        if (aec) {
            aec_chunk = aec_get_chunksize(aec);
            ESP_LOGI(TAG, "ESP-SR AEC active (chunk=%d, filter=%d, mode=%s, nlp=%s)",
                     aec_chunk, aec_cfg.filter_length,
                     aec_get_mode_string(aec_cfg.mode),
                     aec_get_nlp_string(aec_cfg.nlp_level));
        } else {
            ESP_LOGW(TAG, "ESP-SR AEC init failed; barge-in will use energy/VAD gate only");
        }
    } else {
        ESP_LOGI(TAG, "QEMU detected: bypassing TIE728 SIMD AEC (software barge-in gate active)");
    }

    /* WebRTC VAD (pure C fixed-point) for echo-safe near-end speech verification during barge-in */
    vad_handle_t vad = vad_create(VAD_MODE_3);
    if (vad) {
        ESP_LOGI(TAG, "WebRTC VAD ready for barge-in detection (mode=3)");
    }

    /* 16-byte aligned audio buffers (required by ESP-SR aec_process) */
    size_t chunk_bytes = (size_t)wn_chunk * sizeof(int16_t);
    int16_t *pcm       = heap_caps_aligned_alloc(16, chunk_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *ref_pcm   = heap_caps_aligned_alloc(16, chunk_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *clean_pcm = heap_caps_aligned_alloc(16, chunk_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *zero_pcm  = heap_caps_calloc((size_t)wn_chunk, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    /* 256 ms circular pre-roll buffer (8 x 512 samples) so barge-in never clips user's first syllable */
    const size_t PREROLL_FRAMES = 8;
    const size_t PREROLL_CAP = (size_t)wn_chunk * PREROLL_FRAMES;
    int16_t *preroll_rb  = heap_caps_calloc(PREROLL_CAP, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *preroll_lin = heap_caps_malloc(PREROLL_CAP * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    size_t   preroll_wr = 0;
    size_t   preroll_cnt = 0;

    if (!pcm || !ref_pcm || !clean_pcm || !zero_pcm || !preroll_rb || !preroll_lin) {
        ESP_LOGE(TAG, "Failed to allocate mic/AEC buffers");
        vTaskDelete(NULL);
        return;
    }

    uint32_t last_wake_ms = 0;
    uint32_t last_barge_log_ms = 0;
    uint32_t last_speak_epoch = 0;
    float echo_floor = 0.025f;
    float ref_env = 0.0f;
    int barge_hits = 0;
    int barge_misses = 0;

    while (1) {
        size_t got = vocat_hal_mic_read(pcm, (size_t)wn_chunk);
        if (got == 0) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        if (s_realtime_active) {
            uint32_t now = vocat_hal_millis();
            aec_ref_pop_16k(ref_pcm, got);

            if (aec && !in_qemu && aec_chunk > 0 && (got % (size_t)aec_chunk) == 0) {
                for (size_t off = 0; off < got; off += (size_t)aec_chunk) {
                    aec_process(aec, pcm + off, ref_pcm + off, clean_pcm + off);
                }
            } else {
                memcpy(clean_pcm, pcm, got * sizeof(int16_t));
            }

            bool muted = vocat_realtime_is_mic_muted();

            if (s_ai_speaking) {
                /* Full-duplex Barge-In Watch Mode:
                 * Keep sending clean silence upstream until sustained near-end user speech
                 * clearly exceeds residual echo (so VoCat NEVER interrupts itself!). */
                if (muted) {
                    barge_hits = 0;
                    barge_misses = 0;
                    preroll_cnt = 0;
                    if (s_mic_cb) s_mic_cb(zero_pcm, got);
                    continue;
                }

                if (s_ai_speak_start_ms != last_speak_epoch) {
                    last_speak_epoch = s_ai_speak_start_ms;
                    echo_floor = 0.025f;
                    ref_env = 0.12f;
                    barge_hits = 0;
                    barge_misses = 0;
                    preroll_cnt = 0;
                }

                /* Store AEC-cleaned frame in circular pre-roll ring */
                for (size_t i = 0; i < got; ++i) {
                    preroll_rb[preroll_wr] = clean_pcm[i];
                    preroll_wr = (preroll_wr + 1U) % PREROLL_CAP;
                }
                preroll_cnt += got;
                if (preroll_cnt > PREROLL_CAP) preroll_cnt = PREROLL_CAP;

                float raw_rms   = compute_ac_rms(pcm, got);
                float clean_rms = compute_ac_rms(clean_pcm, got);
                float ref_rms   = compute_ac_rms(ref_pcm, got);
                /* Peak-hold envelope over ~250 ms so delayed I2S+enclosure echo never sees ref=0 */
                if (ref_rms > ref_env) {
                    ref_env = ref_rms;
                } else {
                    ref_env *= 0.86f;
                }

                bool vad_speech = true;
                if (vad && got >= 480) {
                    vad_speech = (vad_process(vad, clean_pcm, 16000, 30) == VAD_SPEECH);
                }

                uint32_t speak_age_ms = now - s_ai_speak_start_ms;
                float vol_scale = (float)s_media.volume / 100.0f;
                if (vol_scale < 0.30f) vol_scale = 0.30f;

                /* During first 450 ms of AI speech (I2S DMA startup + first loud syllable),
                 * calibrate residual-echo baseline and block premature self-triggers */
                if (speak_age_ms < 450U) {
                    if (clean_rms > echo_floor) {
                        echo_floor = echo_floor * 0.50f + clean_rms * 0.50f;
                    } else {
                        echo_floor = echo_floor * 0.85f + clean_rms * 0.15f;
                    }
                    barge_hits = 0;
                    barge_misses = 0;
                    if (s_mic_cb) s_mic_cb(zero_pcm, got);
                    continue;
                }

                /* Echo-safe threshold using peak-hold speaker envelope + adaptive residual-echo floor:
                 * stays safely above close-proximity 3W speaker echo (~0.02-0.09) while allowing
                 * clear intentional barge-in speech. */
                float floor_thresh = echo_floor * 2.40f + 0.032f;
                float ref_thresh   = 0.050f + ref_env * vol_scale * 0.36f;
                float thresh       = (floor_thresh > ref_thresh) ? floor_thresh : ref_thresh;
                if (thresh < 0.060f) thresh = 0.060f;
                if (thresh > 0.240f) thresh = 0.240f;

                if (vad_speech && clean_rms >= thresh) {
                    barge_hits++;
                    barge_misses = 0;
                } else {
                    /* Track residual-echo baseline (faster upward than downward to absorb louder syllables) */
                    float alpha = (clean_rms > echo_floor) ? 0.16f : 0.025f;
                    echo_floor = echo_floor * (1.0f - alpha) + clean_rms * alpha;
                    if (++barge_misses >= 2) {
                        barge_hits = 0;
                    }
                }

                if ((now - last_barge_log_ms) >= 1500U) {
                    last_barge_log_ms = now;
                    ESP_LOGI(TAG, "Barge-in watch: raw=%.3f clean=%.3f ref_env=%.3f floor=%.3f thresh=%.3f vad=%d hits=%d",
                             raw_rms, clean_rms, ref_env, echo_floor, thresh, vad_speech ? 1 : 0, barge_hits);
                }

                if (barge_hits >= 6) {
                    /* ~192 ms of sustained near-end speech confirmed -> immediate barge-in! */
                    size_t start = (preroll_wr + PREROLL_CAP - preroll_cnt) % PREROLL_CAP;
                    for (size_t i = 0; i < preroll_cnt; ++i) {
                        preroll_lin[i] = preroll_rb[(start + i) % PREROLL_CAP];
                    }
                    ESP_LOGI(TAG, ">>> BARGE-IN DETECTED (raw=%.3f clean=%.3f ref_env=%.3f floor=%.3f thresh=%.3f preroll=%u) <<<",
                             raw_rms, clean_rms, ref_env, echo_floor, thresh, (unsigned)preroll_cnt);
                    char bmsg[112];
                    snprintf(bmsg, sizeof(bmsg), "Sprachunterbrechung (clean=%.3f, ref=%.3f, thresh=%.3f, vol=%u%%)",
                             clean_rms, ref_env, thresh, (unsigned)s_media.volume);
                    vocat_diag_log(VOCAT_DIAG_INFO, "AUDIO", "BARGE_IN", bmsg);
                    s_aec_ref_tail = s_aec_ref_head;
                    vocat_realtime_barge_in(preroll_lin, preroll_cnt);
                    /* Clear echo-tail guard AFTER set_ai_speaking(false) so live speech follows pre-roll with zero gap! */
                    s_echo_tail_until_ms = 0;
                    barge_hits = 0;
                    barge_misses = 0;
                    preroll_cnt = 0;
                } else if (s_mic_cb) {
                    s_mic_cb(zero_pcm, got);
                }
                continue;
            }

            /* Normal Listening Mode (!s_ai_speaking) */
            barge_hits = 0;
            barge_misses = 0;
            preroll_cnt = 0;

            if (muted) {
                vocat_display_set_audio_level(0.0f);
                if (s_mic_cb) s_mic_cb(zero_pcm, got);
            } else if (s_echo_tail_until_ms != 0 && (int32_t)(now - s_echo_tail_until_ms) < 0) {
                /* Brief 220 ms acoustic decay guard right after speaker stops */
                vocat_display_set_audio_level(0.0f);
                if (s_mic_cb) s_mic_cb(zero_pcm, got);
            } else {
                float rms = compute_ac_rms(clean_pcm, got);
                vocat_display_set_audio_level(rms * 4.0f);
                if (s_mic_cb) s_mic_cb(clean_pcm, got);
            }
            continue;
        }

        /* Idle: keep AEC ref buffer drained & reset barge-in counters */
        s_aec_ref_tail = s_aec_ref_head;
        barge_hits = 0;
        barge_misses = 0;
        preroll_cnt = 0;

        /* Run custom "Hey, VoCat!" WakeWord detection when idle (works on real ESP32-S3 AND QEMU!) */
        if (ww_ready && !s_realtime_active && !vocat_realtime_is_mic_muted() && got > 0) {
            if (vocat_config_is_wakeword_enabled()) {
                bool ww_hit = false;
                float prob = vocat_wakeword_feed(pcm, got, &ww_hit);
                uint32_t now = vocat_hal_millis();
                if (ww_hit && (now - last_wake_ms) > 2500U) {
                    last_wake_ms = now;
                    ESP_LOGI(TAG, ">>> WAKEWORD 'Hey, VoCat!' DETECTED (p=%.3f)! <<<", prob);
                    /* Duck (auto-pause) media instead of stopping it */
                    vocat_media_voice_duck(true);
                    vocat_audio_play_chime(0);
                    if (s_wake_cb) {
                        s_wake_cb();
                    }
                }
            }
        }
    }
}

/* =========================================================================
 * Public API
 * ========================================================================= */

esp_err_t vocat_audio_init(vocat_wake_cb_t on_wakeword, vocat_mic_pcm_cb_t on_mic_pcm)
{
    s_audio_mux = xSemaphoreCreateMutex();
    s_wake_cb = on_wakeword;
    s_mic_cb = on_mic_pcm;
    s_playlist = heap_caps_calloc(VOCAT_MEDIA_MAX_PLAYLIST, sizeof(vocat_media_track_t),
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_aec_ref_rb = heap_caps_calloc(AEC_REF_RB_SIZE, sizeof(int16_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    vocat_config_t cfg;
    vocat_config_get(&cfg);
    s_media.volume = cfg.volume;

    vocat_audio_config_t acfg = {
        .sample_rate = VOCAT_AUDIO_DEFAULT_SAMPLE_RATE, /* 16 kHz mono */
        .channels = 1,
    };
    if (!vocat_hal_audio_init(&acfg)) {
        return ESP_FAIL;
    }
    vocat_hal_audio_set_volume(s_media.volume);

    xTaskCreatePinnedToCore(mic_wakeword_task, "vocat_mic_ww", 12288, NULL, 5, NULL, 0);
    return ESP_OK;
}

esp_err_t vocat_media_set_uri(const char *uri)
{
    if (!uri) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_audio_mux, portMAX_DELAY);
    strlcpy(s_media.uri, uri, sizeof(s_media.uri));
    fallback_title_from_uri(uri, s_media.title, sizeof(s_media.title));
    if (s_playlist) {
        strlcpy(s_playlist[0].uri, uri, sizeof(s_playlist[0].uri));
        strlcpy(s_playlist[0].title, s_media.title, sizeof(s_playlist[0].title));
        s_playlist_count = 1;
    }
    s_media.track_index = 0;
    s_media.track_count = 1;
    xSemaphoreGive(s_audio_mux);
    return ESP_OK;
}

esp_err_t vocat_media_play(void)
{
    vocat_media_stop();
    xSemaphoreTake(s_audio_mux, portMAX_DELAY);
    if (!s_media.uri[0]) {
        xSemaphoreGive(s_audio_mux);
        return ESP_ERR_INVALID_STATE;
    }
    s_stop_requested = false;
    s_track_jump_req = false;
    s_voice_ducked = false;
    bool is_http = (strncmp(s_media.uri, "http://", 7) == 0 ||
                    strncmp(s_media.uri, "https://", 8) == 0);
    BaseType_t ok;
    /* minimp3 allocates ~15.4 KB mp3dec_scratch_t on stack -> 32 KB stack in PSRAM for HTTP streams
     * so media playback NEVER fails when internal SRAM is tight during an active voice session! */
    if (is_http) {
        ok = xTaskCreatePinnedToCoreWithCaps(media_player_task, "vocat_media", 32768, NULL, 3,
                                             &s_player_task, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    } else {
        ok = xTaskCreatePinnedToCore(media_player_task, "vocat_media", 28672, NULL, 3,
                                     &s_player_task, 1);
    }
    if (ok != pdPASS) {
        s_player_task = NULL;
        s_media.state = VOCAT_MEDIA_STOPPED;
        char emsg[128];
        snprintf(emsg, sizeof(emsg), "Media-Task konnte nicht gestartet werden (RAM: %u B frei)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        ESP_LOGE(TAG, "%s", emsg);
        vocat_diag_report_error("MEDIA", "MEDIA_OOM", "SPEICHER KNAPP", emsg, true, 6000);
        xSemaphoreGive(s_audio_mux);
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(s_audio_mux);
    return ESP_OK;
}

esp_err_t vocat_media_play_uri(const char *uri)
{
    return vocat_media_play_uri_titled(uri, NULL);
}

esp_err_t vocat_media_play_uri_titled(const char *uri, const char *title)
{
    if (!uri || !uri[0]) return ESP_ERR_INVALID_ARG;
    vocat_media_track_t tr = {0};
    strlcpy(tr.uri, uri, sizeof(tr.uri));
    if (title && title[0]) {
        strlcpy(tr.title, title, sizeof(tr.title));
    } else {
        fallback_title_from_uri(uri, tr.title, sizeof(tr.title));
    }
    return vocat_media_play_playlist(&tr, 1, 0);
}

esp_err_t vocat_media_play_playlist(const vocat_media_track_t *tracks, size_t count, size_t start_idx)
{
    if (!tracks || count == 0) return ESP_ERR_INVALID_ARG;
    if (count > VOCAT_MEDIA_MAX_PLAYLIST) count = VOCAT_MEDIA_MAX_PLAYLIST;
    if (start_idx >= count) start_idx = 0;

    vocat_media_stop();
    xSemaphoreTake(s_audio_mux, portMAX_DELAY);
    if (s_playlist) {
        memcpy(s_playlist, tracks, count * sizeof(vocat_media_track_t));
        for (size_t i = 0; i < count; ++i) {
            if (!s_playlist[i].title[0]) {
                fallback_title_from_uri(s_playlist[i].uri, s_playlist[i].title, sizeof(s_playlist[i].title));
            }
        }
        s_playlist_count = count;
    } else {
        s_playlist_count = 0;
    }
    s_media.track_index = (uint16_t)start_idx;
    s_media.track_count = (uint16_t)count;
    strlcpy(s_media.uri, tracks[start_idx].uri, sizeof(s_media.uri));
    if (tracks[start_idx].title[0]) {
        strlcpy(s_media.title, tracks[start_idx].title, sizeof(s_media.title));
    } else {
        fallback_title_from_uri(tracks[start_idx].uri, s_media.title, sizeof(s_media.title));
    }
    xSemaphoreGive(s_audio_mux);
    return vocat_media_play();
}

esp_err_t vocat_media_set_paused(bool paused)
{
    bool need_start = false;
    vocat_media_state_t next_st = VOCAT_MEDIA_STOPPED;
    char title[64] = {0};

    xSemaphoreTake(s_audio_mux, portMAX_DELAY);
    if (paused) {
        s_voice_ducked = false;
        if (s_media.state == VOCAT_MEDIA_PLAYING) {
            s_media.state = VOCAT_MEDIA_PAUSED;
        }
    } else {
        if (s_media.state == VOCAT_MEDIA_PAUSED) {
            s_media.state = VOCAT_MEDIA_PLAYING;
        } else if (s_media.state == VOCAT_MEDIA_STOPPED && s_media.uri[0]) {
            need_start = true;
        }
    }
    next_st = s_media.state;
    strlcpy(title, s_media.title, sizeof(title));
    xSemaphoreGive(s_audio_mux);

    if (need_start) {
        return vocat_media_play();
    }
    if (next_st == VOCAT_MEDIA_PAUSED) {
        vocat_display_set_audio_level(0.0f);
        if (!s_realtime_active) vocat_display_set_mood(VOCAT_UI_PLAYING_MEDIA, "PAUSE");
    } else if (next_st == VOCAT_MEDIA_PLAYING) {
        if (!s_realtime_active) vocat_display_set_mood(VOCAT_UI_PLAYING_MEDIA, title[0] ? title : "PLAYING MEDIA");
    }
    return ESP_OK;
}

esp_err_t vocat_media_voice_duck(bool duck)
{
    if (!s_audio_mux) return ESP_OK;
    xSemaphoreTake(s_audio_mux, portMAX_DELAY);
    if (duck) {
        if (s_media.state == VOCAT_MEDIA_PLAYING) {
            s_voice_ducked = true;
            ESP_LOGI(TAG, "Media auto-paused (ducked) for voice session");
        }
    } else if (s_voice_ducked) {
        s_voice_ducked = false;
        ESP_LOGI(TAG, "Media resumed after voice session");
    }
    xSemaphoreGive(s_audio_mux);
    return ESP_OK;
}

esp_err_t vocat_media_pause(void)
{
    bool currently_playing = false;
    xSemaphoreTake(s_audio_mux, portMAX_DELAY);
    currently_playing = (s_media.state == VOCAT_MEDIA_PLAYING);
    xSemaphoreGive(s_audio_mux);
    return vocat_media_set_paused(currently_playing);
}

esp_err_t vocat_media_next(void)
{
    bool need_start = false;
    xSemaphoreTake(s_audio_mux, portMAX_DELAY);
    if (s_playlist_count == 0 || !s_playlist) {
        xSemaphoreGive(s_audio_mux);
        return ESP_ERR_INVALID_STATE;
    }
    size_t target = (s_media.track_index + 1U) % s_playlist_count;
    if (s_player_task != NULL) {
        s_track_jump_idx = target;
        s_track_jump_req = true;
        if (s_media.state == VOCAT_MEDIA_PAUSED) s_media.state = VOCAT_MEDIA_PLAYING;
    } else {
        s_media.track_index = (uint16_t)target;
        strlcpy(s_media.uri, s_playlist[target].uri, sizeof(s_media.uri));
        strlcpy(s_media.title, s_playlist[target].title, sizeof(s_media.title));
        need_start = true;
    }
    xSemaphoreGive(s_audio_mux);
    return need_start ? vocat_media_play() : ESP_OK;
}

esp_err_t vocat_media_prev(void)
{
    bool need_start = false;
    xSemaphoreTake(s_audio_mux, portMAX_DELAY);
    if (s_playlist_count == 0 || !s_playlist) {
        xSemaphoreGive(s_audio_mux);
        return ESP_ERR_INVALID_STATE;
    }
    size_t target = s_media.track_index;
    if (s_media.position_sec <= 4 && s_playlist_count > 1) {
        target = (s_media.track_index > 0) ? (s_media.track_index - 1U) : (s_playlist_count - 1U);
    }
    if (s_player_task != NULL) {
        s_track_jump_idx = target;
        s_track_jump_req = true;
        if (s_media.state == VOCAT_MEDIA_PAUSED) s_media.state = VOCAT_MEDIA_PLAYING;
    } else {
        s_media.track_index = (uint16_t)target;
        strlcpy(s_media.uri, s_playlist[target].uri, sizeof(s_media.uri));
        strlcpy(s_media.title, s_playlist[target].title, sizeof(s_media.title));
        need_start = true;
    }
    xSemaphoreGive(s_audio_mux);
    return need_start ? vocat_media_play() : ESP_OK;
}

esp_err_t vocat_media_stop(void)
{
    s_stop_requested = true;
    s_track_jump_req = false;
    s_voice_ducked = false;
    for (int i = 0; i < 40 && s_player_task != NULL; ++i) {
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    return ESP_OK;
}

void vocat_media_set_volume(uint8_t percent)
{
    if (percent > 100) percent = 100;
    s_media.volume = percent;
    if (!s_media.muted) {
        vocat_hal_audio_set_volume(percent);
    }
}

uint8_t vocat_media_get_volume(void) { return s_media.volume; }

void vocat_media_set_mute(bool muted)
{
    s_media.muted = muted;
    vocat_hal_audio_set_volume(muted ? 0 : s_media.volume);
}

bool vocat_media_get_mute(void) { return s_media.muted; }

void vocat_media_get_status(vocat_media_status_t *out)
{
    if (!out) return;
    if (!s_audio_mux) {
        *out = s_media;
        return;
    }
    xSemaphoreTake(s_audio_mux, portMAX_DELAY);
    *out = s_media;
    xSemaphoreGive(s_audio_mux);
}

void vocat_audio_set_realtime_active(bool active)
{
    s_realtime_active = active;
    if (!active) {
        s_ai_speaking = false;
        s_echo_tail_until_ms = 0;
        s_aec_ref_tail = s_aec_ref_head;
        vocat_wakeword_reset();
    }
}

void vocat_audio_set_ai_speaking(bool speaking)
{
    if (speaking && !s_ai_speaking) {
        s_ai_speak_start_ms = vocat_hal_millis();
    } else if (!speaking && s_ai_speaking) {
        s_echo_tail_until_ms = vocat_hal_millis() + 220U;
    }
    s_ai_speaking = speaking;
}
