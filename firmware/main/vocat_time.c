#include "vocat_time.h"
#include "vocat_audio.h"
#include "vocat_config.h"
#include "vocat_display.h"
#include "vocat_hal.h"
#include "vocat_realtime.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static const char *TAG = "vocat_time";
static const char *NVS_NS = "vocat_cfg";
static const char *NVS_TIMERS_KEY = "timers_v1";

#define TIMERS_PERSIST_MAGIC 0x56435431U /* "VCT1" */

typedef struct {
    bool                 active;
    char                 id[8];            /* "t1".."t3" */
    char                 label[28];        /* short display label */
    vocat_timer_action_t action;
    vocat_timer_repeat_t repeat;
    bool                 is_relative;      /* true = monotonic countdown; false = wall-clock */
    uint32_t             duration_sec;
    int64_t              fire_mono_ms;     /* esp_timer_get_time()/1000 when is_relative */
    int64_t              fire_epoch;       /* unix timestamp when !is_relative */
    uint8_t              hour;             /* 0..23 for recurring alarms */
    uint8_t              minute;           /* 0..59 */
    char                 wakeup_prompt[256];
} vocat_timer_slot_t;

typedef struct {
    uint32_t           magic;
    vocat_timer_slot_t slots[VOCAT_MAX_TIMERS];
} vocat_timers_blob_t;

static SemaphoreHandle_t  s_time_mux = NULL;
static vocat_timer_slot_t s_timers[VOCAT_MAX_TIMERS];
static bool               s_sntp_started = false;

static volatile bool      s_alarm_ringing = false;
static volatile bool      s_alarm_stop_req = false;
static bool               s_alarm_using_media = false;
static char               s_alarm_label[32] = {0};
static TaskHandle_t       s_alarm_task = NULL;

static int64_t now_mono_ms(void)
{
    return esp_timer_get_time() / 1000LL;
}

static const char *action_to_str(vocat_timer_action_t a)
{
    switch (a) {
    case VOCAT_TIMER_ACT_WAKEUP:           return "wakeup";
    case VOCAT_TIMER_ACT_ALARM_AND_WAKEUP: return "alarm_and_wakeup";
    default:                               return "alarm";
    }
}

static vocat_timer_action_t str_to_action(const char *s)
{
    if (!s) return VOCAT_TIMER_ACT_ALARM;
    if (strcmp(s, "wakeup") == 0) return VOCAT_TIMER_ACT_WAKEUP;
    if (strcmp(s, "alarm_and_wakeup") == 0) return VOCAT_TIMER_ACT_ALARM_AND_WAKEUP;
    return VOCAT_TIMER_ACT_ALARM;
}

static const char *repeat_to_str(vocat_timer_repeat_t r)
{
    switch (r) {
    case VOCAT_TIMER_REP_DAILY:    return "daily";
    case VOCAT_TIMER_REP_WEEKDAYS: return "weekdays";
    default:                       return "none";
    }
}

static vocat_timer_repeat_t str_to_repeat(const char *s)
{
    if (!s) return VOCAT_TIMER_REP_NONE;
    if (strcmp(s, "daily") == 0) return VOCAT_TIMER_REP_DAILY;
    if (strcmp(s, "weekdays") == 0) return VOCAT_TIMER_REP_WEEKDAYS;
    return VOCAT_TIMER_REP_NONE;
}

/* Compute next unix epoch for local hour:minute strictly after ref_epoch */
static int64_t compute_next_wallclock(int hour, int minute, vocat_timer_repeat_t rep, time_t ref_epoch)
{
    struct tm lt;
    localtime_r(&ref_epoch, &lt);
    lt.tm_hour = hour;
    lt.tm_min  = minute;
    lt.tm_sec  = 0;
    lt.tm_isdst = -1;

    time_t cand = mktime(&lt);
    if (cand <= ref_epoch) {
        lt.tm_mday += 1;
        lt.tm_isdst = -1;
        cand = mktime(&lt);
    }

    if (rep == VOCAT_TIMER_REP_WEEKDAYS) {
        for (int i = 0; i < 7; ++i) {
            struct tm chk;
            localtime_r(&cand, &chk);
            if (chk.tm_wday >= 1 && chk.tm_wday <= 5) {
                break;
            }
            chk.tm_mday += 1;
            chk.tm_isdst = -1;
            cand = mktime(&chk);
        }
    }
    return (int64_t)cand;
}

static void save_timers_nvs_locked(void)
{
    vocat_timers_blob_t *blob = calloc(1, sizeof(vocat_timers_blob_t));
    if (!blob) return;
    blob->magic = TIMERS_PERSIST_MAGIC;
    for (int i = 0; i < VOCAT_MAX_TIMERS; ++i) {
        /* Persist wall-clock / recurring alarms & wakeups (relative short timers stay volatile) */
        if (s_timers[i].active && !s_timers[i].is_relative) {
            blob->slots[i] = s_timers[i];
        }
    }
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, NVS_TIMERS_KEY, blob, sizeof(*blob));
        nvs_commit(h);
        nvs_close(h);
    }
    free(blob);
}

static void load_timers_nvs(void)
{
    vocat_timers_blob_t *blob = calloc(1, sizeof(vocat_timers_blob_t));
    if (!blob) return;

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t sz = sizeof(*blob);
        if (nvs_get_blob(h, NVS_TIMERS_KEY, blob, &sz) == ESP_OK &&
            sz == sizeof(*blob) && blob->magic == TIMERS_PERSIST_MAGIC) {
            int loaded = 0;
            for (int i = 0; i < VOCAT_MAX_TIMERS; ++i) {
                if (blob->slots[i].active && !blob->slots[i].is_relative) {
                    s_timers[i] = blob->slots[i];
                    snprintf(s_timers[i].id, sizeof(s_timers[i].id), "t%d", i + 1);
                    loaded++;
                }
            }
            if (loaded > 0) {
                ESP_LOGI(TAG, "Restored %d persistent timer(s)/alarm(s) from NVS", loaded);
            }
        }
        nvs_close(h);
    }
    free(blob);
}

/* =========================================================================
 * Classic Escalating Alarm Tone: 4x quick beeps + rest (~1.0s cycle, crescendo)
 * Pattern: [70ms ON, 55ms OFF] x 4 = 500ms, then 500ms REST -> 1.00s loop
 * ========================================================================= */

typedef struct {
    bool   brief_then_wakeup;
    char   label[32];
    char   wakeup_prompt[256];
} alarm_task_arg_t;

static void play_beep_ms(int ms, float freq_hz, float gain)
{
    const int rate = VOCAT_AUDIO_DEFAULT_SAMPLE_RATE; /* 16000 Hz */
    int total_samples = (rate * ms) / 1000;
    int16_t buf[320]; /* 20 ms chunk */
    float phase = 0.0f;
    float step = 2.0f * (float)M_PI * freq_hz / (float)rate;
    int fade_len = (rate * 5) / 1000; /* 5 ms smooth edge to avoid clicks */

    int pos = 0;
    while (pos < total_samples && !s_alarm_stop_req) {
        int n = (total_samples - pos > 320) ? 320 : (total_samples - pos);
        for (int i = 0; i < n; ++i) {
            int idx = pos + i;
            float env = 1.0f;
            if (idx < fade_len) {
                env = (float)idx / (float)fade_len;
            } else if (idx >= total_samples - fade_len) {
                env = (float)(total_samples - 1 - idx) / (float)fade_len;
                if (env < 0.0f) env = 0.0f;
            }
            float s = sinf(phase) * gain * env;
            phase += step;
            if (phase > 2.0f * (float)M_PI) phase -= 2.0f * (float)M_PI;
            buf[i] = (int16_t)(s * 32767.0f);
        }
        vocat_hal_speaker_write(buf, (size_t)n);
        vocat_display_set_audio_level(gain * 1.3f);
        pos += n;
    }
}

static void sleep_alarm_ms(int ms)
{
    vocat_display_set_audio_level(0.0f);
    int waited = 0;
    while (waited < ms && !s_alarm_stop_req) {
        int step = (ms - waited > 25) ? 25 : (ms - waited);
        vTaskDelay(pdMS_TO_TICKS(step));
        waited += step;
    }
}

static void alarm_audio_task(void *arg)
{
    alarm_task_arg_t *a = (alarm_task_arg_t *)arg;
    vocat_config_t *cfg = malloc(sizeof(vocat_config_t));
    char custom_uri[256] = {0};
    if (cfg) {
        vocat_config_get(cfg);
        strlcpy(custom_uri, cfg->alarm_audio_uri, sizeof(custom_uri));
        free(cfg);
    }

    char banner[64];
    snprintf(banner, sizeof(banner), "ALARM: %s", a->label[0] ? a->label : "TIMER");
    vocat_display_set_mood(VOCAT_UI_ALARM, banner);
    vocat_hal_led_set(true);

    /* Option 1: Custom configured alarm audio URI (e.g. UPnP / HTTP / SPIFFS) */
    bool custom_started = false;
    if (!a->brief_then_wakeup && custom_uri[0] != '\0') {
        ESP_LOGI(TAG, "Starting custom alarm audio URI: %s", custom_uri);
        if (vocat_media_play_uri(custom_uri) == ESP_OK) {
            custom_started = true;
            s_alarm_using_media = true;
            uint32_t start_ms = vocat_hal_millis();
            /* Give media player a moment to start, then monitor until dismissed or 5 min timeout */
            vTaskDelay(pdMS_TO_TICKS(600));
            while (!s_alarm_stop_req && (vocat_hal_millis() - start_ms) < 300000U) {
                vocat_media_status_t mst;
                vocat_media_get_status(&mst);
                if (mst.state == VOCAT_MEDIA_STOPPED) {
                    /* Stream finished or failed -> fall back to built-in crescendo beep */
                    if ((vocat_hal_millis() - start_ms) < 2500U) {
                        ESP_LOGW(TAG, "Custom alarm URI failed/ended quickly -> fallback to built-in beep");
                        custom_started = false;
                        s_alarm_using_media = false;
                    }
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            if (s_alarm_using_media) {
                vocat_media_stop();
                s_alarm_using_media = false;
            }
        }
    }

    /* Option 2: Built-in classic crescendo 4-beep alarm (4x [130ms ON, 120ms OFF] + 950ms REST ~= 1.95s) */
    if (!custom_started) {
        int max_cycles = a->brief_then_wakeup ? 2 : 160; /* ~4s brief or up to ~5 min */
        for (int cycle = 0; cycle < max_cycles && !s_alarm_stop_req; ++cycle) {
            /* Gentle crescendo over first ~16 seconds (0.14 -> 0.65), then stays loud */
            float t = (cycle >= 8) ? 1.0f : ((float)cycle / 8.0f);
            float gain = a->brief_then_wakeup ? (0.28f + 0.18f * (float)cycle) : (0.14f + 0.51f * t);

            for (int b = 0; b < 4 && !s_alarm_stop_req; ++b) {
                play_beep_ms(130, 2400.0f, gain);
                sleep_alarm_ms(120);
            }
            sleep_alarm_ms(950);
        }
    }

    bool do_wakeup = a->brief_then_wakeup && !s_alarm_stop_req;
    char prompt_copy[256];
    strlcpy(prompt_copy, a->wakeup_prompt, sizeof(prompt_copy));
    free(a);

    vocat_display_set_audio_level(0.0f);
    vocat_hal_led_set(false);
    s_alarm_ringing = false;
    s_alarm_stop_req = false;
    s_alarm_label[0] = '\0';
    s_alarm_task = NULL;

    if (do_wakeup) {
        ESP_LOGI(TAG, "Alarm finished -> triggering proactive wakeup session");
        vocat_realtime_start_session_with_prompt(prompt_copy[0] ? prompt_copy : "Dein Timer ist abgelaufen.");
    } else if (!vocat_realtime_is_active()) {
        vocat_display_set_mood(VOCAT_UI_IDLE, "");
    }

    vTaskDelete(NULL);
}

static void trigger_timer_action(const vocat_timer_slot_t *slot)
{
    ESP_LOGI(TAG, ">>> TIMER FIRED: id=%s label='%s' action=%s <<<",
             slot->id, slot->label, action_to_str(slot->action));

    if (slot->action == VOCAT_TIMER_ACT_WAKEUP) {
        char prompt[320];
        if (slot->wakeup_prompt[0]) {
            strlcpy(prompt, slot->wakeup_prompt, sizeof(prompt));
        } else {
            snprintf(prompt, sizeof(prompt), "Dein geplanter Timer '%s' ist jetzt abgelaufen. Sag dem Nutzer kurz Bescheid.",
                     slot->label[0] ? slot->label : "Timer");
        }
        vocat_realtime_start_session_with_prompt(prompt);
        return;
    }

    /* Stop any existing alarm first */
    vocat_time_stop_alarm();

    alarm_task_arg_t *arg = calloc(1, sizeof(alarm_task_arg_t));
    if (!arg) return;
    arg->brief_then_wakeup = (slot->action == VOCAT_TIMER_ACT_ALARM_AND_WAKEUP);
    strlcpy(arg->label, slot->label[0] ? slot->label : "TIMER", sizeof(arg->label));
    if (slot->wakeup_prompt[0]) {
        strlcpy(arg->wakeup_prompt, slot->wakeup_prompt, sizeof(arg->wakeup_prompt));
    } else {
        snprintf(arg->wakeup_prompt, sizeof(arg->wakeup_prompt),
                 "Der Timer '%s' ist gerade abgelaufen. Sag dem Nutzer kurz Bescheid.",
                 arg->label);
    }

    strlcpy(s_alarm_label, arg->label, sizeof(s_alarm_label));
    s_alarm_stop_req = false;
    s_alarm_ringing = true;
    xTaskCreatePinnedToCore(alarm_audio_task, "vocat_alarm", 6144, arg, 5, &s_alarm_task, 1);
}

/* =========================================================================
 * Timer Scheduler Task (1 Hz tick)
 * ========================================================================= */

static void timer_scheduler_task(void *arg)
{
    (void)arg;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(500));

        int64_t mono_now = now_mono_ms();
        time_t epoch_now = time(NULL);
        bool synced = (epoch_now > 1700000000LL);

        vocat_timer_slot_t fired[VOCAT_MAX_TIMERS];
        int fired_cnt = 0;
        bool nvs_dirty = false;

        xSemaphoreTake(s_time_mux, portMAX_DELAY);
        for (int i = 0; i < VOCAT_MAX_TIMERS; ++i) {
            vocat_timer_slot_t *t = &s_timers[i];
            if (!t->active) continue;

            bool due = false;
            if (t->is_relative) {
                due = (mono_now >= t->fire_mono_ms);
            } else if (synced) {
                /* If a restored recurring alarm's fire_epoch is stale (>5 min in past), reschedule quietly */
                if (t->repeat != VOCAT_TIMER_REP_NONE && (epoch_now - t->fire_epoch) > 300) {
                    t->fire_epoch = compute_next_wallclock(t->hour, t->minute, t->repeat, epoch_now);
                    nvs_dirty = true;
                    continue;
                }
                due = (epoch_now >= t->fire_epoch);
            }

            if (due) {
                fired[fired_cnt++] = *t;
                if (!t->is_relative && t->repeat != VOCAT_TIMER_REP_NONE && synced) {
                    t->fire_epoch = compute_next_wallclock(t->hour, t->minute, t->repeat, epoch_now);
                    nvs_dirty = true;
                } else {
                    if (!t->is_relative) nvs_dirty = true;
                    memset(t, 0, sizeof(*t));
                }
            }
        }
        if (nvs_dirty) {
            save_timers_nvs_locked();
        }
        xSemaphoreGive(s_time_mux);

        for (int i = 0; i < fired_cnt; ++i) {
            trigger_timer_action(&fired[i]);
        }
    }
}

/* =========================================================================
 * Public API
 * ========================================================================= */

void vocat_time_apply_timezone(const char *posix_tz)
{
    if (!posix_tz || !posix_tz[0]) {
        posix_tz = "CET-1CEST,M3.5.0,M10.5.0/3";
    }
    setenv("TZ", posix_tz, 1);
    tzset();
    ESP_LOGI(TAG, "Timezone set to POSIX '%s'", posix_tz);
}

void vocat_time_set_epoch(int64_t unix_sec)
{
    if (unix_sec < 1700000000LL) return;
    struct timeval tv = { .tv_sec = (time_t)unix_sec, .tv_usec = 0 };
    settimeofday(&tv, NULL);
    ESP_LOGI(TAG, "System clock updated manually to epoch=%lld", (long long)unix_sec);
}

bool vocat_time_is_synced(void)
{
    return time(NULL) > 1700000000LL;
}

void vocat_time_start_sntp(void)
{
    if (s_sntp_started) return;
    s_sntp_started = true;

    if (esp_sntp_enabled()) {
        esp_sntp_stop();
    }
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_init();
    ESP_LOGI(TAG, "SNTP started (pool.ntp.org)");
}

bool vocat_time_is_alarm_ringing(void)
{
    return s_alarm_ringing;
}

void vocat_time_stop_alarm(void)
{
    if (!s_alarm_ringing && s_alarm_task == NULL) return;
    s_alarm_stop_req = true;
    if (s_alarm_using_media) {
        vocat_media_stop();
    }
    for (int i = 0; i < 40 && s_alarm_task != NULL; ++i) {
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    s_alarm_ringing = false;
    s_alarm_stop_req = false;
}

esp_err_t vocat_time_init(void)
{
    if (!s_time_mux) {
        s_time_mux = xSemaphoreCreateMutex();
    }
    memset(s_timers, 0, sizeof(s_timers));

    vocat_config_t *cfg = malloc(sizeof(vocat_config_t));
    if (cfg) {
        vocat_config_get(cfg);
        vocat_time_apply_timezone(cfg->timezone_posix);
        free(cfg);
    }

    load_timers_nvs();
    xTaskCreatePinnedToCore(timer_scheduler_task, "vocat_time", 4096, NULL, 4, NULL, 0);
    ESP_LOGI(TAG, "Time & Timer engine ready (max=%d timers)", VOCAT_MAX_TIMERS);
    return ESP_OK;
}

bool vocat_time_get_display_badge(char *out, size_t max_len)
{
    if (!out || max_len < 8 || !s_time_mux) return false;

    if (s_alarm_ringing) {
        snprintf(out, max_len, "ALARM %s", s_alarm_label[0] ? s_alarm_label : "");
        return true;
    }

    int64_t mono_now = now_mono_ms();
    time_t epoch_now = time(NULL);
    bool synced = (epoch_now > 1700000000LL);

    int best_idx = -1;
    int64_t best_rem = INT64_MAX;
    bool best_is_rel = false;

    xSemaphoreTake(s_time_mux, portMAX_DELAY);
    for (int i = 0; i < VOCAT_MAX_TIMERS; ++i) {
        if (!s_timers[i].active) continue;
        int64_t rem = INT64_MAX;
        if (s_timers[i].is_relative) {
            rem = (s_timers[i].fire_mono_ms - mono_now + 999) / 1000;
            if (rem < 0) rem = 0;
        } else if (synced) {
            rem = s_timers[i].fire_epoch - (int64_t)epoch_now;
            if (rem < 0) rem = 0;
        } else {
            rem = 86400; /* show clock alarm time even before SNTP sync */
        }
        if (rem < best_rem) {
            best_rem = rem;
            best_idx = i;
            best_is_rel = s_timers[i].is_relative;
        }
    }

    if (best_idx < 0) {
        xSemaphoreGive(s_time_mux);
        return false;
    }

    const vocat_timer_slot_t *t = &s_timers[best_idx];
    char short_lbl[12];
    strlcpy(short_lbl, t->label[0] ? t->label : (t->action == VOCAT_TIMER_ACT_WAKEUP ? "WAKE" : "TIMER"),
            sizeof(short_lbl));

    if (best_is_rel || (synced && best_rem < 3600 * 6)) {
        int h = (int)(best_rem / 3600);
        int m = (int)((best_rem % 3600) / 60);
        int s = (int)(best_rem % 60);
        if (h > 0) {
            snprintf(out, max_len, "%d:%02d:%02d %s", h, m, s, short_lbl);
        } else {
            snprintf(out, max_len, "%02d:%02d %s", m, s, short_lbl);
        }
    } else {
        snprintf(out, max_len, "%02u:%02u %s", (unsigned)t->hour, (unsigned)t->minute, short_lbl);
    }
    xSemaphoreGive(s_time_mux);
    return true;
}

/* =========================================================================
 * Shared JSON Tool Helpers (Realtime API + MCP /mcp + REST /api/timers)
 * ========================================================================= */

static cJSON *build_timers_array_locked(void)
{
    cJSON *arr = cJSON_CreateArray();
    int64_t mono_now = now_mono_ms();
    time_t epoch_now = time(NULL);
    bool synced = (epoch_now > 1700000000LL);

    for (int i = 0; i < VOCAT_MAX_TIMERS; ++i) {
        const vocat_timer_slot_t *t = &s_timers[i];
        if (!t->active) continue;

        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id", t->id);
        cJSON_AddStringToObject(o, "label", t->label);
        cJSON_AddStringToObject(o, "action", action_to_str(t->action));
        cJSON_AddStringToObject(o, "repeat", repeat_to_str(t->repeat));
        cJSON_AddBoolToObject(o, "persistent", !t->is_relative);

        int64_t rem = -1;
        char fire_str[32] = {0};
        if (t->is_relative) {
            rem = (t->fire_mono_ms - mono_now + 999) / 1000;
            if (rem < 0) rem = 0;
            if (synced) {
                time_t ft = epoch_now + (time_t)rem;
                struct tm lt;
                localtime_r(&ft, &lt);
                strftime(fire_str, sizeof(fire_str), "%H:%M:%S", &lt);
            }
        } else {
            if (synced) {
                rem = t->fire_epoch - (int64_t)epoch_now;
                if (rem < 0) rem = 0;
                time_t ft = (time_t)t->fire_epoch;
                struct tm lt;
                localtime_r(&ft, &lt);
                strftime(fire_str, sizeof(fire_str), "%Y-%m-%d %H:%M", &lt);
            } else {
                snprintf(fire_str, sizeof(fire_str), "%02u:%02u", (unsigned)t->hour, (unsigned)t->minute);
            }
        }

        if (rem >= 0) cJSON_AddNumberToObject(o, "remaining_sec", (double)rem);
        if (fire_str[0]) cJSON_AddStringToObject(o, "fire_at", fire_str);
        if (t->wakeup_prompt[0]) cJSON_AddStringToObject(o, "wakeup_prompt", t->wakeup_prompt);
        cJSON_AddItemToArray(arr, o);
    }
    return arr;
}

cJSON *vocat_time_build_now_json(bool include_timers)
{
    cJSON *root = cJSON_CreateObject();
    time_t now = time(NULL);
    bool synced = (now > 1700000000LL);

    vocat_config_t *cfg = malloc(sizeof(vocat_config_t));
    char tz_name[64] = "Europe/Berlin";
    if (cfg) {
        vocat_config_get(cfg);
        if (cfg->timezone_name[0]) strlcpy(tz_name, cfg->timezone_name, sizeof(tz_name));
        free(cfg);
    }

    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddBoolToObject(root, "synced", synced);
    cJSON_AddStringToObject(root, "timezone", tz_name);
    cJSON_AddBoolToObject(root, "alarm_ringing", s_alarm_ringing);

    if (synced) {
        struct tm lt;
        localtime_r(&now, &lt);
        char iso[40], date_s[16], time_s[16], wday[16];
        strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%S%z", &lt);
        strftime(date_s, sizeof(date_s), "%Y-%m-%d", &lt);
        strftime(time_s, sizeof(time_s), "%H:%M:%S", &lt);
        strftime(wday, sizeof(wday), "%A", &lt);
        cJSON_AddStringToObject(root, "iso", iso);
        cJSON_AddStringToObject(root, "date", date_s);
        cJSON_AddStringToObject(root, "time", time_s);
        cJSON_AddStringToObject(root, "weekday", wday);
        cJSON_AddNumberToObject(root, "unix_epoch", (double)now);
    }

    if (include_timers) {
        xSemaphoreTake(s_time_mux, portMAX_DELAY);
        cJSON_AddItemToObject(root, "timers", build_timers_array_locked());
        xSemaphoreGive(s_time_mux);
    }
    return root;
}

static bool parse_at_string(const char *at, vocat_timer_repeat_t rep,
                            int64_t *out_epoch, uint8_t *out_h, uint8_t *out_m)
{
    if (!at || !at[0]) return false;
    time_t now = time(NULL);
    bool synced = (now > 1700000000LL);

    int Y = 0, M = 0, D = 0, h = 0, m = 0, sec = 0;
    if (sscanf(at, "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &m, &sec) >= 5 ||
        sscanf(at, "%d-%d-%d %d:%d:%d", &Y, &M, &D, &h, &m, &sec) >= 5) {
        if (h < 0 || h > 23 || m < 0 || m > 59) return false;
        struct tm lt = {0};
        lt.tm_year = Y - 1900;
        lt.tm_mon  = M - 1;
        lt.tm_mday = D;
        lt.tm_hour = h;
        lt.tm_min  = m;
        lt.tm_sec  = sec;
        lt.tm_isdst = -1;
        *out_h = (uint8_t)h;
        *out_m = (uint8_t)m;
        *out_epoch = (int64_t)mktime(&lt);
        return true;
    }

    if (sscanf(at, "%d:%d", &h, &m) == 2 && h >= 0 && h <= 23 && m >= 0 && m <= 59) {
        *out_h = (uint8_t)h;
        *out_m = (uint8_t)m;
        if (synced) {
            *out_epoch = compute_next_wallclock(h, m, rep, now);
        } else {
            *out_epoch = 0; /* will fire/recompute once SNTP syncs */
        }
        return true;
    }

    return false;
}

cJSON *vocat_time_handle_schedule_json(const cJSON *args)
{
    cJSON *res = cJSON_CreateObject();
    if (!args) {
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "missing arguments");
        return res;
    }

    const cJSON *j_dur = cJSON_GetObjectItem(args, "duration_seconds");
    const char *at_str = cJSON_GetStringValue(cJSON_GetObjectItem(args, "at"));
    const char *label  = cJSON_GetStringValue(cJSON_GetObjectItem(args, "label"));
    const char *act_s  = cJSON_GetStringValue(cJSON_GetObjectItem(args, "action"));
    const char *rep_s  = cJSON_GetStringValue(cJSON_GetObjectItem(args, "repeat"));
    const char *prompt = cJSON_GetStringValue(cJSON_GetObjectItem(args, "wakeup_prompt"));

    bool has_dur = cJSON_IsNumber(j_dur) && j_dur->valuedouble >= 1.0;
    bool has_at  = (at_str && at_str[0]);
    if (!has_dur && !has_at) {
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "provide either duration_seconds or at");
        return res;
    }

    vocat_timer_action_t act = str_to_action(act_s);
    vocat_timer_repeat_t rep = str_to_repeat(rep_s);

    xSemaphoreTake(s_time_mux, portMAX_DELAY);
    int slot_idx = -1;
    for (int i = 0; i < VOCAT_MAX_TIMERS; ++i) {
        if (!s_timers[i].active) {
            slot_idx = i;
            break;
        }
    }
    if (slot_idx < 0) {
        xSemaphoreGive(s_time_mux);
        cJSON_AddBoolToObject(res, "ok", false);
        cJSON_AddStringToObject(res, "error", "maximum 3 active timers reached; cancel one first");
        return res;
    }

    vocat_timer_slot_t t = {0};
    t.active = true;
    snprintf(t.id, sizeof(t.id), "t%d", slot_idx + 1);
    strlcpy(t.label, (label && label[0]) ? label : (act == VOCAT_TIMER_ACT_WAKEUP ? "Wakeup" : "Timer"),
            sizeof(t.label));
    t.action = act;
    t.repeat = rep;
    if (prompt) strlcpy(t.wakeup_prompt, prompt, sizeof(t.wakeup_prompt));

    if (has_dur) {
        uint32_t d = (uint32_t)j_dur->valuedouble;
        if (d > 604800U) d = 604800U;
        t.is_relative = true;
        t.duration_sec = d;
        t.fire_mono_ms = now_mono_ms() + (int64_t)d * 1000LL;
        t.repeat = VOCAT_TIMER_REP_NONE;
    } else {
        int64_t ep = 0;
        uint8_t hh = 0, mm = 0;
        if (!parse_at_string(at_str, rep, &ep, &hh, &mm)) {
            xSemaphoreGive(s_time_mux);
            cJSON_AddBoolToObject(res, "ok", false);
            cJSON_AddStringToObject(res, "error", "invalid 'at' format (use HH:MM or YYYY-MM-DDTHH:MM:SS)");
            return res;
        }
        t.is_relative = false;
        t.fire_epoch = ep;
        t.hour = hh;
        t.minute = mm;
    }

    s_timers[slot_idx] = t;
    if (!t.is_relative) {
        save_timers_nvs_locked();
    }
    xSemaphoreGive(s_time_mux);

    ESP_LOGI(TAG, "Scheduled timer %s (label='%s', rel=%d, dur=%lu, at=%02u:%02u, act=%s, rep=%s)",
             t.id, t.label, t.is_relative, (unsigned long)t.duration_sec,
             (unsigned)t.hour, (unsigned)t.minute, action_to_str(t.action), repeat_to_str(t.repeat));

    cJSON_AddBoolToObject(res, "ok", true);
    cJSON_AddStringToObject(res, "id", t.id);
    cJSON_AddStringToObject(res, "label", t.label);
    cJSON_AddStringToObject(res, "action", action_to_str(t.action));
    cJSON_AddStringToObject(res, "repeat", repeat_to_str(t.repeat));
    if (t.is_relative) {
        cJSON_AddNumberToObject(res, "duration_seconds", (double)t.duration_sec);
    } else {
        char hm[8];
        snprintf(hm, sizeof(hm), "%02u:%02u", (unsigned)t.hour, (unsigned)t.minute);
        cJSON_AddStringToObject(res, "at", hm);
    }
    return res;
}

static bool str_ieq(const char *a, const char *b)
{
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

cJSON *vocat_time_handle_manage_json(const cJSON *args)
{
    cJSON *res = cJSON_CreateObject();
    const char *op    = args ? cJSON_GetStringValue(cJSON_GetObjectItem(args, "op")) : "list";
    const char *id    = args ? cJSON_GetStringValue(cJSON_GetObjectItem(args, "id")) : NULL;
    const char *label = args ? cJSON_GetStringValue(cJSON_GetObjectItem(args, "label")) : NULL;
    if (!op) op = "list";

    if (strcmp(op, "stop_alarm") == 0) {
        vocat_time_stop_alarm();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "status", "alarm stopped");
        return res;
    }

    if (strcmp(op, "list") == 0) {
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddBoolToObject(res, "alarm_ringing", s_alarm_ringing);
        xSemaphoreTake(s_time_mux, portMAX_DELAY);
        cJSON_AddItemToObject(res, "timers", build_timers_array_locked());
        xSemaphoreGive(s_time_mux);
        return res;
    }

    if (strcmp(op, "cancel_all") == 0) {
        int cnt = 0;
        xSemaphoreTake(s_time_mux, portMAX_DELAY);
        for (int i = 0; i < VOCAT_MAX_TIMERS; ++i) {
            if (s_timers[i].active) {
                memset(&s_timers[i], 0, sizeof(s_timers[i]));
                cnt++;
            }
        }
        save_timers_nvs_locked();
        xSemaphoreGive(s_time_mux);
        vocat_time_stop_alarm();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddNumberToObject(res, "cancelled", cnt);
        return res;
    }

    if (strcmp(op, "cancel") == 0) {
        bool found = false;
        xSemaphoreTake(s_time_mux, portMAX_DELAY);
        for (int i = 0; i < VOCAT_MAX_TIMERS; ++i) {
            if (!s_timers[i].active) continue;
            if ((id && id[0] && str_ieq(s_timers[i].id, id)) ||
                (label && label[0] && str_ieq(s_timers[i].label, label))) {
                bool was_persist = !s_timers[i].is_relative;
                memset(&s_timers[i], 0, sizeof(s_timers[i]));
                if (was_persist) save_timers_nvs_locked();
                found = true;
                break;
            }
        }
        /* If neither id nor label matched and exactly 1 timer exists, cancel that one */
        if (!found && (!id || !id[0]) && (!label || !label[0])) {
            int only = -1, active_cnt = 0;
            for (int i = 0; i < VOCAT_MAX_TIMERS; ++i) {
                if (s_timers[i].active) { only = i; active_cnt++; }
            }
            if (active_cnt == 1 && only >= 0) {
                bool was_persist = !s_timers[only].is_relative;
                memset(&s_timers[only], 0, sizeof(s_timers[only]));
                if (was_persist) save_timers_nvs_locked();
                found = true;
            }
        }
        xSemaphoreGive(s_time_mux);

        cJSON_AddBoolToObject(res, "ok", found);
        if (!found) cJSON_AddStringToObject(res, "error", "timer not found");
        return res;
    }

    cJSON_AddBoolToObject(res, "ok", false);
    cJSON_AddStringToObject(res, "error", "unknown op");
    return res;
}

size_t vocat_time_get_snapshot(vocat_timer_view_t *out, size_t max_items)
{
    if (!out || max_items == 0 || !s_time_mux) return 0;
    size_t n = 0;
    int64_t mono_ms = now_mono_ms();
    time_t now_ep = time(NULL);
    bool synced = (now_ep >= 1700000000);

    xSemaphoreTake(s_time_mux, portMAX_DELAY);
    for (int i = 0; i < VOCAT_MAX_TIMERS && n < max_items; ++i) {
        const vocat_timer_slot_t *t = &s_timers[i];
        if (!t->active) continue;
        vocat_timer_view_t *v = &out[n++];
        memset(v, 0, sizeof(*v));
        v->active = true;
        strlcpy(v->id, t->id, sizeof(v->id));
        strlcpy(v->label, t->label, sizeof(v->label));
        v->action = t->action;
        v->repeat = t->repeat;
        v->is_relative = t->is_relative;
        v->hour = t->hour;
        v->minute = t->minute;
        if (t->is_relative) {
            int64_t rem = (t->fire_mono_ms - mono_ms + 999LL) / 1000LL;
            v->remaining_sec = (rem > 0) ? rem : 0;
        } else if (synced) {
            int64_t rem = t->fire_epoch - (int64_t)now_ep;
            v->remaining_sec = (rem > 0) ? rem : 0;
        } else {
            v->remaining_sec = -1;
        }
    }
    xSemaphoreGive(s_time_mux);
    return n;
}

bool vocat_time_cancel_by_id(const char *id)
{
    if (!id || !id[0] || !s_time_mux) return false;
    bool found = false;
    xSemaphoreTake(s_time_mux, portMAX_DELAY);
    for (int i = 0; i < VOCAT_MAX_TIMERS; ++i) {
        if (s_timers[i].active && str_ieq(s_timers[i].id, id)) {
            bool was_persist = !s_timers[i].is_relative;
            memset(&s_timers[i], 0, sizeof(s_timers[i]));
            if (was_persist) save_timers_nvs_locked();
            found = true;
            break;
        }
    }
    xSemaphoreGive(s_time_mux);
    if (found) {
        ESP_LOGI(TAG, "Cancelled timer %s from on-device UI", id);
    }
    return found;
}
