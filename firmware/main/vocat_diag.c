#include "vocat_diag.h"
#include "vocat_display.h"
#include "vocat_hal.h"
#include "vocat_time.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "vocat_diag";

#define VOCAT_DIAG_MAX_ENTRIES 32

typedef struct {
    uint32_t seq;
    uint32_t uptime_ms;
    int64_t  epoch;
    vocat_diag_level_t level;
    char source[16];
    char code[28];
    char title[40];
    char message[192];
} diag_entry_t;

static SemaphoreHandle_t s_diag_mux = NULL;
static diag_entry_t s_entries[VOCAT_DIAG_MAX_ENTRIES];
static size_t s_head = 0;
static size_t s_count = 0;
static uint32_t s_seq = 0;

static bool s_has_active_error = false;
static diag_entry_t s_active_error;

static const char *level_str(vocat_diag_level_t lv)
{
    switch (lv) {
    case VOCAT_DIAG_ERROR: return "ERROR";
    case VOCAT_DIAG_WARN:  return "WARN";
    default:               return "INFO";
    }
}

void vocat_diag_init(void)
{
    if (!s_diag_mux) {
        s_diag_mux = xSemaphoreCreateMutex();
    }
}

static void format_ts(const diag_entry_t *e, char *out, size_t out_sz)
{
    if (e->epoch > 1700000000LL) {
        time_t t = (time_t)e->epoch;
        struct tm lt = {0};
        localtime_r(&t, &lt);
        strftime(out, out_sz, "%H:%M:%S", &lt);
    } else {
        uint32_t sec = e->uptime_ms / 1000U;
        snprintf(out, out_sz, "+%um%02us", (unsigned)(sec / 60U), (unsigned)(sec % 60U));
    }
}

static void append_entry_locked(vocat_diag_level_t level, const char *source,
                                const char *code, const char *title, const char *message,
                                diag_entry_t *out_copy)
{
    diag_entry_t *e = &s_entries[s_head];
    memset(e, 0, sizeof(*e));
    e->seq = ++s_seq;
    e->uptime_ms = vocat_hal_millis();
    e->epoch = vocat_time_is_synced() ? (int64_t)time(NULL) : 0;
    e->level = level;
    strlcpy(e->source, (source && source[0]) ? source : "SYSTEM", sizeof(e->source));
    strlcpy(e->code, (code && code[0]) ? code : "EVENT", sizeof(e->code));
    strlcpy(e->title, (title && title[0]) ? title : e->code, sizeof(e->title));
    strlcpy(e->message, (message && message[0]) ? message : "", sizeof(e->message));

    s_head = (s_head + 1U) % VOCAT_DIAG_MAX_ENTRIES;
    if (s_count < VOCAT_DIAG_MAX_ENTRIES) s_count++;
    if (out_copy) *out_copy = *e;
}

void vocat_diag_log(vocat_diag_level_t level, const char *source, const char *code,
                    const char *message)
{
    if (!s_diag_mux) vocat_diag_init();
    if (!s_diag_mux) return;

    xSemaphoreTake(s_diag_mux, portMAX_DELAY);
    append_entry_locked(level, source, code, code, message, NULL);
    xSemaphoreGive(s_diag_mux);
}

void vocat_diag_report_error(const char *source, const char *code,
                             const char *display_title, const char *detail_message,
                             bool show_on_display, uint32_t duration_ms)
{
    if (!s_diag_mux) vocat_diag_init();

    const char *src = (source && source[0]) ? source : "SYSTEM";
    const char *cd  = (code && code[0]) ? code : "ERROR";
    const char *ttl = (display_title && display_title[0]) ? display_title : "FEHLER";
    const char *msg = (detail_message && detail_message[0]) ? detail_message : ttl;

    ESP_LOGE(TAG, "[%s/%s] %s: %s", src, cd, ttl, msg);

    if (s_diag_mux) {
        xSemaphoreTake(s_diag_mux, portMAX_DELAY);
        diag_entry_t copy;
        append_entry_locked(VOCAT_DIAG_ERROR, src, cd, ttl, msg, &copy);
        s_active_error = copy;
        s_has_active_error = true;
        xSemaphoreGive(s_diag_mux);
    }

    if (show_on_display) {
        vocat_display_show_error(ttl, msg, duration_ms > 0 ? duration_ms : 7500U);
    }
}

void vocat_diag_clear_error(const char *source)
{
    if (!s_diag_mux) return;
    xSemaphoreTake(s_diag_mux, portMAX_DELAY);
    if (s_has_active_error) {
        if (!source || !source[0] || strcmp(s_active_error.source, source) == 0) {
            s_has_active_error = false;
        }
    }
    xSemaphoreGive(s_diag_mux);
}

void vocat_diag_clear_all(void)
{
    if (!s_diag_mux) return;
    xSemaphoreTake(s_diag_mux, portMAX_DELAY);
    s_head = 0;
    s_count = 0;
    s_has_active_error = false;
    xSemaphoreGive(s_diag_mux);
}

static cJSON *entry_to_json(const diag_entry_t *e)
{
    cJSON *o = cJSON_CreateObject();
    char ts[24];
    format_ts(e, ts, sizeof(ts));
    cJSON_AddNumberToObject(o, "seq", e->seq);
    cJSON_AddStringToObject(o, "time", ts);
    cJSON_AddStringToObject(o, "level", level_str(e->level));
    cJSON_AddStringToObject(o, "source", e->source);
    cJSON_AddStringToObject(o, "code", e->code);
    cJSON_AddStringToObject(o, "title", e->title);
    cJSON_AddStringToObject(o, "message", e->message);
    return o;
}

void vocat_diag_add_status_fields(cJSON *root)
{
    if (!root) return;
    if (!s_diag_mux) {
        cJSON_AddStringToObject(root, "last_error", "");
        cJSON_AddStringToObject(root, "last_error_code", "");
        cJSON_AddStringToObject(root, "last_error_title", "");
        cJSON_AddStringToObject(root, "last_error_source", "");
        return;
    }
    xSemaphoreTake(s_diag_mux, portMAX_DELAY);
    if (s_has_active_error) {
        char ts[24];
        format_ts(&s_active_error, ts, sizeof(ts));
        cJSON_AddStringToObject(root, "last_error", s_active_error.message);
        cJSON_AddStringToObject(root, "last_error_code", s_active_error.code);
        cJSON_AddStringToObject(root, "last_error_title", s_active_error.title);
        cJSON_AddStringToObject(root, "last_error_source", s_active_error.source);
        cJSON_AddStringToObject(root, "last_error_time", ts);
    } else {
        cJSON_AddStringToObject(root, "last_error", "");
        cJSON_AddStringToObject(root, "last_error_code", "");
        cJSON_AddStringToObject(root, "last_error_title", "");
        cJSON_AddStringToObject(root, "last_error_source", "");
        cJSON_AddStringToObject(root, "last_error_time", "");
    }
    xSemaphoreGive(s_diag_mux);
}

cJSON *vocat_diag_build_json(void)
{
    cJSON *root = cJSON_CreateObject();
    if (!s_diag_mux) {
        cJSON_AddNullToObject(root, "active_error");
        cJSON_AddArrayToObject(root, "logs");
        return root;
    }
    xSemaphoreTake(s_diag_mux, portMAX_DELAY);
    if (s_has_active_error) {
        cJSON_AddItemToObject(root, "active_error", entry_to_json(&s_active_error));
    } else {
        cJSON_AddNullToObject(root, "active_error");
    }
    cJSON *arr = cJSON_AddArrayToObject(root, "logs");
    /* Return newest first so Web UI shows most recent operational events at top */
    for (size_t i = 0; i < s_count; ++i) {
        size_t idx = (s_head + VOCAT_DIAG_MAX_ENTRIES - 1U - i) % VOCAT_DIAG_MAX_ENTRIES;
        cJSON_AddItemToArray(arr, entry_to_json(&s_entries[idx]));
    }
    xSemaphoreGive(s_diag_mux);
    return root;
}
