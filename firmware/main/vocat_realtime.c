#include "vocat_realtime.h"
#include "vocat_audio.h"
#include "vocat_battery.h"
#include "vocat_config.h"
#include "vocat_diag.h"
#include "vocat_display.h"
#include "vocat_hal.h"
#include "vocat_net.h"
#include "vocat_time.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "lwip/tcp.h"
#include "mbedtls/base64.h"

static const char *TAG = "vocat_rt";

#define RT_RX_BUF_MAX    (192 * 1024)
#define RT_MIC_RB_SIZE   16384  /* ~1.0 sec @ 16 kHz mono in PSRAM */
#define RT_MIC_RB_MASK   (RT_MIC_RB_SIZE - 1)
#define RT_SPK_RB_SIZE   262144 /* ~10.9 sec @ 24 kHz mono (512 KB) in PSRAM */
#define RT_SPK_RB_MASK   (RT_SPK_RB_SIZE - 1)
#define RT_TX_BATCH_16K  1536   /* 96 ms @ 16 kHz -> 2304 samples @ 24 kHz */
#define RT_TX_PCM_MAX    3072
#define RT_TX_JSON_MAX   8192
#define RT_IDLE_TIMEOUT_MS 30000U /* Auto-close voice session after 30 s of inactivity */

#define RT_IO_WANT_RETRY (-2)

typedef struct {
    bool       is_tls;
    esp_tls_t *tls;
    int        sockfd;
} rt_conn_t;

static volatile bool s_active = false;
static volatile bool s_stop_req = false;
static volatile bool s_mic_muted = false;
static volatile uint32_t s_last_activity_ms = 0;
static volatile bool s_turn_busy = false;
static volatile bool s_close_after_reply = false;
static volatile bool s_close_wait_audio_drain = false;
static volatile bool s_barge_in_cancel_req = false;
static volatile uint32_t s_barge_in_suppress_until_ms = 0;
static bool          s_pending_response_create = false;
static char          s_wakeup_prompt[256] = {0};
static TaskHandle_t  s_rt_task = NULL;

/* PSRAM audio & WebSocket buffers */
static int16_t          *s_mic_rb = NULL;
static volatile uint32_t s_mic_head = 0;
static volatile uint32_t s_mic_tail = 0;

static int16_t          *s_spk_rb = NULL;
static volatile uint32_t s_spk_head = 0;
static volatile uint32_t s_spk_tail = 0;
static volatile bool     s_spk_flush_req = false;
static volatile bool     s_spk_playing = false;

static void rt_spk_enqueue_24k(const int16_t *pcm_24k, size_t samples)
{
    if (!s_spk_rb || !pcm_24k || samples == 0) return;
    /* Wait briefly only if PSRAM 10.9s buffer is completely full */
    size_t off = 0;
    while (off < samples && !s_stop_req && !s_spk_flush_req) {
        uint32_t head = s_spk_head;
        uint32_t tail = s_spk_tail;
        uint32_t free_sp = (RT_SPK_RB_SIZE - 1) - ((head - tail) & RT_SPK_RB_MASK);
        if (free_sp == 0) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        size_t n = samples - off;
        if (n > free_sp) n = free_sp;
        for (size_t i = 0; i < n; ++i) {
            s_spk_rb[(head + i) & RT_SPK_RB_MASK] = pcm_24k[off + i];
        }
        s_spk_head = (head + (uint32_t)n) & RT_SPK_RB_MASK;
        off += n;
    }
}

static void rt_spk_task(void *arg)
{
    (void)arg;
    int16_t chunk[960]; /* 40 ms @ 24 kHz */
    while (1) {
        if (s_spk_flush_req) {
            s_spk_tail = s_spk_head;
            s_spk_flush_req = false;
            if (s_spk_playing) {
                s_spk_playing = false;
                vocat_audio_set_ai_speaking(false);
                vocat_display_set_audio_level(0.0f);
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        uint32_t head = s_spk_head;
        uint32_t tail = s_spk_tail;
        uint32_t avail = (head - tail) & RT_SPK_RB_MASK;
        if (avail == 0) {
            if (s_spk_playing) {
                s_spk_playing = false;
                vocat_audio_set_ai_speaking(false);
                vocat_display_set_audio_level(0.0f);
                if (s_active && !s_turn_busy) {
                    vocat_display_set_mood(VOCAT_UI_LISTENING, "Listening...");
                }
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (!s_spk_playing) {
            s_spk_playing = true;
            vocat_audio_set_ai_speaking(true);
            if (s_active) {
                vocat_display_set_mood(VOCAT_UI_SPEAKING, "Speaking...");
            }
        }
        size_t n = (avail > 960) ? 960 : avail;
        for (size_t i = 0; i < n; ++i) {
            chunk[i] = s_spk_rb[(tail + i) & RT_SPK_RB_MASK];
        }
        s_spk_tail = (tail + (uint32_t)n) & RT_SPK_RB_MASK;
        vocat_audio_play_pcm_24k_mono(chunk, n);
        s_last_activity_ms = vocat_hal_millis();
    }
}

static char    *s_rx_buf = NULL;
static int16_t *s_dec_pcm = NULL;
static int16_t *s_batch_16k = NULL;
static int16_t *s_up_pcm = NULL;
static char    *s_b64_buf = NULL;
static char    *s_tx_json = NULL;

/* =========================================================================
 * URL Parser & Dual Transport (wss:// via esp_tls + ws:// via plain TCP)
 * ========================================================================= */

static bool parse_ws_url(const char *url, bool *is_tls,
                         char *host, size_t host_sz, int *port,
                         char *path, size_t path_sz)
{
    if (!url || !url[0]) {
        url = "wss://api.openai.com/v1/realtime";
    }

    const char *p = url;
    if (strncmp(p, "wss://", 6) == 0) {
        *is_tls = true;
        *port = 443;
        p += 6;
    } else if (strncmp(p, "ws://", 5) == 0) {
        *is_tls = false;
        *port = 80;
        p += 5;
    } else {
        *is_tls = true;
        *port = 443;
    }

    const char *slash = strchr(p, '/');
    const char *host_end = slash ? slash : (p + strlen(p));
    const char *colon = memchr(p, ':', (size_t)(host_end - p));

    size_t hlen = colon ? (size_t)(colon - p) : (size_t)(host_end - p);
    if (hlen == 0 || hlen >= host_sz) return false;
    memcpy(host, p, hlen);
    host[hlen] = '\0';

    if (colon) {
        int parsed = atoi(colon + 1);
        if (parsed > 0 && parsed <= 65535) *port = parsed;
    }

    if (slash) {
        strlcpy(path, slash, path_sz);
    } else {
        strlcpy(path, "/v1/realtime", path_sz);
    }
    return true;
}

static bool rt_connect(rt_conn_t *c, bool is_tls, const char *host, int port)
{
    memset(c, 0, sizeof(*c));
    c->is_tls = is_tls;
    c->sockfd = -1;

    if (is_tls) {
        c->tls = esp_tls_init();
        if (!c->tls) return false;
        esp_tls_cfg_t tls_cfg = {
            .crt_bundle_attach = esp_crt_bundle_attach,
            .timeout_ms = 15000,
        };
        if (esp_tls_conn_new_sync(host, (int)strlen(host), port, &tls_cfg, c->tls) != 1) {
            esp_tls_conn_destroy(c->tls);
            c->tls = NULL;
            return false;
        }
        esp_tls_get_conn_sockfd(c->tls, &c->sockfd);
        return true;
    }

    /* Plain TCP (ws://) for local LAN Realtime replacement server */
    char port_s[12];
    snprintf(port_s, sizeof(port_s), "%d", port);
    struct addrinfo hints = {
        .ai_family = AF_INET,
        .ai_socktype = SOCK_STREAM,
    };
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port_s, &hints, &res) != 0 || !res) {
        ESP_LOGE(TAG, "DNS lookup failed for %s", host);
        return false;
    }

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        return false;
    }
    struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
        ESP_LOGE(TAG, "TCP connect failed to %s:%d (errno=%d)", host, port, errno);
        close(fd);
        freeaddrinfo(res);
        return false;
    }
    freeaddrinfo(res);
    c->sockfd = fd;
    return true;
}

static void rt_close(rt_conn_t *c)
{
    if (c->is_tls) {
        if (c->tls) {
            esp_tls_conn_destroy(c->tls);
            c->tls = NULL;
        }
    } else if (c->sockfd >= 0) {
        close(c->sockfd);
    }
    c->sockfd = -1;
}

static ssize_t rt_write_once(rt_conn_t *c, const uint8_t *buf, size_t len)
{
    if (c->is_tls) {
        ssize_t r = esp_tls_conn_write(c->tls, buf, len);
        if (r == ESP_TLS_ERR_SSL_WANT_WRITE || r == ESP_TLS_ERR_SSL_WANT_READ || r == 0) {
            return RT_IO_WANT_RETRY;
        }
        return r;
    }
    ssize_t r = send(c->sockfd, buf, len, 0);
    if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        return RT_IO_WANT_RETRY;
    }
    return r;
}

static ssize_t rt_read_once(rt_conn_t *c, uint8_t *buf, size_t len)
{
    if (c->is_tls) {
        ssize_t r = esp_tls_conn_read(c->tls, buf, len);
        if (r == ESP_TLS_ERR_SSL_WANT_READ || r == ESP_TLS_ERR_SSL_WANT_WRITE) {
            return RT_IO_WANT_RETRY;
        }
        return r;
    }
    ssize_t r = recv(c->sockfd, buf, len, 0);
    if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        return RT_IO_WANT_RETRY;
    }
    return r;
}

static ssize_t rt_bytes_avail(rt_conn_t *c)
{
    return c->is_tls ? esp_tls_get_bytes_avail(c->tls) : 0;
}

static bool rt_write_all(rt_conn_t *c, const uint8_t *buf, size_t len)
{
    size_t sent = 0;
    uint32_t deadline = vocat_hal_millis() + 8000;
    while (sent < len && !s_stop_req) {
        ssize_t r = rt_write_once(c, buf + sent, len - sent);
        if (r > 0) {
            sent += (size_t)r;
            deadline = vocat_hal_millis() + 8000;
        } else if (r == RT_IO_WANT_RETRY) {
            if (vocat_hal_millis() > deadline) {
                ESP_LOGE(TAG, "WS write timeout");
                return false;
            }
            vTaskDelay(pdMS_TO_TICKS(5));
        } else {
            ESP_LOGE(TAG, "WS write failed: %d (errno=%d)", (int)r, errno);
            return false;
        }
    }
    return sent == len;
}

static bool rt_read_exact(rt_conn_t *c, uint8_t *buf, size_t len)
{
    size_t got = 0;
    uint32_t deadline = vocat_hal_millis() + 8000;
    while (got < len && !s_stop_req) {
        ssize_t r = rt_read_once(c, buf + got, len - got);
        if (r > 0) {
            got += (size_t)r;
            deadline = vocat_hal_millis() + 8000;
        } else if (r == RT_IO_WANT_RETRY) {
            if (vocat_hal_millis() > deadline) {
                ESP_LOGE(TAG, "WS read timeout");
                return false;
            }
            vTaskDelay(pdMS_TO_TICKS(5));
        } else {
            return false;
        }
    }
    return got == len;
}

/* =========================================================================
 * Single-Threaded RFC6455 WebSocket Framing
 * ========================================================================= */

static bool ws_send_frame(rt_conn_t *c, uint8_t opcode, const uint8_t *payload, size_t len)
{
    uint8_t hdr[14];
    size_t hlen = 0;
    hdr[hlen++] = (uint8_t)(0x80 | (opcode & 0x0F)); /* FIN + opcode */

    if (len <= 125) {
        hdr[hlen++] = (uint8_t)(0x80 | len);
    } else if (len <= 65535) {
        hdr[hlen++] = 0x80 | 126;
        hdr[hlen++] = (uint8_t)((len >> 8) & 0xFF);
        hdr[hlen++] = (uint8_t)(len & 0xFF);
    } else {
        hdr[hlen++] = 0x80 | 127;
        for (int i = 7; i >= 0; --i) {
            hdr[hlen++] = (uint8_t)((len >> (i * 8)) & 0xFF);
        }
    }

    uint8_t mask[4];
    esp_fill_random(mask, 4);
    memcpy(hdr + hlen, mask, 4);
    hlen += 4;

    if (!rt_write_all(c, hdr, hlen)) return false;
    if (len == 0) return true;

    uint8_t chunk[1024];
    size_t off = 0;
    while (off < len) {
        size_t n = (len - off > sizeof(chunk)) ? sizeof(chunk) : (len - off);
        for (size_t i = 0; i < n; ++i) {
            chunk[i] = payload[off + i] ^ mask[(off + i) & 3];
        }
        if (!rt_write_all(c, chunk, n)) return false;
        off += n;
    }
    return true;
}

static bool ws_send_text(rt_conn_t *c, const char *json)
{
    if (!c || !json) return false;
    return ws_send_frame(c, 0x01, (const uint8_t *)json, strlen(json));
}

/* =========================================================================
 * OpenAI Realtime Protocol Handlers
 * ========================================================================= */

static bool send_session_update(rt_conn_t *c)
{
    vocat_config_t *cfg = malloc(sizeof(vocat_config_t));
    if (!cfg) return false;
    vocat_config_get(cfg);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "session.update");

    cJSON *session = cJSON_AddObjectToObject(root, "session");
    cJSON_AddStringToObject(session, "type", "realtime");
    cJSON_AddStringToObject(session, "instructions", cfg->system_prompt);

    cJSON *audio = cJSON_AddObjectToObject(session, "audio");
    cJSON *input = cJSON_AddObjectToObject(audio, "input");
    cJSON *in_fmt = cJSON_AddObjectToObject(input, "format");
    cJSON_AddStringToObject(in_fmt, "type", "audio/pcm");
    cJSON_AddNumberToObject(in_fmt, "rate", 24000);

    cJSON *vad = cJSON_AddObjectToObject(input, "turn_detection");
    cJSON_AddStringToObject(vad, "type", "server_vad");
    cJSON_AddNumberToObject(vad, "threshold", 0.5);
    cJSON_AddNumberToObject(vad, "silence_duration_ms", 600);

    cJSON *output = cJSON_AddObjectToObject(audio, "output");
    cJSON *out_fmt = cJSON_AddObjectToObject(output, "format");
    cJSON_AddStringToObject(out_fmt, "type", "audio/pcm");
    cJSON_AddNumberToObject(out_fmt, "rate", 24000);
    cJSON_AddStringToObject(output, "voice", cfg->openai_voice);

    /* Expose local VoCat display & media tools to Realtime AI (OpenAI or local server) */
    cJSON *tools = cJSON_AddArrayToObject(session, "tools");
    {
        cJSON *t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "type", "function");
        cJSON_AddStringToObject(t, "name", "display_show_image");
        cJSON_AddStringToObject(t, "description", "Display an image from an HTTP/HTTPS URL on VoCat's round screen");
        cJSON *p = cJSON_AddObjectToObject(t, "parameters");
        cJSON_AddStringToObject(p, "type", "object");
        cJSON *props = cJSON_AddObjectToObject(p, "properties");
        cJSON *u = cJSON_AddObjectToObject(props, "url");
        cJSON_AddStringToObject(u, "type", "string");
        cJSON *cap = cJSON_AddObjectToObject(props, "caption");
        cJSON_AddStringToObject(cap, "type", "string");
        cJSON *req = cJSON_AddArrayToObject(p, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("url"));
        cJSON_AddItemToArray(tools, t);
    }
    {
        cJSON *t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "type", "function");
        cJSON_AddStringToObject(t, "name", "display_clear");
        cJSON_AddStringToObject(t, "description", "Clear any presented image and return to VoCat face");
        cJSON *p = cJSON_AddObjectToObject(t, "parameters");
        cJSON_AddStringToObject(p, "type", "object");
        cJSON_AddObjectToObject(p, "properties");
        cJSON_AddItemToArray(tools, t);
    }
    {
        cJSON *t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "type", "function");
        cJSON_AddStringToObject(t, "name", "media_play_url");
        cJSON_AddStringToObject(t, "description", "Play an HTTP/HTTPS MP3 or WAV audio URL on VoCat's speaker (e.g. a local UPnP/DLNA track URL returned by upnp_search_audio or upnp_browse)");
        cJSON *p = cJSON_AddObjectToObject(t, "parameters");
        cJSON_AddStringToObject(p, "type", "object");
        cJSON *props = cJSON_AddObjectToObject(p, "properties");
        cJSON *u = cJSON_AddObjectToObject(props, "url");
        cJSON_AddStringToObject(u, "type", "string");
        cJSON *tl = cJSON_AddObjectToObject(props, "title");
        cJSON_AddStringToObject(tl, "type", "string");
        cJSON *cs = cJSON_AddObjectToObject(props, "close_session");
        cJSON_AddStringToObject(cs, "type", "boolean");
        cJSON *req = cJSON_AddArrayToObject(p, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("url"));
        cJSON_AddItemToArray(tools, t);
    }
    {
        cJSON *t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "type", "function");
        cJSON_AddStringToObject(t, "name", "end_session");
        cJSON_AddStringToObject(t, "description", "Actively close/end the current voice session and stop listening. Call right after starting media/radio playback or when the user says goodbye / 'danke, das wars'. Set immediate=true to close right away without speaking, or false (default) to close automatically right after your brief farewell reply.");
        cJSON *p = cJSON_AddObjectToObject(t, "parameters");
        cJSON_AddStringToObject(p, "type", "object");
        cJSON *props = cJSON_AddObjectToObject(p, "properties");
        cJSON *imm = cJSON_AddObjectToObject(props, "immediate");
        cJSON_AddStringToObject(imm, "type", "boolean");
        cJSON_AddItemToArray(tools, t);
    }
    {
        cJSON *t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "type", "function");
        cJSON_AddStringToObject(t, "name", "device_status");
        cJSON_AddStringToObject(t, "description", "Get VoCat's own current status: currently playing/paused media title & track, active image caption, Wi-Fi SSID & IP, volume, brightness, mic mute, wakeword, idle sleep mode, and active timers");
        cJSON *p = cJSON_AddObjectToObject(t, "parameters");
        cJSON_AddStringToObject(p, "type", "object");
        cJSON_AddObjectToObject(p, "properties");
        cJSON_AddItemToArray(tools, t);
    }
    {
        cJSON *t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "type", "function");
        cJSON_AddStringToObject(t, "name", "media_control");
        cJSON_AddStringToObject(t, "description", "Control media playback: action must be one of pause, resume, next, prev, stop, louder, quieter");
        cJSON *p = cJSON_AddObjectToObject(t, "parameters");
        cJSON_AddStringToObject(p, "type", "object");
        cJSON *props = cJSON_AddObjectToObject(p, "properties");
        cJSON *act = cJSON_AddObjectToObject(props, "action");
        cJSON_AddStringToObject(act, "type", "string");
        cJSON *req = cJSON_AddArrayToObject(p, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("action"));
        cJSON_AddItemToArray(tools, t);
    }
    {
        cJSON *t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "type", "function");
        cJSON_AddStringToObject(t, "name", "media_set_volume");
        cJSON_AddStringToObject(t, "description", "Set speaker volume (0-100)");
        cJSON *p = cJSON_AddObjectToObject(t, "parameters");
        cJSON_AddStringToObject(p, "type", "object");
        cJSON *props = cJSON_AddObjectToObject(p, "properties");
        cJSON *v = cJSON_AddObjectToObject(props, "percent");
        cJSON_AddStringToObject(v, "type", "integer");
        cJSON *req = cJSON_AddArrayToObject(p, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("percent"));
        cJSON_AddItemToArray(tools, t);
    }
    {
        cJSON *t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "type", "function");
        cJSON_AddStringToObject(t, "name", "time_now");
        cJSON_AddStringToObject(t, "description", "Get current local date, time, weekday, timezone and active timers/alarms");
        cJSON *p = cJSON_AddObjectToObject(t, "parameters");
        cJSON_AddStringToObject(p, "type", "object");
        cJSON *props = cJSON_AddObjectToObject(p, "properties");
        cJSON *inc = cJSON_AddObjectToObject(props, "include_timers");
        cJSON_AddStringToObject(inc, "type", "boolean");
        cJSON_AddItemToArray(tools, t);
    }
    {
        cJSON *t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "type", "function");
        cJSON_AddStringToObject(t, "name", "timer_schedule");
        cJSON_AddStringToObject(t, "description", "Schedule a countdown timer (duration_seconds) or clock alarm/wakeup (at='HH:MM' or ISO). action: alarm|wakeup|alarm_and_wakeup; repeat: none|daily|weekdays");
        cJSON *p = cJSON_AddObjectToObject(t, "parameters");
        cJSON_AddStringToObject(p, "type", "object");
        cJSON *props = cJSON_AddObjectToObject(p, "properties");
        cJSON_AddStringToObject(cJSON_AddObjectToObject(props, "duration_seconds"), "type", "integer");
        cJSON_AddStringToObject(cJSON_AddObjectToObject(props, "at"), "type", "string");
        cJSON_AddStringToObject(cJSON_AddObjectToObject(props, "label"), "type", "string");
        cJSON_AddStringToObject(cJSON_AddObjectToObject(props, "action"), "type", "string");
        cJSON_AddStringToObject(cJSON_AddObjectToObject(props, "wakeup_prompt"), "type", "string");
        cJSON_AddStringToObject(cJSON_AddObjectToObject(props, "repeat"), "type", "string");
        cJSON_AddItemToArray(tools, t);
    }
    {
        cJSON *t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "type", "function");
        cJSON_AddStringToObject(t, "name", "timer_manage");
        cJSON_AddStringToObject(t, "description", "List, cancel, cancel_all, or stop_alarm for VoCat timers/alarms");
        cJSON *p = cJSON_AddObjectToObject(t, "parameters");
        cJSON_AddStringToObject(p, "type", "object");
        cJSON *props = cJSON_AddObjectToObject(p, "properties");
        cJSON_AddStringToObject(cJSON_AddObjectToObject(props, "op"), "type", "string");
        cJSON_AddStringToObject(cJSON_AddObjectToObject(props, "id"), "type", "string");
        cJSON_AddStringToObject(cJSON_AddObjectToObject(props, "label"), "type", "string");
        cJSON *req = cJSON_AddArrayToObject(p, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("op"));
        cJSON_AddItemToArray(tools, t);
    }

    free(cfg);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!out) return false;
    bool ok = ws_send_text(c, out);
    free(out);
    return ok;
}

static esp_err_t play_media_from_json(cJSON *args)
{
    if (!args) return ESP_ERR_INVALID_ARG;
    cJSON *pl = cJSON_GetObjectItem(args, "playlist");
    if (cJSON_IsArray(pl) && cJSON_GetArraySize(pl) > 0) {
        int n = cJSON_GetArraySize(pl);
        if (n > VOCAT_MEDIA_MAX_PLAYLIST) n = VOCAT_MEDIA_MAX_PLAYLIST;
        vocat_media_track_t *tracks = heap_caps_calloc((size_t)n, sizeof(vocat_media_track_t),
                                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!tracks) return ESP_ERR_NO_MEM;
        size_t valid = 0;
        for (int i = 0; i < n; ++i) {
            cJSON *it = cJSON_GetArrayItem(pl, i);
            const char *u = cJSON_IsString(it) ? it->valuestring : cJSON_GetStringValue(cJSON_GetObjectItem(it, "url"));
            const char *t = cJSON_IsObject(it) ? cJSON_GetStringValue(cJSON_GetObjectItem(it, "title")) : NULL;
            if (u && u[0]) {
                strlcpy(tracks[valid].uri, u, sizeof(tracks[valid].uri));
                if (t && t[0]) strlcpy(tracks[valid].title, t, sizeof(tracks[valid].title));
                valid++;
            }
        }
        cJSON *si = cJSON_GetObjectItem(args, "start_index");
        size_t start_idx = (cJSON_IsNumber(si) && si->valueint >= 0) ? (size_t)si->valueint : 0;
        esp_err_t err = valid > 0 ? vocat_media_play_playlist(tracks, valid, start_idx) : ESP_ERR_INVALID_ARG;
        free(tracks);
        return err;
    }
    const char *url = cJSON_GetStringValue(cJSON_GetObjectItem(args, "url"));
    const char *title = cJSON_GetStringValue(cJSON_GetObjectItem(args, "title"));
    return (url && url[0]) ? vocat_media_play_uri_titled(url, title) : ESP_ERR_INVALID_ARG;
}

static void handle_function_call(rt_conn_t *c, const char *call_id, const char *name, const char *args_str)
{
    if (!call_id || !name) return;
    ESP_LOGI(TAG, "Realtime tool call: %s(%s)", name, args_str ? args_str : "");

    cJSON *args = args_str ? cJSON_Parse(args_str) : NULL;
    char result_msg[768] = "{\"ok\":true}";

    if (strcmp(name, "display_show_image") == 0 && args) {
        const char *url = cJSON_GetStringValue(cJSON_GetObjectItem(args, "url"));
        const char *cap = cJSON_GetStringValue(cJSON_GetObjectItem(args, "caption"));
        esp_err_t err = url ? vocat_display_show_image_url(url, cap, 30) : ESP_ERR_INVALID_ARG;
        snprintf(result_msg, sizeof(result_msg), "{\"ok\":%s,\"err\":\"%s\"}",
                 err == ESP_OK ? "true" : "false", esp_err_to_name(err));
    } else if (strcmp(name, "display_clear") == 0) {
        vocat_display_clear_image();
        snprintf(result_msg, sizeof(result_msg), "{\"ok\":true}");
    } else if (strcmp(name, "media_play_url") == 0 && args) {
        esp_err_t err = play_media_from_json(args);
        cJSON *j_close = cJSON_GetObjectItem(args, "close_session");
        bool close_after = (err == ESP_OK) && cJSON_IsBool(j_close) && cJSON_IsTrue(j_close);
        if (close_after) {
            s_close_after_reply = true;
            ESP_LOGI(TAG, "media_play_url(close_session=true) -> will end voice session after reply");
        }
        snprintf(result_msg, sizeof(result_msg), "{\"ok\":%s%s}",
                 err == ESP_OK ? "true" : "false",
                 close_after ? ",\"closing_session\":true" : "");
    } else if (strcmp(name, "end_session") == 0) {
        cJSON *j_imm = args ? cJSON_GetObjectItem(args, "immediate") : NULL;
        bool immediate = cJSON_IsBool(j_imm) && cJSON_IsTrue(j_imm);
        if (immediate) {
            ESP_LOGI(TAG, "LLM tool end_session(immediate=true) -> closing voice session now");
            if (args) cJSON_Delete(args);
            s_stop_req = true;
            return;
        }
        s_close_after_reply = true;
        ESP_LOGI(TAG, "LLM tool end_session -> will close voice session after brief farewell");
        snprintf(result_msg, sizeof(result_msg),
                 "{\"ok\":true,\"closing\":true,\"note\":\"Session closes automatically right after your brief farewell.\"}");
    } else if (strcmp(name, "media_control") == 0 && args) {
        const char *act = cJSON_GetStringValue(cJSON_GetObjectItem(args, "action"));
        cJSON *j_close = cJSON_GetObjectItem(args, "close_session");
        bool close_after = cJSON_IsBool(j_close) && cJSON_IsTrue(j_close);
        bool ok = true;
        if (!act) {
            ok = false;
        } else if (strcmp(act, "pause") == 0) {
            vocat_media_set_paused(true);
        } else if (strcmp(act, "resume") == 0 || strcmp(act, "play") == 0) {
            vocat_media_set_paused(false);
        } else if (strcmp(act, "next") == 0) {
            ok = (vocat_media_next() == ESP_OK);
        } else if (strcmp(act, "prev") == 0) {
            ok = (vocat_media_prev() == ESP_OK);
        } else if (strcmp(act, "stop") == 0) {
            vocat_media_stop();
        } else if (strcmp(act, "louder") == 0) {
            int v = (int)vocat_media_get_volume() + 15;
            if (v > 100) v = 100;
            vocat_media_set_volume((uint8_t)v);
        } else if (strcmp(act, "quieter") == 0) {
            int v = (int)vocat_media_get_volume() - 15;
            if (v < 5) v = 5;
            vocat_media_set_volume((uint8_t)v);
        } else {
            ok = false;
        }
        snprintf(result_msg, sizeof(result_msg), "{\"ok\":%s,\"action\":\"%s\",\"volume\":%u}",
                 ok ? "true" : "false", act ? act : "", (unsigned)vocat_media_get_volume());
        if (close_after) {
            ESP_LOGI(TAG, "Fast media_control(%s) -> closing voice session immediately", act ? act : "");
            if (args) cJSON_Delete(args);
            s_stop_req = true;
            return;
        }
    } else if (strcmp(name, "media_stop") == 0) {
        vocat_media_stop();
        snprintf(result_msg, sizeof(result_msg), "{\"ok\":true}");
    } else if (strcmp(name, "media_set_volume") == 0 && args) {
        cJSON *p = cJSON_GetObjectItem(args, "percent");
        if (cJSON_IsNumber(p)) {
            int vol = p->valueint;
            if (vol < 0) vol = 0;
            if (vol > 100) vol = 100;
            vocat_media_set_volume((uint8_t)vol);
        }
        snprintf(result_msg, sizeof(result_msg), "{\"ok\":true,\"volume\":%u}",
                 (unsigned)vocat_media_get_volume());
    } else if (strcmp(name, "device_status") == 0) {
        vocat_config_t *cfg = malloc(sizeof(vocat_config_t));
        vocat_media_status_t ms;
        vocat_media_get_status(&ms);
        char ip[32] = {0}, cap[96] = {0};
        vocat_net_get_ip(ip, sizeof(ip));
        vocat_display_get_image_caption(cap, sizeof(cap));
        vocat_net_state_t ns = vocat_net_get_state();
        const char *ns_s = (ns == VOCAT_NET_CONNECTED) ? "CONNECTED" :
                           (ns == VOCAT_NET_AP_SETUP)  ? "AP_SETUP" : "OFFLINE";
        const char *ms_s = (ms.state == VOCAT_MEDIA_PLAYING) ? "PLAYING" :
                           (ms.state == VOCAT_MEDIA_PAUSED)  ? "PAUSED" : "STOPPED";
        cJSON *st = cJSON_CreateObject();
        if (cfg) {
            vocat_config_get(cfg);
            cJSON_AddStringToObject(st, "device_name", cfg->device_name);
            cJSON_AddStringToObject(st, "wifi_ssid", cfg->wifi_ssid[0] ? cfg->wifi_ssid : (vocat_net_is_qemu() ? "QEMU-OpenETH" : ""));
            cJSON_AddBoolToObject(st, "wakeword_enabled", cfg->wakeword_enabled);
            cJSON_AddStringToObject(st, "idle_sleep_mode",
                                    cfg->idle_sleep_mode == 1 ? "off" : (cfg->idle_sleep_mode == 2 ? "never" : "clock"));
            cJSON_AddStringToObject(st, "timezone", cfg->timezone_name);
            free(cfg);
        }
        cJSON_AddStringToObject(st, "net_state", ns_s);
        cJSON_AddStringToObject(st, "ip", ip);
        cJSON_AddNumberToObject(st, "rssi", vocat_net_get_rssi());
        cJSON_AddStringToObject(st, "media_state", ms_s);
        cJSON_AddStringToObject(st, "media_title", ms.title);
        cJSON_AddNumberToObject(st, "track_num", ms.track_count ? (ms.track_index + 1) : 0);
        cJSON_AddNumberToObject(st, "track_count", ms.track_count);
        cJSON_AddNumberToObject(st, "position_sec", ms.position_sec);
        cJSON_AddNumberToObject(st, "volume", ms.volume);
        cJSON_AddBoolToObject(st, "speaker_muted", ms.muted);
        cJSON_AddNumberToObject(st, "brightness", vocat_display_get_brightness());
        cJSON_AddBoolToObject(st, "showing_image", vocat_display_is_showing_image());
        if (cap[0]) cJSON_AddStringToObject(st, "image_caption", cap);
        cJSON_AddBoolToObject(st, "mic_muted", s_mic_muted);
        cJSON_AddBoolToObject(st, "alarm_ringing", vocat_time_is_alarm_ringing());
        vocat_battery_status_t bat;
        vocat_battery_get_status(&bat);
        cJSON_AddBoolToObject(st, "battery_available", bat.available);
        if (bat.available) {
            cJSON_AddNumberToObject(st, "battery_percent", bat.percent);
            cJSON_AddBoolToObject(st, "battery_charging", bat.charging);
            cJSON_AddNumberToObject(st, "battery_voltage_mv", bat.voltage_mv);
            cJSON_AddNumberToObject(st, "battery_current_ma", bat.current_ma);
            if (bat.time_to_empty_min >= 0) {
                cJSON_AddNumberToObject(st, "battery_time_to_empty_min", bat.time_to_empty_min);
            }
            if (bat.time_to_full_min >= 0) {
                cJSON_AddNumberToObject(st, "battery_time_to_full_min", bat.time_to_full_min);
            }
        }
        vocat_diag_add_status_fields(st);
        char *js = cJSON_PrintUnformatted(st);
        cJSON_Delete(st);
        if (js) {
            strlcpy(result_msg, js, sizeof(result_msg));
            free(js);
        }
    } else if (strcmp(name, "time_now") == 0) {
        bool inc = true;
        if (args) {
            cJSON *j_inc = cJSON_GetObjectItem(args, "include_timers");
            if (cJSON_IsBool(j_inc)) inc = cJSON_IsTrue(j_inc);
        }
        cJSON *tr = vocat_time_build_now_json(inc);
        char *ts = cJSON_PrintUnformatted(tr);
        cJSON_Delete(tr);
        if (ts) {
            strlcpy(result_msg, ts, sizeof(result_msg));
            free(ts);
        }
    } else if (strcmp(name, "timer_schedule") == 0) {
        cJSON *tr = vocat_time_handle_schedule_json(args);
        char *ts = cJSON_PrintUnformatted(tr);
        cJSON_Delete(tr);
        if (ts) {
            strlcpy(result_msg, ts, sizeof(result_msg));
            free(ts);
        }
    } else if (strcmp(name, "timer_manage") == 0) {
        cJSON *tr = vocat_time_handle_manage_json(args);
        char *ts = cJSON_PrintUnformatted(tr);
        cJSON_Delete(tr);
        if (ts) {
            strlcpy(result_msg, ts, sizeof(result_msg));
            free(ts);
        }
    } else {
        snprintf(result_msg, sizeof(result_msg), "{\"ok\":false,\"error\":\"unknown tool\"}");
    }

    if (args) cJSON_Delete(args);

    cJSON *reply = cJSON_CreateObject();
    cJSON_AddStringToObject(reply, "type", "conversation.item.create");
    cJSON *item = cJSON_AddObjectToObject(reply, "item");
    cJSON_AddStringToObject(item, "type", "function_call_output");
    cJSON_AddStringToObject(item, "call_id", call_id);
    cJSON_AddStringToObject(item, "output", result_msg);
    char *s = cJSON_PrintUnformatted(reply);
    cJSON_Delete(reply);
    if (s) {
        ws_send_text(c, s);
        free(s);
    }
    s_pending_response_create = true;
}

static void handle_ws_message(rt_conn_t *c, const char *msg, size_t len)
{
    cJSON *root = cJSON_ParseWithLength(msg, len);
    if (!root) return;

    const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(root, "type"));
    if (!type) {
        cJSON_Delete(root);
        return;
    }

    if (strcmp(type, "response.output_audio.delta") == 0 ||
        strcmp(type, "response.audio.delta") == 0) {
        if (s_barge_in_suppress_until_ms != 0 &&
            (int32_t)(vocat_hal_millis() - s_barge_in_suppress_until_ms) < 0) {
            /* Drop stale in-flight audio deltas from a just-interrupted response */
            cJSON_Delete(root);
            return;
        }
        s_last_activity_ms = vocat_hal_millis();
        s_turn_busy = true;
        const char *delta = cJSON_GetStringValue(cJSON_GetObjectItem(root, "delta"));
        if (delta && s_dec_pcm) {
            size_t dlen = strlen(delta);
            size_t out_bytes = 0;
            int ret = mbedtls_base64_decode((unsigned char *)s_dec_pcm, RT_RX_BUF_MAX,
                                            &out_bytes, (const unsigned char *)delta, dlen);
            if (ret == 0 && out_bytes >= 2) {
                static uint32_t s_rx_audio_chunks = 0;
                if ((s_rx_audio_chunks++ % 10) == 0) {
                    ESP_LOGI(TAG, "RX audio delta #%lu (%u bytes PCM24k)",
                             (unsigned long)s_rx_audio_chunks, (unsigned)out_bytes);
                }
                vocat_audio_set_ai_speaking(true);
                vocat_display_set_mood(VOCAT_UI_SPEAKING, "Speaking...");
                rt_spk_enqueue_24k(s_dec_pcm, out_bytes / sizeof(int16_t));
            }
        }
    } else if (strcmp(type, "response.output_audio.done") == 0 ||
               strcmp(type, "response.audio.done") == 0 ||
               strcmp(type, "response.done") == 0) {
        ESP_LOGI(TAG, "WS event: %s", type);
        s_last_activity_ms = vocat_hal_millis();
        if (strcmp(type, "response.done") == 0) {
            s_barge_in_suppress_until_ms = 0;
        }
        if (strcmp(type, "response.done") == 0 && s_pending_response_create) {
            s_pending_response_create = false;
            s_turn_busy = true;
            ESP_LOGI(TAG, "Sending response.create after tool output...");
            ws_send_text(c, "{\"type\":\"response.create\"}");
        } else if (s_active) {
            if (strcmp(type, "response.done") == 0) {
                s_turn_busy = false;
                if (s_close_after_reply) {
                    s_close_wait_audio_drain = true;
                    ESP_LOGI(TAG, "response.done with close_after_reply -> draining TTS audio then closing");
                }
            }
            /* Only flip back to Listening immediately if speaker buffer is already empty & not closing */
            if (!s_close_wait_audio_drain && !s_spk_playing && ((s_spk_head - s_spk_tail) & RT_SPK_RB_MASK) == 0) {
                vocat_audio_set_ai_speaking(false);
                vocat_display_set_mood(VOCAT_UI_LISTENING, "Listening...");
            }
        }
    } else if (strcmp(type, "response.output_audio_transcript.done") == 0 ||
               strcmp(type, "response.audio_transcript.done") == 0) {
        const char *tr = cJSON_GetStringValue(cJSON_GetObjectItem(root, "transcript"));
        ESP_LOGI(TAG, "AI transcript: %s", tr ? tr : "");
    } else if (strcmp(type, "input_audio_buffer.speech_started") == 0) {
        ESP_LOGI(TAG, "WS event: speech_started");
        s_last_activity_ms = vocat_hal_millis();
        s_turn_busy = true;
        s_spk_flush_req = true; /* Instant barge-in: flush queued TTS audio */
        vocat_audio_set_ai_speaking(false);
        vocat_display_set_mood(VOCAT_UI_LISTENING, "Listening...");
    } else if (strcmp(type, "input_audio_buffer.speech_stopped") == 0) {
        ESP_LOGI(TAG, "WS event: speech_stopped");
        s_last_activity_ms = vocat_hal_millis();
        s_turn_busy = true;
        vocat_display_set_mood(VOCAT_UI_THINKING, "Thinking...");
    } else if (strcmp(type, "response.created") == 0) {
        s_barge_in_suppress_until_ms = 0;
        s_last_activity_ms = vocat_hal_millis();
        s_turn_busy = true;
        ESP_LOGI(TAG, "WS event: %s", type);
    } else if (strcmp(type, "response.function_call_arguments.done") == 0) {
        s_last_activity_ms = vocat_hal_millis();
        const char *call_id = cJSON_GetStringValue(cJSON_GetObjectItem(root, "call_id"));
        const char *name    = cJSON_GetStringValue(cJSON_GetObjectItem(root, "name"));
        const char *args    = cJSON_GetStringValue(cJSON_GetObjectItem(root, "arguments"));
        handle_function_call(c, call_id, name, args);
    } else if (strcmp(type, "session.created") == 0) {
        s_last_activity_ms = vocat_hal_millis();
        vocat_diag_clear_error("REALTIME");
        vocat_diag_log(VOCAT_DIAG_INFO, "REALTIME", "CONNECTED", "Voice-Session verbunden");
        ESP_LOGI(TAG, "Realtime session created");
    } else if (strcmp(type, "error") == 0) {
        s_last_activity_ms = vocat_hal_millis();
        s_turn_busy = false;
        cJSON *err = cJSON_GetObjectItem(root, "error");
        const char *ecode = err ? cJSON_GetStringValue(cJSON_GetObjectItem(err, "code")) : NULL;
        const char *emsg  = err ? cJSON_GetStringValue(cJSON_GetObjectItem(err, "message")) : "API Fehler";
        const char *msg_s = (emsg && emsg[0]) ? emsg : "Unbekannter KI-Fehler";
        const char *code_s = (ecode && ecode[0]) ? ecode : "RT_API_ERROR";

        /* Benign race when barge-in sends response.cancel after server already finished streaming audio */
        if (strstr(code_s, "cancel_not_active") != NULL ||
            strstr(msg_s, "no active response") != NULL ||
            strstr(msg_s, "Cancellation failed") != NULL) {
            ESP_LOGI(TAG, "Ignoring benign cancel race [%s]: %s", code_s, msg_s);
            cJSON_Delete(root);
            return;
        }

        const char *title = "KI-FEHLER";
        bool fatal = false;
        if ((ecode && (strstr(ecode, "api_key") || strstr(ecode, "auth"))) ||
            strstr(msg_s, "401") || strstr(msg_s, "API key") || strstr(msg_s, "api key") ||
            strstr(msg_s, "Unauthorized") || strstr(msg_s, "Invalid key")) {
            title = "API-KEY FEHLER";
            code_s = "API_KEY_INVALID";
            fatal = true;
        } else if ((ecode && strstr(ecode, "quota")) || strstr(msg_s, "quota") ||
                   strstr(msg_s, "billing") || strstr(msg_s, "429")) {
            title = "KONTO / LIMIT";
            code_s = "API_QUOTA";
        } else if ((ecode && strstr(ecode, "model")) || strstr(msg_s, "model_not_found") ||
                   strstr(msg_s, "404")) {
            title = "MODELL FEHLT";
            code_s = "MODEL_NOT_FOUND";
        } else if (strstr(msg_s, "LLM") && (strstr(msg_s, "connect") || strstr(msg_s, "Connect") ||
                   strstr(msg_s, "refused") || strstr(msg_s, "unreachable") || strstr(msg_s, "timeout"))) {
            title = "LLM OFFLINE";
            code_s = "LLM_UNREACHABLE";
        }

        ESP_LOGE(TAG, "Realtime error [%s]: %s", code_s, msg_s);
        vocat_diag_report_error("REALTIME", code_s, title, msg_s, true, 8500);
        vocat_audio_play_chime(1);
        if (fatal) {
            s_stop_req = true;
        }
    } else if (strncmp(type, "response.output_audio_transcript.delta", 38) != 0 &&
               strncmp(type, "response.audio_transcript.delta", 31) != 0 &&
               strncmp(type, "response.function_call_arguments.delta", 38) != 0) {
        ESP_LOGI(TAG, "WS event: %s", type);
    }

    cJSON_Delete(root);
}

/* =========================================================================
 * Single-Task Realtime Session Loop
 * ========================================================================= */

static bool ws_handshake(rt_conn_t *c, const char *host, int port,
                         const char *path, const vocat_config_t *cfg,
                         int *out_http_status)
{
    if (out_http_status) *out_http_status = 0;
    uint8_t rnd[16];
    char ws_key[32];
    size_t klen = 0;
    esp_fill_random(rnd, sizeof(rnd));
    mbedtls_base64_encode((unsigned char *)ws_key, sizeof(ws_key), &klen, rnd, sizeof(rnd));
    ws_key[klen] = '\0';

    char full_path[256];
    if (strchr(path, '?') != NULL || !cfg->openai_model[0]) {
        strlcpy(full_path, path, sizeof(full_path));
    } else {
        snprintf(full_path, sizeof(full_path), "%s?model=%s", path, cfg->openai_model);
    }

    char host_hdr[128];
    if ((c->is_tls && port == 443) || (!c->is_tls && port == 80)) {
        strlcpy(host_hdr, host, sizeof(host_hdr));
    } else {
        snprintf(host_hdr, sizeof(host_hdr), "%s:%d", host, port);
    }

    char auth_hdr[320] = {0};
    if (cfg->openai_api_key[0]) {
        snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Bearer %s\r\n", cfg->openai_api_key);
    }

    char *req = malloc(1024);
    if (!req) return false;
    int n = snprintf(req, 1024,
        "GET %s HTTP/1.1\r\n"
        "Host: %s\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: %s\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "%s"
        "\r\n",
        full_path, host_hdr, ws_key, auth_hdr);

    bool ok = rt_write_all(c, (const uint8_t *)req, (size_t)n);
    free(req);
    if (!ok) return false;

    char hdr[1024];
    size_t pos = 0;
    while (pos + 1 < sizeof(hdr) && !s_stop_req) {
        uint8_t ch = 0;
        if (!rt_read_exact(c, &ch, 1)) return false;
        hdr[pos++] = (char)ch;
        hdr[pos] = '\0';
        if (pos >= 4 && memcmp(hdr + pos - 4, "\r\n\r\n", 4) == 0) break;
    }

    int http_code = 0;
    const char *sp = strchr(hdr, ' ');
    if (sp) http_code = atoi(sp + 1);
    if (out_http_status) *out_http_status = http_code;

    if (http_code != 101) {
        ESP_LOGE(TAG, "WebSocket Upgrade rejected (HTTP %d): %.160s", http_code, hdr);
        return false;
    }
    return true;
}

static bool flush_mic_batch(rt_conn_t *c)
{
    uint32_t head = s_mic_head;
    uint32_t tail = s_mic_tail;
    uint32_t avail = (head - tail) & RT_MIC_RB_MASK;
    if (avail < RT_TX_BATCH_16K) {
        return true;
    }

    for (size_t i = 0; i < RT_TX_BATCH_16K; ++i) {
        s_batch_16k[i] = s_mic_rb[(tail + i) & RT_MIC_RB_MASK];
    }
    s_mic_tail = (tail + RT_TX_BATCH_16K) & RT_MIC_RB_MASK;

    /* Upsample 16 kHz -> 24 kHz (2:3 linear) */
    size_t out_samples = (RT_TX_BATCH_16K * 3) / 2;
    for (size_t i = 0; i < out_samples; ++i) {
        double src_pos = (double)i * (2.0 / 3.0);
        size_t i0 = (size_t)src_pos;
        size_t i1 = (i0 + 1 < RT_TX_BATCH_16K) ? (i0 + 1) : i0;
        double frac = src_pos - (double)i0;
        s_up_pcm[i] = (int16_t)(s_batch_16k[i0] + (int32_t)((double)(s_batch_16k[i1] - s_batch_16k[i0]) * frac));
    }

    size_t b64_len = 0;
    if (mbedtls_base64_encode((unsigned char *)s_b64_buf, RT_TX_JSON_MAX - 64, &b64_len,
                              (const unsigned char *)s_up_pcm, out_samples * sizeof(int16_t)) != 0) {
        return true;
    }
    s_b64_buf[b64_len] = '\0';

    snprintf(s_tx_json, RT_TX_JSON_MAX,
             "{\"type\":\"input_audio_buffer.append\",\"audio\":\"%s\"}", s_b64_buf);
    return ws_send_text(c, s_tx_json);
}

static void flush_pending_wakeup_prompt(rt_conn_t *c)
{
    if (s_wakeup_prompt[0] == '\0') return;
    char prompt[256];
    strlcpy(prompt, s_wakeup_prompt, sizeof(prompt));
    s_wakeup_prompt[0] = '\0';

    ESP_LOGI(TAG, "Sending scheduled wakeup prompt: %s", prompt);
    cJSON *ev = cJSON_CreateObject();
    cJSON_AddStringToObject(ev, "type", "conversation.item.create");
    cJSON *item = cJSON_AddObjectToObject(ev, "item");
    cJSON_AddStringToObject(item, "type", "message");
    cJSON_AddStringToObject(item, "role", "user");
    cJSON *content = cJSON_AddArrayToObject(item, "content");
    cJSON *part = cJSON_CreateObject();
    cJSON_AddStringToObject(part, "type", "input_text");
    cJSON_AddStringToObject(part, "text", prompt);
    cJSON_AddItemToArray(content, part);
    char *s = cJSON_PrintUnformatted(ev);
    cJSON_Delete(ev);
    if (s) {
        ws_send_text(c, s);
        free(s);
        ws_send_text(c, "{\"type\":\"response.create\"}");
        vocat_display_set_mood(VOCAT_UI_THINKING, "Wakeup...");
    }
}

static void realtime_task(void *arg)
{
    (void)arg;
    vocat_config_t *cfg = malloc(sizeof(vocat_config_t));
    if (!cfg) goto done;
    vocat_config_get(cfg);

    bool is_tls = true;
    char host[128] = {0};
    char path[160] = {0};
    int port = 443;
    if (!parse_ws_url(cfg->realtime_url, &is_tls, host, sizeof(host), &port, path, sizeof(path))) {
        ESP_LOGE(TAG, "Invalid realtime_url: %s", cfg->realtime_url);
        vocat_diag_report_error("REALTIME", "URL_INVALID", "URL UNGÜLTIG",
                                "Realtime WebSocket URL ist ungültig (muss ws:// oder wss:// sein).",
                                true, 8000);
        vocat_audio_play_chime(1);
        free(cfg);
        goto done;
    }

    rt_conn_t conn;
    ESP_LOGI(TAG, "Connecting %s://%s:%d%s (model=%s)...",
             is_tls ? "wss" : "ws", host, port, path, cfg->openai_model);
    if (!rt_connect(&conn, is_tls, host, port)) {
        ESP_LOGE(TAG, "Connect failed to %s:%d", host, port);
        char dmsg[180];
        snprintf(dmsg, sizeof(dmsg), "Server %s:%d nicht erreichbar (%s-Verbindung fehlgeschlagen).",
                 host, port, is_tls ? "TLS" : "TCP");
        vocat_diag_report_error("REALTIME", "SERVER_UNREACHABLE", "SERVER OFFLINE", dmsg, true, 8500);
        vocat_audio_play_chime(1);
        free(cfg);
        goto done;
    }

    int http_code = 0;
    if (!ws_handshake(&conn, host, port, path, cfg, &http_code)) {
        char dmsg[180];
        if (http_code == 401) {
            snprintf(dmsg, sizeof(dmsg), "API-Key ungültig oder abgelehnt (HTTP 401). Bitte in Web-UI prüfen.");
            vocat_diag_report_error("REALTIME", "API_KEY_INVALID", "API-KEY FEHLER", dmsg, true, 9000);
        } else if (http_code == 403) {
            snprintf(dmsg, sizeof(dmsg), "Zugriff verweigert (HTTP 403). API-Key oder Modell-Rechte prüfen.");
            vocat_diag_report_error("REALTIME", "API_FORBIDDEN", "ZUGRIFF GESPERRT", dmsg, true, 9000);
        } else if (http_code == 404) {
            snprintf(dmsg, sizeof(dmsg), "Endpoint/Modell nicht gefunden (HTTP 404). URL und Modell prüfen.");
            vocat_diag_report_error("REALTIME", "ENDPOINT_404", "ENDPOINT FEHLT", dmsg, true, 8500);
        } else if (http_code == 429) {
            snprintf(dmsg, sizeof(dmsg), "API-Limit oder Kontingent erschöpft (HTTP 429).");
            vocat_diag_report_error("REALTIME", "RATE_LIMIT", "LIMIT ERREICHT", dmsg, true, 8500);
        } else if (http_code >= 500) {
            snprintf(dmsg, sizeof(dmsg), "Realtime-Server meldet Fehler (HTTP %d).", http_code);
            vocat_diag_report_error("REALTIME", "SERVER_HTTP_5XX", "SERVER FEHLER", dmsg, true, 8000);
        } else {
            snprintf(dmsg, sizeof(dmsg), "WebSocket-Handshake fehlgeschlagen (HTTP %d).", http_code);
            vocat_diag_report_error("REALTIME", "WS_UPGRADE_ERR", "VERBINDUNG FEHLER", dmsg, true, 8000);
        }
        vocat_audio_play_chime(1);
        rt_close(&conn);
        free(cfg);
        goto done;
    }
    free(cfg);

    ESP_LOGI(TAG, "WebSocket connected to Realtime server (%s://%s:%d)",
             is_tls ? "wss" : "ws", host, port);
    s_mic_head = s_mic_tail = 0;
    s_pending_response_create = false;
    if (!send_session_update(&conn)) {
        ESP_LOGE(TAG, "Failed to send session.update");
        rt_close(&conn);
        goto done;
    }

    vocat_audio_set_realtime_active(true);
    vocat_hal_led_set(true);
    s_last_activity_ms = vocat_hal_millis();
    s_turn_busy = false;
    vocat_display_set_mood(VOCAT_UI_LISTENING, "Listening...");
    flush_pending_wakeup_prompt(&conn);

    if (conn.sockfd >= 0) {
        int one = 1;
        setsockopt(conn.sockfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        struct timeval tv_rx = { .tv_sec = 0, .tv_usec = 80000 };
        struct timeval tv_tx = { .tv_sec = 3, .tv_usec = 0 };
        setsockopt(conn.sockfd, SOL_SOCKET, SO_RCVTIMEO, &tv_rx, sizeof(tv_rx));
        setsockopt(conn.sockfd, SOL_SOCKET, SO_SNDTIMEO, &tv_tx, sizeof(tv_tx));
        int flags = fcntl(conn.sockfd, F_GETFL, 0);
        if (flags >= 0) {
            fcntl(conn.sockfd, F_SETFL, flags | O_NONBLOCK);
        }
    }

    size_t msg_len = 0;
    while (!s_stop_req) {
        /* 0. Inject any scheduled wakeup prompt even on an already-open session */
        flush_pending_wakeup_prompt(&conn);

        /* 0a. Send immediate response.cancel on user barge-in (only if upstream response is still active) */
        if (s_barge_in_cancel_req) {
            s_barge_in_cancel_req = false;
            if (s_turn_busy) {
                ESP_LOGI(TAG, "Barge-in -> sending response.cancel to server");
                ws_send_text(&conn, "{\"type\":\"response.cancel\"}");
            } else {
                ESP_LOGI(TAG, "Barge-in -> flushed local TTS buffer (upstream response already done)");
            }
        }

        /* 0b. Cleanly end session once LLM's farewell audio finishes draining from PSRAM */
        if (s_close_wait_audio_drain && !s_spk_playing &&
            ((s_spk_head - s_spk_tail) & RT_SPK_RB_MASK) == 0) {
            ESP_LOGI(TAG, "LLM end_session farewell complete -> closing voice session cleanly");
            vTaskDelay(pdMS_TO_TICKS(120));
            break;
        }

        /* 0c. Auto-close voice session after 30 s of inactivity (paused while thinking/speaking) */
        if (!s_turn_busy && !s_pending_response_create && !s_spk_playing &&
            (vocat_hal_millis() - s_last_activity_ms) >= RT_IDLE_TIMEOUT_MS) {
            ESP_LOGI(TAG, "Realtime session idle timeout (%u s) -> closing",
                     (unsigned)(RT_IDLE_TIMEOUT_MS / 1000U));
            break;
        }

        /* 1. Send any queued microphone audio batch (96 ms) */
        if (!flush_mic_batch(&conn)) {
            break;
        }

        /* 2. Check for incoming WebSocket frames (non-blocking / 15 ms select) */
        bool has_rx = (rt_bytes_avail(&conn) > 0);
        if (!has_rx && conn.sockfd >= 0) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(conn.sockfd, &rfds);
            struct timeval tv = { .tv_sec = 0, .tv_usec = 15000 };
            int sel = select(conn.sockfd + 1, &rfds, NULL, NULL, &tv);
            if (sel < 0) {
                ESP_LOGE(TAG, "select() error: %d", errno);
                break;
            }
            has_rx = (sel > 0 && FD_ISSET(conn.sockfd, &rfds));
        }
        if (!has_rx) {
            continue;
        }

        /* 3. Non-blocking peek of first WS header byte */
        uint8_t h2[2];
        ssize_t r0 = rt_read_once(&conn, &h2[0], 1);
        if (r0 == RT_IO_WANT_RETRY) {
            continue;
        }
        if (r0 != 1) {
            ESP_LOGI(TAG, "WS read closed/err: %d", (int)r0);
            break;
        }
        if (!rt_read_exact(&conn, &h2[1], 1)) break;

        bool fin = (h2[0] & 0x80) != 0;
        uint8_t opcode = h2[0] & 0x0F;
        bool masked = (h2[1] & 0x80) != 0;
        uint64_t plen = h2[1] & 0x7F;

        if (plen == 126) {
            uint8_t ext[2];
            if (!rt_read_exact(&conn, ext, 2)) break;
            plen = ((uint64_t)ext[0] << 8) | ext[1];
        } else if (plen == 127) {
            uint8_t ext[8];
            if (!rt_read_exact(&conn, ext, 8)) break;
            plen = 0;
            for (int i = 0; i < 8; ++i) plen = (plen << 8) | ext[i];
        }

        uint8_t mask[4] = {0};
        if (masked && !rt_read_exact(&conn, mask, 4)) break;

        if (opcode == 0x08) { /* CLOSE */
            ESP_LOGI(TAG, "WebSocket server sent CLOSE");
            break;
        }

        if (opcode == 0x09) { /* PING -> PONG */
            uint8_t ping_buf[128];
            size_t n = (plen < sizeof(ping_buf)) ? (size_t)plen : sizeof(ping_buf);
            if (n > 0 && !rt_read_exact(&conn, ping_buf, n)) break;
            ws_send_frame(&conn, 0x0A, ping_buf, n);
            continue;
        }

        if (opcode == 0x0A) { /* PONG */
            uint8_t skip[128];
            uint64_t rem = plen;
            while (rem > 0) {
                size_t n = (rem > sizeof(skip)) ? sizeof(skip) : (size_t)rem;
                if (!rt_read_exact(&conn, skip, n)) break;
                rem -= n;
            }
            continue;
        }

        if (opcode == 0x01) {
            msg_len = 0;
        }

        if (msg_len + plen < RT_RX_BUF_MAX) {
            if (plen > 0 && !rt_read_exact(&conn, (uint8_t *)(s_rx_buf + msg_len), (size_t)plen)) {
                break;
            }
            if (masked) {
                for (size_t i = 0; i < (size_t)plen; ++i) {
                    s_rx_buf[msg_len + i] ^= mask[i & 3];
                }
            }
            msg_len += (size_t)plen;
            s_rx_buf[msg_len] = '\0';
        } else {
            uint8_t dump[256];
            uint64_t rem = plen;
            while (rem > 0) {
                size_t n = (rem > sizeof(dump)) ? sizeof(dump) : (size_t)rem;
                if (!rt_read_exact(&conn, dump, n)) break;
                rem -= n;
            }
            msg_len = 0;
            continue;
        }

        if (fin && msg_len > 0) {
            handle_ws_message(&conn, s_rx_buf, msg_len);
            msg_len = 0;
        }
    }

    ws_send_frame(&conn, 0x08, NULL, 0);
    rt_close(&conn);
    ESP_LOGI(TAG, "WebSocket disconnected");

done:
    s_active = false;
    s_stop_req = false;
    s_turn_busy = false;
    s_close_after_reply = false;
    s_close_wait_audio_drain = false;
    s_barge_in_cancel_req = false;
    s_barge_in_suppress_until_ms = 0;
    s_spk_flush_req = true;
    s_rt_task = NULL;
    vocat_audio_set_ai_speaking(false);
    vocat_audio_set_realtime_active(false);
    vocat_media_voice_duck(false);
    vocat_hal_led_set(false);
    if (!vocat_display_is_showing_error()) {
        vocat_media_status_t ms;
        vocat_media_get_status(&ms);
        if (ms.state == VOCAT_MEDIA_PLAYING || ms.state == VOCAT_MEDIA_PAUSED) {
            vocat_display_set_mood(VOCAT_UI_PLAYING_MEDIA,
                                   ms.state == VOCAT_MEDIA_PAUSED ? "PAUSE" : (ms.title[0] ? ms.title : "MEDIA"));
        } else {
            vocat_display_set_mood(VOCAT_UI_IDLE, "");
        }
    }
    vTaskDelete(NULL);
}

/* =========================================================================
 * Public API
 * ========================================================================= */

void vocat_realtime_send_mic_16k(const int16_t *pcm_16k, size_t samples)
{
    if (!s_active || !s_mic_rb || !pcm_16k || samples == 0) return;

    uint32_t head = s_mic_head;
    uint32_t tail = s_mic_tail;
    uint32_t free_sp = (RT_MIC_RB_SIZE - 1) - ((head - tail) & RT_MIC_RB_MASK);
    if (samples > free_sp) samples = free_sp;

    bool muted = s_mic_muted || s_close_after_reply || s_close_wait_audio_drain;
    for (size_t i = 0; i < samples; ++i) {
        s_mic_rb[(head + i) & RT_MIC_RB_MASK] = muted ? 0 : pcm_16k[i];
    }
    s_mic_head = (head + (uint32_t)samples) & RT_MIC_RB_MASK;
}

void vocat_realtime_barge_in(const int16_t *preroll_16k, size_t preroll_samples)
{
    if (!s_active) return;

    s_spk_flush_req = true;
    s_close_after_reply = false;
    s_close_wait_audio_drain = false;
    s_pending_response_create = false;
    s_barge_in_suppress_until_ms = vocat_hal_millis() + 900U;
    s_barge_in_cancel_req = true;
    s_last_activity_ms = vocat_hal_millis();

    vocat_audio_set_ai_speaking(false);
    vocat_display_set_audio_level(0.0f);
    vocat_display_set_mood(VOCAT_UI_LISTENING, "Listening...");

    /* Discard stale zeros from mic ringbuffer and prepend captured pre-roll speech */
    if (s_mic_rb && preroll_16k && preroll_samples > 0 && !s_mic_muted) {
        if (preroll_samples > (RT_MIC_RB_SIZE / 2)) {
            preroll_16k += (preroll_samples - (RT_MIC_RB_SIZE / 2));
            preroll_samples = RT_MIC_RB_SIZE / 2;
        }
        s_mic_tail = s_mic_head;
        uint32_t head = s_mic_head;
        for (size_t i = 0; i < preroll_samples; ++i) {
            s_mic_rb[(head + i) & RT_MIC_RB_MASK] = preroll_16k[i];
        }
        s_mic_head = (head + (uint32_t)preroll_samples) & RT_MIC_RB_MASK;
    }
}

esp_err_t vocat_realtime_start_session(void)
{
    return vocat_realtime_start_session_with_prompt(NULL);
}

esp_err_t vocat_realtime_start_session_with_prompt(const char *wakeup_prompt)
{
    if (wakeup_prompt && wakeup_prompt[0]) {
        strlcpy(s_wakeup_prompt, wakeup_prompt, sizeof(s_wakeup_prompt));
    }
    if (s_active || s_rt_task != NULL) {
        return ESP_OK;
    }
    if (!wakeup_prompt || !wakeup_prompt[0]) {
        s_wakeup_prompt[0] = '\0';
    }
    if (vocat_net_get_state() != VOCAT_NET_CONNECTED) {
        vocat_diag_report_error("WIFI", "NO_NETWORK", "KEIN NETZWERK",
                                "VoCat hat keine WLAN-Verbindung. Bitte WLAN in der Web-UI einrichten.",
                                true, 7500);
        vocat_audio_play_chime(1);
        return ESP_ERR_INVALID_STATE;
    }

    vocat_config_t *cfg = malloc(sizeof(vocat_config_t));
    if (!cfg) return ESP_ERR_NO_MEM;
    vocat_config_get(cfg);
    bool is_openai_cloud = (cfg->realtime_url[0] == '\0' ||
                            strstr(cfg->realtime_url, "api.openai.com") != NULL);
    bool has_key = (cfg->openai_api_key[0] != '\0');
    free(cfg);

    if (is_openai_cloud && !has_key) {
        ESP_LOGW(TAG, "OpenAI API key not configured");
        vocat_diag_report_error("REALTIME", "API_KEY_MISSING", "KEIN API-KEY",
                                "Kein OpenAI API-Key hinterlegt. Bitte in Web-UI eintragen oder lokalen ws:// Server nutzen.",
                                true, 9000);
        vocat_audio_play_chime(1);
        return ESP_ERR_INVALID_STATE;
    }

    vocat_display_clear_error();

    /* Auto-pause (duck) ongoing media instead of stopping it; resumes on session exit */
    vocat_media_voice_duck(true);
    vocat_audio_play_chime(0);
    vocat_display_set_mood(VOCAT_UI_THINKING, is_openai_cloud ? "Connecting OpenAI..." : "Connecting Local AI...");

    s_stop_req = false;
    s_turn_busy = false;
    s_close_after_reply = false;
    s_close_wait_audio_drain = false;
    s_barge_in_cancel_req = false;
    s_barge_in_suppress_until_ms = 0;
    s_last_activity_ms = vocat_hal_millis();
    s_active = true;
    if (xTaskCreatePinnedToCore(realtime_task, "vocat_rt", 12288, NULL, 5, &s_rt_task, 1) != pdPASS) {
        s_active = false;
        s_rt_task = NULL;
        vocat_media_voice_duck(false);
        vocat_diag_report_error("REALTIME", "RT_OOM", "SPEICHER KNAPP",
                                "Voice-Session Task konnte nicht gestartet werden (zu wenig interner RAM).",
                                true, 6000);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void vocat_realtime_set_mic_muted(bool muted)
{
    s_mic_muted = muted;
    s_last_activity_ms = vocat_hal_millis();
    if (muted) {
        vocat_display_set_audio_level(0.0f);
    }
    if (s_active) {
        vocat_hal_led_set(!muted);
    }
    ESP_LOGI(TAG, "Realtime mic %s", muted ? "MUTED" : "UNMUTED");
}

bool vocat_realtime_is_mic_muted(void)
{
    return s_mic_muted;
}

void vocat_realtime_stop_session(void)
{
    s_stop_req = true;
    for (int i = 0; i < 40 && s_rt_task != NULL; ++i) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    s_active = false;
    vocat_audio_play_chime(1);
}

bool vocat_realtime_is_active(void)
{
    return s_active;
}

esp_err_t vocat_realtime_init(void)
{
    s_mic_rb = heap_caps_calloc(RT_MIC_RB_SIZE, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_spk_rb = heap_caps_calloc(RT_SPK_RB_SIZE, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_rx_buf = heap_caps_malloc(RT_RX_BUF_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_dec_pcm = heap_caps_malloc(RT_RX_BUF_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_batch_16k = heap_caps_malloc(RT_TX_BATCH_16K * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_up_pcm = heap_caps_malloc(RT_TX_PCM_MAX * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_b64_buf = heap_caps_malloc(RT_TX_JSON_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_tx_json = heap_caps_malloc(RT_TX_JSON_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_mic_rb || !s_spk_rb || !s_rx_buf || !s_dec_pcm || !s_batch_16k || !s_up_pcm || !s_b64_buf || !s_tx_json) {
        ESP_LOGE(TAG, "Failed to allocate PSRAM realtime buffers");
        return ESP_ERR_NO_MEM;
    }
    xTaskCreatePinnedToCoreWithCaps(rt_spk_task, "vocat_rt_spk", 4096, NULL, 4, NULL, 1,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_LOGI(TAG, "Realtime client ready (supports wss:// & ws://, 512 KB PSRAM TTS buffer)");
    return ESP_OK;
}
