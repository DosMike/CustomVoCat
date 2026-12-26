#pragma once

#include "cJSON.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    VOCAT_DIAG_INFO = 0,
    VOCAT_DIAG_WARN = 1,
    VOCAT_DIAG_ERROR = 2,
} vocat_diag_level_t;

void vocat_diag_init(void);

/** Add a diagnostic log entry (INFO/WARN/ERROR). Does not automatically alter display. */
void vocat_diag_log(vocat_diag_level_t level, const char *source, const char *code,
                    const char *message);

/**
 * Report an operational error: records an ERROR entry, sets the sticky active
 * error banner for Web UI / API, and optionally displays a prominent red error
 * overlay on the VoCat LCD for duration_ms (default 7000 ms if 0).
 */
void vocat_diag_report_error(const char *source, const char *code,
                             const char *display_title, const char *detail_message,
                             bool show_on_display, uint32_t duration_ms);

/** Clear sticky active error banner (all sources if source == NULL, else only matching source). */
void vocat_diag_clear_error(const char *source);

/** Clear all diagnostic log entries and active error. */
void vocat_diag_clear_all(void);

/** Append last_error / last_error_code / last_error_source / last_error_title to a status JSON object. */
void vocat_diag_add_status_fields(cJSON *root);

/** Build JSON object { active_error: {...}|null, logs: [...] } for GET /api/logs. Caller frees cJSON. */
cJSON *vocat_diag_build_json(void);

#ifdef __cplusplus
}
#endif
