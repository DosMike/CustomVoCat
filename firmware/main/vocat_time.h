#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VOCAT_MAX_TIMERS 3

typedef enum {
    VOCAT_TIMER_ACT_ALARM = 0,
    VOCAT_TIMER_ACT_WAKEUP,
    VOCAT_TIMER_ACT_ALARM_AND_WAKEUP,
} vocat_timer_action_t;

typedef enum {
    VOCAT_TIMER_REP_NONE = 0,
    VOCAT_TIMER_REP_DAILY,
    VOCAT_TIMER_REP_WEEKDAYS,
} vocat_timer_repeat_t;

esp_err_t vocat_time_init(void);
void      vocat_time_start_sntp(void);
void      vocat_time_apply_timezone(const char *posix_tz);
void      vocat_time_set_epoch(int64_t unix_sec);
bool      vocat_time_is_synced(void);

/* Alarm control */
bool      vocat_time_is_alarm_ringing(void);
void      vocat_time_stop_alarm(void);

/* Compact ASCII countdown/alarm badge for the 360x360 display (returns true if visible) */
bool      vocat_time_get_display_badge(char *out, size_t max_len);

/* Snapshot of active timers for on-device circular display menu */
typedef struct {
    bool                 active;
    char                 id[8];
    char                 label[28];
    vocat_timer_action_t action;
    vocat_timer_repeat_t repeat;
    bool                 is_relative;
    uint8_t              hour;
    uint8_t              minute;
    int64_t              remaining_sec; /* >= 0 if known, -1 if wall-clock unsynced */
} vocat_timer_view_t;

size_t    vocat_time_get_snapshot(vocat_timer_view_t *out, size_t max_items);
bool      vocat_time_cancel_by_id(const char *id);

/* Shared JSON tool handlers (used by Realtime API, MCP /mcp, and Web REST /api/timers) */
cJSON    *vocat_time_build_now_json(bool include_timers);
cJSON    *vocat_time_handle_schedule_json(const cJSON *args);
cJSON    *vocat_time_handle_manage_json(const cJSON *args);

#ifdef __cplusplus
}
#endif
