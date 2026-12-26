#include "vocat_display.h"
#include "vocat_audio.h"
#include "vocat_battery.h"
#include "vocat_config.h"
#include "vocat_hal.h"
#include "vocat_net.h"
#include "vocat_qr.h"
#include "vocat_realtime.h"
#include "vocat_time.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

/* Route stb_image allocations into 16 MB Octal PSRAM */
static void *stbi_psram_malloc(size_t sz)
{
    void *p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(sz);
}
static void *stbi_psram_realloc(void *ptr, size_t newsz)
{
    void *p = heap_caps_realloc(ptr, newsz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : realloc(ptr, newsz);
}
static void stbi_psram_free(void *ptr) { free(ptr); }

#define STBI_MALLOC(sz)        stbi_psram_malloc(sz)
#define STBI_REALLOC(p, newsz) stbi_psram_realloc(p, newsz)
#define STBI_FREE(p)           stbi_psram_free(p)
#define STBI_NO_STDIO
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_ONLY_BMP
#define STB_IMAGE_IMPLEMENTATION
#include "third_party/stb_image.h"

static const char *TAG = "vocat_disp";

static SemaphoreHandle_t s_disp_mux = NULL;
static vocat_ui_mood_t   s_mood = VOCAT_UI_IDLE;
static char              s_status_text[96] = "Booting...";
static float             s_audio_level = 0.0f;
static vocat_pad_cb_t    s_pad_cb = NULL;

/* Idle sleep / dimming state (30s drowsy -> 45s sleeping -> 60s clock @ 50% or off) */
static volatile uint32_t s_last_wake_ms = 0;
static volatile uint32_t s_debug_idle_offset_ms = 0;
static uint8_t           s_user_brightness = 90;
static uint8_t           s_applied_brightness = 100;
static const char       *s_sleep_state_str = "awake";

/* Image presentation buffer in PSRAM */
static uint16_t         *s_img_fb = NULL;
static bool              s_showing_image = false;
static uint32_t          s_img_expire_ms = 0;
static char              s_img_caption[96] = {0};

/* Prominent production error overlay (survives task cleanup until timeout or tap) */
static bool              s_showing_error = false;
static uint32_t          s_err_expire_ms = 0;
static char              s_err_title[40] = {0};
static char              s_err_detail[160] = {0};

/* Vertical clipping window for scrollable menu sub-pages */
static int               s_clip_y_min = 0;
static int               s_clip_y_max = VOCAT_DISPLAY_HEIGHT;

/* Swipe-down circular Icon Menu state */
typedef enum {
    MENU_NONE = 0,
    MENU_TOP,
    MENU_SETTINGS,
    MENU_TIMERS,
    MENU_BATTERY,
    MENU_WIFI_INFO,
    MENU_VOLUME,
    MENU_BRIGHTNESS,
    MENU_REBOOT_CONFIRM,
} vocat_menu_screen_t;

static vocat_menu_screen_t s_menu = MENU_NONE;
static int                 s_top_idx = 0;       /* 0=Einstellungen, 1=Timer, 2=Akku, 3=Neustart */
static int                 s_settings_idx = 0;  /* 0=WiFi, 1=Lautstaerke, 2=Helligkeit */
static int                 s_menu_scroll_y = 0;
static bool                s_wifi_reset_armed = false;
static char                s_timer_del_armed_id[8] = {0};
static bool                s_rebooting_now = false;
static char                s_wifi_qr_url[48] = {0};
static uint8_t             s_wifi_qr_mat[VOCAT_QR_SIZE * VOCAT_QR_SIZE];
static bool                s_wifi_qr_ok = false;

/* Compact 5x7 uppercase/ASCII + German UTF-8 (Ä, Ö, Ü, ß, °) bitmap font */
static const uint8_t FONT5X7[][5] = {
    [' ' - 32] = {0x00,0x00,0x00,0x00,0x00}, ['!' - 32] = {0x00,0x00,0x5F,0x00,0x00},
    ['%' - 32] = {0x23,0x13,0x08,0x64,0x62}, ['(' - 32] = {0x00,0x1C,0x22,0x41,0x00},
    [')' - 32] = {0x00,0x41,0x22,0x1C,0x00}, ['+' - 32] = {0x08,0x08,0x3E,0x08,0x08},
    [',' - 32] = {0x00,0x50,0x30,0x00,0x00}, ['-' - 32] = {0x08,0x08,0x08,0x08,0x08},
    ['.' - 32] = {0x00,0x60,0x60,0x00,0x00}, ['/' - 32] = {0x20,0x10,0x08,0x04,0x02},
    ['0' - 32] = {0x3E,0x51,0x49,0x45,0x3E}, ['1' - 32] = {0x00,0x42,0x7F,0x40,0x00},
    ['2' - 32] = {0x42,0x61,0x51,0x49,0x46}, ['3' - 32] = {0x21,0x41,0x45,0x4B,0x31},
    ['4' - 32] = {0x18,0x14,0x12,0x7F,0x10}, ['5' - 32] = {0x27,0x45,0x45,0x45,0x39},
    ['6' - 32] = {0x3C,0x4A,0x49,0x49,0x30}, ['7' - 32] = {0x01,0x71,0x09,0x05,0x03},
    ['8' - 32] = {0x36,0x49,0x49,0x49,0x36}, ['9' - 32] = {0x06,0x49,0x49,0x29,0x1E},
    [':' - 32] = {0x00,0x36,0x36,0x00,0x00}, ['?' - 32] = {0x02,0x01,0x51,0x09,0x06},
    ['A' - 32] = {0x7E,0x11,0x11,0x11,0x7E}, ['B' - 32] = {0x7F,0x49,0x49,0x49,0x36},
    ['C' - 32] = {0x3E,0x41,0x41,0x41,0x22}, ['D' - 32] = {0x7F,0x41,0x41,0x22,0x1C},
    ['E' - 32] = {0x7F,0x49,0x49,0x49,0x41}, ['F' - 32] = {0x7F,0x09,0x09,0x09,0x01},
    ['G' - 32] = {0x3E,0x41,0x49,0x49,0x7A}, ['H' - 32] = {0x7F,0x08,0x08,0x08,0x7F},
    ['I' - 32] = {0x00,0x41,0x7F,0x41,0x00}, ['J' - 32] = {0x20,0x40,0x41,0x3F,0x01},
    ['K' - 32] = {0x7F,0x08,0x14,0x22,0x41}, ['L' - 32] = {0x7F,0x40,0x40,0x40,0x40},
    ['M' - 32] = {0x7F,0x02,0x0C,0x02,0x7F}, ['N' - 32] = {0x7F,0x04,0x08,0x10,0x7F},
    ['O' - 32] = {0x3E,0x41,0x41,0x41,0x3E}, ['P' - 32] = {0x7F,0x09,0x09,0x09,0x06},
    ['Q' - 32] = {0x3E,0x41,0x51,0x21,0x5E}, ['R' - 32] = {0x7F,0x09,0x19,0x29,0x46},
    ['S' - 32] = {0x46,0x49,0x49,0x49,0x31}, ['T' - 32] = {0x01,0x01,0x7F,0x01,0x01},
    ['U' - 32] = {0x3F,0x40,0x40,0x40,0x3F}, ['V' - 32] = {0x1F,0x20,0x40,0x20,0x1F},
    ['W' - 32] = {0x3F,0x40,0x38,0x40,0x3F}, ['X' - 32] = {0x63,0x14,0x08,0x14,0x63},
    ['Y' - 32] = {0x07,0x08,0x70,0x08,0x07}, ['Z' - 32] = {0x61,0x51,0x49,0x45,0x43},
    ['_' - 32] = {0x40,0x40,0x40,0x40,0x40},
};

/* Extended German glyphs (UTF-8 decoded to internal codes 0x80..0x84) */
static const uint8_t FONT5X7_DE[][5] = {
    {0x78,0x15,0x14,0x15,0x78}, /* 0: Ä / ä */
    {0x38,0x45,0x44,0x45,0x38}, /* 1: Ö / ö */
    {0x3C,0x41,0x40,0x41,0x3C}, /* 2: Ü / ü */
    {0x7E,0x01,0x49,0x49,0x36}, /* 3: ß     */
    {0x06,0x09,0x09,0x06,0x00}, /* 4: °     */
};

/* Decode UTF-8 string into glyph codes (ASCII 32..95 or 0x80..0x84 for Ä Ö Ü ß °) */
static int decode_utf8_glyphs(const char *txt, uint8_t *out, int max_out)
{
    int n = 0;
    const unsigned char *p = (const unsigned char *)txt;
    while (*p && n < max_out) {
        if (*p == 0xC3 && p[1]) {
            unsigned char b = p[1];
            if (b == 0x84 || b == 0xA4)      out[n++] = 0x80; /* Ä / ä */
            else if (b == 0x96 || b == 0xB6) out[n++] = 0x81; /* Ö / ö */
            else if (b == 0x9C || b == 0xBC) out[n++] = 0x82; /* Ü / ü */
            else if (b == 0x9F)              out[n++] = 0x83; /* ß */
            else                             out[n++] = '?';
            p += 2;
        } else if (*p == 0xC2 && p[1] == 0xB0) {
            out[n++] = 0x84; /* ° */
            p += 2;
        } else if (*p >= 0xC0) {
            /* Skip other multi-byte UTF-8 gracefully */
            p++;
            while ((*p & 0xC0) == 0x80) p++;
            out[n++] = ' ';
        } else {
            out[n++] = (uint8_t)toupper(*p);
            p++;
        }
    }
    return n;
}

static void draw_glyph_clipped(uint16_t *fb, int x, int y, uint8_t g, int scale, uint16_t color,
                               int clip_x0, int clip_x1)
{
    if (clip_x0 < 0) clip_x0 = 0;
    if (clip_x1 > VOCAT_DISPLAY_WIDTH) clip_x1 = VOCAT_DISPLAY_WIDTH;
    if (x + 5 * scale <= clip_x0 || x >= clip_x1) return;

    const uint8_t *col_data = FONT5X7[0];
    if (g >= 0x80 && g < (uint8_t)(0x80 + sizeof(FONT5X7_DE) / sizeof(FONT5X7_DE[0]))) {
        col_data = FONT5X7_DE[g - 0x80];
    } else {
        int idx = (int)g - 32;
        if (idx >= 0 && idx < (int)(sizeof(FONT5X7) / sizeof(FONT5X7[0]))) {
            col_data = FONT5X7[idx];
        }
    }
    for (int col = 0; col < 5; ++col) {
        uint8_t bits = col_data[col];
        for (int row = 0; row < 7; ++row) {
            if (bits & (1U << row)) {
                for (int sy = 0; sy < scale; ++sy) {
                    int py = y + row * scale + sy;
                    if (py < s_clip_y_min || py >= s_clip_y_max) continue;
                    for (int sx = 0; sx < scale; ++sx) {
                        int px = x + col * scale + sx;
                        if (px >= clip_x0 && px < clip_x1) {
                            fb[py * VOCAT_DISPLAY_WIDTH + px] = color;
                        }
                    }
                }
            }
        }
    }
}

static void draw_glyph(uint16_t *fb, int x, int y, uint8_t g, int scale, uint16_t color)
{
    draw_glyph_clipped(fb, x, y, g, scale, color, 0, VOCAT_DISPLAY_WIDTH);
}

static uint32_t fnv1a_str(const char *s)
{
    uint32_t h = 2166136261U;
    if (!s) return h;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        h ^= (uint32_t)(*p);
        h *= 16777619U;
    }
    return h;
}

/* Smooth pixel marquee inside [x_left, x_right): centers short text, scrolls long text seamlessly */
static void draw_text_marquee_centered(uint16_t *fb, int cy, int x_left, int x_right,
                                       const char *txt, int scale, uint16_t color,
                                       uint32_t now_ms, uint32_t *state_hash, uint32_t *state_t0_ms)
{
    if (!txt || !txt[0] || x_right <= x_left) return;
    uint8_t glyphs[128];
    int len = decode_utf8_glyphs(txt, glyphs, (int)(sizeof(glyphs) - 1));
    if (len <= 0) return;

    int char_w = 6 * scale;
    int text_w = len * char_w;
    int win_w  = x_right - x_left;

    if (text_w <= win_w) {
        int x0 = x_left + (win_w - text_w) / 2;
        for (int i = 0; i < len; ++i) {
            draw_glyph_clipped(fb, x0 + i * char_w, cy, glyphs[i], scale, color, x_left, x_right);
        }
        return;
    }

    uint32_t h = fnv1a_str(txt);
    if (state_hash && state_t0_ms && *state_hash != h) {
        *state_hash  = h;
        *state_t0_ms = now_ms;
    }
    uint32_t t0 = state_t0_ms ? *state_t0_ms : 0;

    static const uint8_t sep_g[7] = {' ', ' ', ' ', '-', ' ', ' ', ' '};
    int sep_w  = 7 * char_w;
    int loop_w = text_w + sep_w;

    const uint32_t pause_ms = 1600U;
    const uint32_t speed_px = 42U; /* pixels per second */
    uint32_t scroll_ms = (uint32_t)(((uint64_t)loop_w * 1000ULL) / speed_px);
    if (scroll_ms < 500U) scroll_ms = 500U;
    uint32_t cycle_ms = pause_ms + scroll_ms;
    uint32_t elapsed  = (now_ms - t0) % cycle_ms;
    int offset_px = (elapsed <= pause_ms)
                        ? 0
                        : (int)(((uint64_t)(elapsed - pause_ms) * speed_px) / 1000ULL);
    if (offset_px >= loop_w) offset_px %= loop_w;

    int base_x = x_left - offset_px;
    /* Copy 1 */
    for (int i = 0; i < len; ++i) {
        int gx = base_x + i * char_w;
        if (gx + char_w > x_left && gx < x_right) {
            draw_glyph_clipped(fb, gx, cy, glyphs[i], scale, color, x_left, x_right);
        }
    }
    /* Separator */
    int sep_x = base_x + text_w;
    for (int i = 0; i < 7; ++i) {
        int gx = sep_x + i * char_w;
        if (gx + char_w > x_left && gx < x_right) {
            draw_glyph_clipped(fb, gx, cy, sep_g[i], scale, color, x_left, x_right);
        }
    }
    /* Copy 2 (wrap-around) */
    int copy2_x = base_x + loop_w;
    for (int i = 0; i < len; ++i) {
        int gx = copy2_x + i * char_w;
        if (gx + char_w > x_left && gx < x_right) {
            draw_glyph_clipped(fb, gx, cy, glyphs[i], scale, color, x_left, x_right);
        }
    }
}

static void draw_text_left(uint16_t *fb, int x0, int cy, const char *txt, int scale, uint16_t color, int max_chars)
{
    if (!txt || !txt[0]) return;
    uint8_t glyphs[36];
    int cap = (max_chars > 0 && max_chars < 34) ? max_chars : 34;
    int len = decode_utf8_glyphs(txt, glyphs, cap);
    int char_w = 6 * scale;
    for (int i = 0; i < len; ++i) {
        draw_glyph(fb, x0 + i * char_w, cy, glyphs[i], scale, color);
    }
}

static void draw_text_centered(uint16_t *fb, int cy, const char *txt, int scale, uint16_t color)
{
    if (!txt || !txt[0]) return;
    uint8_t glyphs[28];
    int len = decode_utf8_glyphs(txt, glyphs, 26);
    if (len <= 0) return;
    int char_w = 6 * scale;
    int total_w = len * char_w;
    int x0 = (VOCAT_DISPLAY_WIDTH - total_w) / 2;
    for (int i = 0; i < len; ++i) {
        draw_glyph(fb, x0 + i * char_w, cy, glyphs[i], scale, color);
    }
}

static void fill_circle(uint16_t *fb, int cx, int cy, int r, uint16_t color)
{
    if (r <= 0) return;
    int r2 = r * r;
    int y0 = cy - r < s_clip_y_min ? s_clip_y_min : cy - r;
    int y1 = cy + r >= s_clip_y_max ? s_clip_y_max - 1 : cy + r;
    for (int y = y0; y <= y1; ++y) {
        int dy = y - cy;
        int dx_max = (int)sqrtf((float)(r2 - dy * dy));
        int x0 = cx - dx_max < 0 ? 0 : cx - dx_max;
        int x1 = cx + dx_max >= VOCAT_DISPLAY_WIDTH ? VOCAT_DISPLAY_WIDTH - 1 : cx + dx_max;
        uint16_t *row = &fb[y * VOCAT_DISPLAY_WIDTH];
        for (int x = x0; x <= x1; ++x) row[x] = color;
    }
}

static void draw_ring(uint16_t *fb, int cx, int cy, int r_in, int r_out, uint16_t color)
{
    int ri2 = r_in * r_in, ro2 = r_out * r_out;
    int y0 = cy - r_out < s_clip_y_min ? s_clip_y_min : cy - r_out;
    int y1 = cy + r_out >= s_clip_y_max ? s_clip_y_max - 1 : cy + r_out;
    for (int y = y0; y <= y1; ++y) {
        int dy2 = (y - cy) * (y - cy);
        int x0 = cx - r_out < 0 ? 0 : cx - r_out;
        int x1 = cx + r_out >= VOCAT_DISPLAY_WIDTH ? VOCAT_DISPLAY_WIDTH - 1 : cx + r_out;
        uint16_t *row = &fb[y * VOCAT_DISPLAY_WIDTH];
        for (int x = x0; x <= x1; ++x) {
            int d2 = (x - cx) * (x - cx) + dy2;
            if (d2 >= ri2 && d2 <= ro2) row[x] = color;
        }
    }
}

static void fill_rounded_rect(uint16_t *fb, int x, int y, int w, int h, int rad, uint16_t color)
{
    if (w <= 0 || h <= 0) return;
    if (rad * 2 > w) rad = w / 2;
    if (rad * 2 > h) rad = h / 2;
    for (int py = y; py < y + h; ++py) {
        if (py < s_clip_y_min || py >= s_clip_y_max) continue;
        uint16_t *row = &fb[py * VOCAT_DISPLAY_WIDTH];
        for (int px = x; px < x + w; ++px) {
            if ((unsigned)px >= VOCAT_DISPLAY_WIDTH) continue;
            int dx = 0, dy = 0;
            if (px < x + rad) dx = (x + rad) - px;
            else if (px >= x + w - rad) dx = px - (x + w - rad - 1);
            if (py < y + rad) dy = (y + rad) - py;
            else if (py >= y + h - rad) dy = py - (y + h - rad - 1);
            if (dx * dx + dy * dy <= rad * rad) row[px] = color;
        }
    }
}

static void fill_rect(uint16_t *fb, int x, int y, int w, int h, uint16_t color)
{
    for (int py = y; py < y + h; ++py) {
        if (py < s_clip_y_min || py >= s_clip_y_max) continue;
        uint16_t *row = &fb[py * VOCAT_DISPLAY_WIDTH];
        for (int px = x; px < x + w; ++px) {
            if ((unsigned)px < VOCAT_DISPLAY_WIDTH) row[px] = color;
        }
    }
}

static void draw_tri_right(uint16_t *fb, int x, int y, int w, int h, uint16_t color)
{
    int half = h / 2;
    if (half < 1) half = 1;
    for (int row = 0; row < h; ++row) {
        int dist = abs(row - half);
        int span = (w * (half - dist + 1)) / (half + 1);
        if (span < 1) span = 1;
        fill_rect(fb, x, y + row, span, 1, color);
    }
}

static void draw_tri_left(uint16_t *fb, int x, int y, int w, int h, uint16_t color)
{
    int half = h / 2;
    if (half < 1) half = 1;
    for (int row = 0; row < h; ++row) {
        int dist = abs(row - half);
        int span = (w * (half - dist + 1)) / (half + 1);
        if (span < 1) span = 1;
        fill_rect(fb, x + (w - span), y + row, span, 1, color);
    }
}

static void draw_line_thick(uint16_t *fb, int x0, int y0, int x1, int y1, int thick, uint16_t color)
{
    int steps = abs(x1 - x0);
    if (abs(y1 - y0) > steps) steps = abs(y1 - y0);
    if (steps < 1) steps = 1;
    int half = thick / 2;
    for (int i = 0; i <= steps; ++i) {
        int px = x0 + ((x1 - x0) * i) / steps;
        int py = y0 + ((y1 - y0) * i) / steps;
        fill_rect(fb, px - half, py - half, thick, thick, color);
    }
}

/* Always-accessible compact circular Mic-Mute icon at bottom edge */
#define MIC_ICON_CX     180
#define MIC_ICON_CY     328
#define MIC_ICON_R       17

static void draw_mic_mute_icon(uint16_t *fb, bool muted, bool rt_active)
{
    uint16_t bg     = muted ? vocat_rgb565(175, 34, 38)   : vocat_rgb565(22, 30, 46);
    uint16_t border = muted ? vocat_rgb565(255, 115, 105) :
                      (rt_active ? vocat_rgb565(80, 225, 145) : vocat_rgb565(64, 88, 122));
    uint16_t fg     = muted ? vocat_rgb565(255, 240, 240) : vocat_rgb565(205, 222, 242);

    fill_circle(fb, MIC_ICON_CX, MIC_ICON_CY, MIC_ICON_R, border);
    fill_circle(fb, MIC_ICON_CX, MIC_ICON_CY, MIC_ICON_R - 2, bg);

    /* Crisp vector microphone glyph */
    fill_rounded_rect(fb, MIC_ICON_CX - 3, MIC_ICON_CY - 10, 6, 11, 3, fg);
    fill_rect(fb, MIC_ICON_CX - 6, MIC_ICON_CY - 4, 2, 6, fg);
    fill_rect(fb, MIC_ICON_CX + 4, MIC_ICON_CY - 4, 2, 6, fg);
    fill_rect(fb, MIC_ICON_CX - 6, MIC_ICON_CY + 2, 12, 2, fg);
    fill_rect(fb, MIC_ICON_CX - 1, MIC_ICON_CY + 4, 2, 4, fg);
    fill_rect(fb, MIC_ICON_CX - 4, MIC_ICON_CY + 8, 8, 2, fg);

    /* Clear diagonal slash when muted */
    if (muted) {
        draw_line_thick(fb, MIC_ICON_CX - 10, MIC_ICON_CY - 8, MIC_ICON_CX + 10, MIC_ICON_CY + 12, 2, bg);
        draw_line_thick(fb, MIC_ICON_CX - 10, MIC_ICON_CY - 10, MIC_ICON_CX + 10, MIC_ICON_CY + 10, 3, vocat_rgb565(255, 250, 250));
    }
}

/* On-screen Touch Media Controls (visible during media playback when no Voice Session is active) */
#define MEDIA_BTN_Y     258
#define MEDIA_BTN_H      40
#define MEDIA_PREV_X     76
#define MEDIA_PREV_W     46
#define MEDIA_PLAY_X    128
#define MEDIA_PLAY_W     52
#define MEDIA_NEXT_X    186
#define MEDIA_NEXT_W     46
#define MEDIA_STOP_X    238
#define MEDIA_STOP_W     46

/* Pre-rendered Version 2 (25x25, EC-L) QR code for: "WIFI:T:nopass;S:VoCat-Setup;;" (100 bytes in flash) */
#define WIFI_QR_SIZE 25
static const uint32_t WIFI_SETUP_QR_ROWS[WIFI_QR_SIZE] = {
    0x01FC5C7FU, 0x01046641U, 0x0175585DU, 0x0174095DU, 0x01759B5DU,
    0x01042041U, 0x01FD557FU, 0x0000DC00U, 0x00316AE3U, 0x017BDB82U,
    0x01FD94DEU, 0x01BCD32EU, 0x00EC8BFDU, 0x01494837U, 0x0195C2D9U,
    0x00CFC5B5U, 0x01DF2561U, 0x01D1AD00U, 0x01353B7FU, 0x01B14741U,
    0x009FC45DU, 0x01E68C5DU, 0x012AA25DU, 0x0115C341U, 0x01091D7FU,
};

static void render_ap_setup_screen(uint16_t *fb)
{
    uint16_t bg     = vocat_rgb565(12, 16, 26);
    uint16_t orange = vocat_rgb565(255, 145, 45);
    uint16_t white  = vocat_rgb565(255, 255, 255);
    uint16_t black  = vocat_rgb565(0, 0, 0);
    uint16_t cyan   = vocat_rgb565(120, 225, 255);
    uint16_t muted  = vocat_rgb565(180, 195, 215);

    size_t total = VOCAT_DISPLAY_WIDTH * VOCAT_DISPLAY_HEIGHT;
    for (size_t i = 0; i < total; ++i) fb[i] = bg;

    draw_ring(fb, 180, 180, 171, 178, orange);
    draw_text_centered(fb, 32, "WLAN SETUP", 2, orange);

    /* Crisp ISO-compliant white quiet-zone card (173x173 -> 24px / ~4.8 module quiet zone) */
    fill_rounded_rect(fb, 94, 62, 173, 173, 12, white);

    const int mod = 5;
    const int qr_x0 = 118;
    const int qr_y0 = 86;
    for (int r = 0; r < WIFI_QR_SIZE; ++r) {
        uint32_t bits = WIFI_SETUP_QR_ROWS[r];
        for (int c = 0; c < WIFI_QR_SIZE; ++c) {
            if (bits & (1U << c)) {
                int px0 = qr_x0 + c * mod;
                int py0 = qr_y0 + r * mod;
                for (int dy = 0; dy < mod; ++dy) {
                    uint16_t *row = &fb[(py0 + dy) * VOCAT_DISPLAY_WIDTH + px0];
                    for (int dx = 0; dx < mod; ++dx) row[dx] = black;
                }
            }
        }
    }

    draw_text_centered(fb, 250, "SSID: VOCAT-SETUP", 2, white);
    draw_text_centered(fb, 276, "HTTP://192.168.4.1", 2, cyan);
    draw_text_centered(fb, 302, "OFFEN - KEIN PW", 2, muted);
}

static void apply_hw_brightness_if_changed(uint8_t target)
{
    if (target != s_applied_brightness) {
        s_applied_brightness = target;
        vocat_hal_display_set_brightness(target);
    }
}

static void draw_low_battery_top_badge(uint16_t *fb, uint32_t now_ms)
{
    vocat_battery_status_t bat;
    vocat_battery_get_status(&bat);
    if (!bat.available || bat.charging || bat.percent >= 20) return;

    bool pulse = ((now_ms / 500U) & 1U) != 0;
    uint16_t red = pulse ? vocat_rgb565(255, 72, 72) : vocat_rgb565(205, 42, 46);
    uint16_t bg  = vocat_rgb565(12, 16, 26);

    /* Compact empty red battery icon + integer % centered at top edge (y=16..31) */
    const int bx = 152, by = 16, bw = 28, bh = 15;
    fill_rounded_rect(fb, bx, by, bw, bh, 3, red);
    fill_rounded_rect(fb, bx + 2, by + 2, bw - 4, bh - 4, 2, bg);
    fill_rounded_rect(fb, bx + bw, by + 4, 3, 7, 1, red);

    /* Tiny critical red sliver on far left only if > 5%, completely empty if <= 5% */
    if (bat.percent > 5) {
        fill_rect(fb, bx + 4, by + 4, 3, bh - 8, red);
    }

    char pct_s[8];
    snprintf(pct_s, sizeof(pct_s), "%u%%", (unsigned)bat.percent);
    draw_text_left(fb, bx + bw + 7, by + 4, pct_s, 1, vocat_rgb565(255, 115, 115), 5);
}

static void render_idle_clock_screen(uint16_t *fb, uint32_t now_ms, bool mic_muted)
{
    uint16_t bg    = vocat_rgb565(6, 9, 16);
    uint16_t ring  = vocat_rgb565(26, 56, 78);
    uint16_t fg    = vocat_rgb565(175, 222, 248);
    uint16_t sub   = vocat_rgb565(98, 128, 156);

    size_t total = VOCAT_DISPLAY_WIDTH * VOCAT_DISPLAY_HEIGHT;
    for (size_t i = 0; i < total; ++i) fb[i] = bg;

    draw_ring(fb, 180, 180, 173, 177, ring);
    draw_low_battery_top_badge(fb, now_ms);

    /* Optional top timer/alarm badge */
    char badge[40];
    if (vocat_time_get_display_badge(badge, sizeof(badge))) {
        uint8_t tmp_g[20];
        int blen = decode_utf8_glyphs(badge, tmp_g, 18);
        int pill_w = blen * 12 + 22;
        if (pill_w > 248) pill_w = 248;
        fill_rounded_rect(fb, 180 - pill_w / 2, 44, pill_w, 26, 12, vocat_rgb565(20, 30, 48));
        draw_text_centered(fb, 50, badge, 2, vocat_rgb565(120, 210, 235));
    }

    time_t now_t = time(NULL);
    struct tm lt = {0};
    localtime_r(&now_t, &lt);

    char hhmm[16];
    char dmy[40];
    bool colon_on = ((now_ms / 1000U) & 1U) == 0;
    if (vocat_time_is_synced() || lt.tm_year >= 120) {
        strftime(hhmm, sizeof(hhmm), colon_on ? "%H:%M" : "%H %M", &lt);
        strftime(dmy, sizeof(dmy), "%d.%m.%Y", &lt);
    } else {
        strlcpy(hhmm, "--:--", sizeof(hhmm));
        strlcpy(dmy, "WARTE AUF ZEIT", sizeof(dmy));
    }

    draw_text_centered(fb, 146, hhmm, 6, fg);
    draw_text_centered(fb, 214, dmy, 2, sub);

    if (mic_muted) {
        draw_mic_mute_icon(fb, true, false);
    }
}

static void draw_wrapped_error_lines(uint16_t *fb, const char *text, int y0, int max_chars, uint16_t color)
{
    if (!text || !text[0]) return;
    const char *p = text;
    for (int line = 0; line < 3 && *p; ++line) {
        while (*p == ' ') p++;
        if (!*p) break;
        char buf[48] = {0};
        size_t rem = strlen(p);
        if ((int)rem <= max_chars || line == 2) {
            size_t n = rem;
            if ((int)n > max_chars) n = (size_t)max_chars;
            if (n >= sizeof(buf)) n = sizeof(buf) - 1;
            /* Avoid cutting mid-UTF-8 multibyte sequence */
            while (n > 0 && (((unsigned char)p[n] & 0xC0U) == 0x80U)) n--;
            memcpy(buf, p, n);
            buf[n] = '\0';
            draw_text_centered(fb, y0 + line * 21, buf, 2, color);
            break;
        }
        int split = max_chars;
        while (split > 6 && p[split] != ' ' && p[split] != '-' && p[split] != ':') {
            split--;
        }
        if (split <= 6) {
            split = max_chars;
            while (split > 0 && (((unsigned char)p[split] & 0xC0U) == 0x80U)) split--;
        }
        size_t n = (size_t)split;
        if (n >= sizeof(buf)) n = sizeof(buf) - 1;
        memcpy(buf, p, n);
        buf[n] = '\0';
        draw_text_centered(fb, y0 + line * 21, buf, 2, color);
        p += split;
    }
}

static void render_error_overlay(uint16_t *fb, uint32_t now_ms)
{
    uint16_t bg = vocat_rgb565(18, 7, 9);
    size_t total = VOCAT_DISPLAY_WIDTH * VOCAT_DISPLAY_HEIGHT;
    for (size_t i = 0; i < total; ++i) fb[i] = bg;

    bool pulse = ((now_ms / 450U) & 1U) != 0;
    uint16_t ring_col = pulse ? vocat_rgb565(255, 72, 72) : vocat_rgb565(190, 42, 46);
    draw_ring(fb, 180, 180, 168, 178, ring_col);

    /* Top red warning badge */
    fill_rounded_rect(fb, 114, 32, 132, 26, 12, vocat_rgb565(185, 34, 38));
    draw_text_centered(fb, 38, "FEHLER", 2, vocat_rgb565(255, 245, 245));

    /* Central circular warning emblem (!) */
    fill_circle(fb, 180, 110, 34, vocat_rgb565(210, 46, 48));
    fill_circle(fb, 180, 110, 29, vocat_rgb565(42, 12, 16));
    fill_rounded_rect(fb, 175, 89, 10, 26, 4, vocat_rgb565(255, 220, 220));
    fill_circle(fb, 180, 126, 5, vocat_rgb565(255, 220, 220));

    /* Bold error title + up to 3-line German explanation */
    draw_text_centered(fb, 160, s_err_title[0] ? s_err_title : "SYSTEMFEHLER", 2, vocat_rgb565(255, 195, 195));
    draw_wrapped_error_lines(fb, s_err_detail, 192, 22, vocat_rgb565(245, 245, 250));

    /* Web UI IP hint + dismiss hint at bottom */
    char ip[32] = {0};
    vocat_net_get_ip(ip, sizeof(ip));
    if (ip[0] && strcmp(ip, "0.0.0.0") != 0) {
        char web_hint[56];
        snprintf(web_hint, sizeof(web_hint), "WEB-UI: HTTP://%s", ip);
        draw_text_centered(fb, 274, web_hint, 1, vocat_rgb565(155, 205, 245));
    }
    draw_text_centered(fb, 296, "TIPPEN: OK", 1, vocat_rgb565(180, 140, 145));
}

/* =========================================================================
 * Swipe-Down Circular Icon Menu & Scrollable Sub-Pages
 * ========================================================================= */

static void draw_menu_top_back_btn(uint16_t *fb, bool is_top_level)
{
    s_clip_y_min = 0;
    s_clip_y_max = VOCAT_DISPLAY_HEIGHT;
    const int cx = 180, cy = 32, r = 19;
    uint16_t border = is_top_level ? vocat_rgb565(92, 118, 152) : vocat_rgb565(82, 165, 215);
    uint16_t bg     = vocat_rgb565(22, 32, 48);
    fill_circle(fb, cx, cy, r, border);
    fill_circle(fb, cx, cy, r - 2, bg);

    if (is_top_level) {
        /* Crisp ✕ close icon */
        uint16_t fg = vocat_rgb565(232, 242, 255);
        draw_line_thick(fb, cx - 6, cy - 6, cx + 6, cy + 6, 3, fg);
        draw_line_thick(fb, cx + 6, cy - 6, cx - 6, cy + 6, 3, fg);
    } else {
        /* Crisp ↩ return/back icon */
        uint16_t fg = vocat_rgb565(135, 222, 255);
        /* Left-pointing arrowhead on upper arm */
        draw_tri_left(fb, cx - 10, cy - 8, 6, 9, fg);
        /* Upper bar -> right semicircular U-turn -> lower return bar */
        fill_rect(fb, cx - 4, cy - 5, 9, 3, fg);
        fill_circle(fb, cx + 5, cy + 1, 6, fg);
        fill_circle(fb, cx + 5, cy + 1, 3, bg);
        fill_rect(fb, cx - 4, cy - 2, 9, 6, bg);
        fill_rect(fb, cx - 6, cy + 4, 11, 3, fg);
    }
}

static void draw_icon_gear(uint16_t *fb, int cx, int cy, uint16_t fg, uint16_t bg)
{
    for (int i = 0; i < 8; ++i) {
        float ang = (float)i * 0.78539816f;
        int tx = cx + (int)(30.0f * cosf(ang));
        int ty = cy + (int)(30.0f * sinf(ang));
        fill_circle(fb, tx, ty, 8, fg);
    }
    fill_circle(fb, cx, cy, 26, fg);
    fill_circle(fb, cx, cy, 13, bg);
}

static void draw_icon_reboot(uint16_t *fb, int cx, int cy, uint16_t fg, uint16_t bg)
{
    draw_ring(fb, cx, cy, 20, 29, fg);
    /* Open gap at top of power ring + vertical stem */
    fill_rect(fb, cx - 10, cy - 34, 20, 22, bg);
    fill_rounded_rect(fb, cx - 5, cy - 35, 10, 32, 4, fg);
}

static void draw_icon_timer(uint16_t *fb, int cx, int cy, uint16_t fg, uint16_t bg)
{
    /* Classic alarm clock: outer face, two top bells, two bottom feet, and clock hands */
    fill_circle(fb, cx - 22, cy - 24, 9, fg);
    fill_circle(fb, cx + 22, cy - 24, 9, fg);
    draw_line_thick(fb, cx - 17, cy + 23, cx - 24, cy + 31, 4, fg);
    draw_line_thick(fb, cx + 17, cy + 23, cx + 24, cy + 31, 4, fg);
    fill_circle(fb, cx, cy + 2, 27, fg);
    fill_circle(fb, cx, cy + 2, 21, bg);
    /* Hands (pointing ~10:10 / 12:15) */
    draw_line_thick(fb, cx, cy + 2, cx, cy - 12, 4, fg);
    draw_line_thick(fb, cx, cy + 2, cx + 12, cy + 7, 4, fg);
    fill_circle(fb, cx, cy + 2, 4, fg);
}

static uint16_t battery_accent_color(const vocat_battery_status_t *bat)
{
    if (!bat || !bat->available) return vocat_rgb565(125, 148, 178);
    if (!bat->charging && bat->percent < 20) return vocat_rgb565(255, 78, 78);
    if (bat->charging) return vocat_rgb565(85, 245, 160);
    if (bat->percent >= 50) return vocat_rgb565(85, 235, 155);
    return vocat_rgb565(255, 195, 70);
}

static void draw_icon_battery(uint16_t *fb, int cx, int cy, const vocat_battery_status_t *bat,
                              uint16_t fg, uint16_t bg)
{
    /* Classic horizontal battery shell (64x38 + right terminal) with 4 diagonal charge segments */
    const int w = 64, h = 38;
    const int x0 = cx - (w / 2) - 2;
    const int y0 = cy - (h / 2);

    fill_rounded_rect(fb, x0, y0, w, h, 7, fg);
    fill_rounded_rect(fb, x0 + 4, y0 + 4, w - 8, h - 8, 4, bg);
    fill_rounded_rect(fb, x0 + w, cy - 9, 6, 18, 3, fg);

    int filled = 0;
    if (bat && bat->available) {
        if (bat->percent >= 80)      filled = 4;
        else if (bat->percent >= 55) filled = 3;
        else if (bat->percent >= 30) filled = 2;
        else if (bat->percent >= 12) filled = 1;
        else                         filled = 0;
    }

    uint16_t dim = vocat_rgb565(34, 46, 66);
    const int bar_h = 24;
    const int bar_top = cy - (bar_h / 2);
    for (int b = 0; b < 4; ++b) {
        uint16_t col = (b < filled) ? fg : dim;
        int bx0 = x0 + 8 + b * 11;
        for (int dy = 0; dy < bar_h; ++dy) {
            int py = bar_top + dy;
            if (py < s_clip_y_min || py >= s_clip_y_max) continue;
            int slant = ((bar_h - 1 - dy) * 4) / (bar_h - 1);
            int px0 = bx0 + slant;
            for (int dx = 0; dx < 8; ++dx) {
                int px = px0 + dx;
                if (px > x0 + 5 && px < x0 + w - 5 && (unsigned)px < VOCAT_DISPLAY_WIDTH) {
                    fb[py * VOCAT_DISPLAY_WIDTH + px] = col;
                }
            }
        }
    }
}

static void format_hm_duration(int32_t total_min, char *out, size_t out_sz)
{
    if (total_min < 0) {
        strlcpy(out, "--", out_sz);
        return;
    }
    unsigned long m = (unsigned long)total_min;
    if (m > 59999UL) m = 59999UL;
    if (m >= 60UL) {
        snprintf(out, out_sz, "%luH %02luM", m / 60UL, m % 60UL);
    } else {
        snprintf(out, out_sz, "%luM", m);
    }
}

static void draw_icon_wifi(uint16_t *fb, int cx, int cy, uint16_t fg)
{
    int base_y = cy + 20;
    fill_circle(fb, cx, base_y, 6, fg);
    const int radii[3] = { 18, 31, 44 };
    for (int k = 0; k < 3; ++k) {
        int r = radii[k];
        int r_in2 = (r - 5) * (r - 5);
        int r_out2 = r * r;
        for (int dy = -r; dy <= 0; ++dy) {
            for (int dx = -r; dx <= r; ++dx) {
                /* Upper 90-degree cone: |dx| <= -dy */
                if (abs(dx) > (-dy * 11) / 10) continue;
                int d2 = dx * dx + dy * dy;
                if (d2 >= r_in2 && d2 <= r_out2) {
                    int px = cx + dx, py = base_y + dy;
                    if ((unsigned)px < VOCAT_DISPLAY_WIDTH && py >= s_clip_y_min && py < s_clip_y_max) {
                        fb[py * VOCAT_DISPLAY_WIDTH + px] = fg;
                    }
                }
            }
        }
    }
}

static void draw_icon_volume(uint16_t *fb, int cx, int cy, uint16_t fg)
{
    /* Speaker body */
    fill_rounded_rect(fb, cx - 30, cy - 11, 14, 22, 3, fg);
    for (int col = 0; col < 18; ++col) {
        int half_h = 11 + col;
        fill_rect(fb, cx - 17 + col, cy - half_h, 1, half_h * 2, fg);
    }
    /* Sound waves (right arcs) */
    const int wr[2] = { 14, 25 };
    for (int k = 0; k < 2; ++k) {
        int r = wr[k];
        int ri2 = (r - 4) * (r - 4), ro2 = r * r;
        for (int dy = -r; dy <= r; ++dy) {
            for (int dx = 4; dx <= r; ++dx) {
                if (abs(dy) > (dx * 9) / 10) continue;
                int d2 = dx * dx + dy * dy;
                if (d2 >= ri2 && d2 <= ro2) {
                    int px = cx + 6 + dx, py = cy + dy;
                    if ((unsigned)px < VOCAT_DISPLAY_WIDTH && py >= s_clip_y_min && py < s_clip_y_max) {
                        fb[py * VOCAT_DISPLAY_WIDTH + px] = fg;
                    }
                }
            }
        }
    }
}

static void draw_icon_sun(uint16_t *fb, int cx, int cy, uint16_t fg)
{
    fill_circle(fb, cx, cy, 17, fg);
    for (int i = 0; i < 8; ++i) {
        float ang = (float)i * 0.78539816f;
        int x0 = cx + (int)(23.0f * cosf(ang));
        int y0 = cy + (int)(23.0f * sinf(ang));
        int x1 = cx + (int)(34.0f * cosf(ang));
        int y1 = cy + (int)(34.0f * sinf(ang));
        draw_line_thick(fb, x0, y0, x1, y1, 5, fg);
    }
}

static void render_carousel_menu(uint16_t *fb, bool is_top, int idx, int count)
{
    uint16_t bg = vocat_rgb565(10, 14, 24);
    size_t total = VOCAT_DISPLAY_WIDTH * VOCAT_DISPLAY_HEIGHT;
    for (size_t i = 0; i < total; ++i) fb[i] = bg;

    draw_ring(fb, 180, 180, 172, 178, vocat_rgb565(34, 62, 92));
    draw_menu_top_back_btn(fb, is_top);

    /* Left & Right navigation chevrons */
    uint16_t chev = vocat_rgb565(115, 145, 182);
    draw_tri_left(fb, 34, 152, 16, 26, chev);
    draw_tri_right(fb, 310, 152, 16, 26, chev);

    /* Center icon card */
    uint16_t card_bg = vocat_rgb565(20, 28, 44);
    uint16_t accent = vocat_rgb565(70, 215, 255);
    const char *title = "";
    char sub[40] = {0};

    if (is_top) {
        if (idx == 0) {
            accent = vocat_rgb565(70, 215, 255);
            title = "EINSTELLUNGEN";
            strlcpy(sub, "WIFI - TON - DISPLAY", sizeof(sub));
        } else if (idx == 1) {
            accent = vocat_rgb565(255, 195, 70);
            title = "TIMER";
            vocat_timer_view_t tv[VOCAT_MAX_TIMERS];
            size_t tcnt = vocat_time_get_snapshot(tv, VOCAT_MAX_TIMERS);
            if (vocat_time_is_alarm_ringing()) {
                strlcpy(sub, "ALARM AKTIV!", sizeof(sub));
            } else if (tcnt == 0) {
                strlcpy(sub, "KEINE AKTIV", sizeof(sub));
            } else {
                snprintf(sub, sizeof(sub), "%u AKTIV", (unsigned)tcnt);
            }
        } else if (idx == 2) {
            vocat_battery_status_t bat;
            vocat_battery_get_status(&bat);
            accent = battery_accent_color(&bat);
            title = "AKKU";
            if (!bat.available) {
                strlcpy(sub, "KEIN SENSOR / USB", sizeof(sub));
            } else if (bat.charging) {
                snprintf(sub, sizeof(sub), "%u%% - LÄDT", (unsigned)bat.percent);
            } else if (bat.time_to_empty_min >= 0) {
                char hm[20];
                format_hm_duration(bat.time_to_empty_min, hm, sizeof(hm));
                snprintf(sub, sizeof(sub), "%u%% - %s", (unsigned)bat.percent, hm);
            } else {
                snprintf(sub, sizeof(sub), "%u%%", (unsigned)bat.percent);
            }
        } else {
            accent = vocat_rgb565(255, 95, 95);
            title = "NEUSTART";
            strlcpy(sub, "GERÄT NEU STARTEN", sizeof(sub));
        }
    } else {
        if (idx == 0) {
            accent = vocat_rgb565(90, 200, 255);
            title = "WIFI";
            vocat_net_get_ssid(sub, sizeof(sub));
        } else if (idx == 1) {
            accent = vocat_rgb565(85, 235, 155);
            title = "LAUTSTÄRKE";
            vocat_media_status_t ms;
            vocat_media_get_status(&ms);
            snprintf(sub, sizeof(sub), "%u%%%s", (unsigned)ms.volume, ms.muted ? " (STUMM)" : "");
        } else {
            accent = vocat_rgb565(255, 195, 70);
            title = "HELLIGKEIT";
            snprintf(sub, sizeof(sub), "%u%%", (unsigned)s_user_brightness);
        }
    }

    fill_circle(fb, 180, 165, 66, accent);
    fill_circle(fb, 180, 165, 62, card_bg);

    if (is_top) {
        if (idx == 0)      draw_icon_gear(fb, 180, 165, accent, card_bg);
        else if (idx == 1) draw_icon_timer(fb, 180, 165, accent, card_bg);
        else if (idx == 2) {
            vocat_battery_status_t bat;
            vocat_battery_get_status(&bat);
            draw_icon_battery(fb, 180, 165, &bat, accent, card_bg);
        } else {
            draw_icon_reboot(fb, 180, 165, accent, card_bg);
        }
    } else {
        if (idx == 0)      draw_icon_wifi(fb, 180, 165, accent);
        else if (idx == 1) draw_icon_volume(fb, 180, 165, accent);
        else               draw_icon_sun(fb, 180, 165, accent);
    }

    draw_text_centered(fb, 246, title, 2, vocat_rgb565(242, 248, 255));
    if (sub[0]) {
        draw_text_centered(fb, 272, sub, 1, vocat_rgb565(145, 175, 210));
    }

    /* Pagination dots */
    int dot_gap = 18;
    int x0 = 180 - ((count - 1) * dot_gap) / 2;
    for (int i = 0; i < count; ++i) {
        if (i == idx) fill_circle(fb, x0 + i * dot_gap, 300, 5, accent);
        else          fill_circle(fb, x0 + i * dot_gap, 300, 3, vocat_rgb565(58, 76, 102));
    }
    draw_text_centered(fb, 318, "WISCHEN  -  TIPPEN: OK", 1, vocat_rgb565(96, 118, 148));
}

static void render_wifi_info_page(uint16_t *fb, uint32_t now_ms)
{
    uint16_t bg = vocat_rgb565(10, 14, 24);
    size_t total = VOCAT_DISPLAY_WIDTH * VOCAT_DISPLAY_HEIGHT;
    for (size_t i = 0; i < total; ++i) fb[i] = bg;

    draw_ring(fb, 180, 180, 172, 178, vocat_rgb565(42, 84, 128));

    /* Scrollable content clipped safely below the pinned top-center Back button */
    s_clip_y_min = 60;
    s_clip_y_max = 348;

    int sy = s_menu_scroll_y;
    char ssid[40] = {0}, ip[32] = {0};
    vocat_net_get_ssid(ssid, sizeof(ssid));
    vocat_net_get_ip(ip, sizeof(ip));
    int rssi = vocat_net_get_rssi();
    vocat_net_state_t ns = vocat_net_get_state();

    draw_text_centered(fb, 70 - sy, "WLAN INFO", 2, vocat_rgb565(95, 210, 255));

    /* Network info card */
    fill_rounded_rect(fb, 52, 98 - sy, 256, 76, 14, vocat_rgb565(20, 29, 46));
    char l1[44], l2[44], l3[44];
    snprintf(l1, sizeof(l1), "SSID: %.18s", ssid[0] ? ssid : "-");
    snprintf(l2, sizeof(l2), "IP: %s", ip[0] ? ip : "0.0.0.0");
    if (vocat_net_is_qemu() && ns == VOCAT_NET_CONNECTED) {
        snprintf(l3, sizeof(l3), "STATUS: VERBUNDEN (QEMU)");
    } else if (ns == VOCAT_NET_CONNECTED) {
        snprintf(l3, sizeof(l3), "VERBUNDEN (%d DBM)", rssi);
    } else if (ns == VOCAT_NET_AP_SETUP) {
        snprintf(l3, sizeof(l3), "STATUS: SETUP-AP AKTIV");
    } else {
        snprintf(l3, sizeof(l3), "STATUS: OFFLINE");
    }
    draw_text_centered(fb, 108 - sy, l1, 1, vocat_rgb565(235, 245, 255));
    draw_text_centered(fb, 128 - sy, l2, 2, vocat_rgb565(120, 245, 175));
    draw_text_centered(fb, 154 - sy, l3, 1, vocat_rgb565(155, 185, 220));

    /* Dynamic scannable QR code for Web UI (http://<ip>/) */
    char qr_url[48];
    if (ns == VOCAT_NET_AP_SETUP) {
        strlcpy(qr_url, "WIFI:T:nopass;S:VoCat-Setup;;", sizeof(qr_url));
    } else {
        snprintf(qr_url, sizeof(qr_url), "http://%s/", ip[0] ? ip : "192.168.4.1");
    }
    if (strcmp(qr_url, s_wifi_qr_url) != 0) {
        strlcpy(s_wifi_qr_url, qr_url, sizeof(s_wifi_qr_url));
        s_wifi_qr_ok = vocat_qr_encode_v2(s_wifi_qr_url, s_wifi_qr_mat);
    }

    int qr_top = 186 - sy;
    if (s_wifi_qr_ok) {
        const int sc = 4;
        const int qr_px = VOCAT_QR_SIZE * sc; /* 100 px */
        const int qz = 8;
        int fx = 180 - (qr_px / 2) - qz;
        fill_rounded_rect(fb, fx, qr_top, qr_px + 2 * qz, qr_px + 2 * qz, 10, vocat_rgb565(255, 255, 255));
        int ox = fx + qz, oy = qr_top + qz;
        for (int r = 0; r < VOCAT_QR_SIZE; ++r) {
            for (int c = 0; c < VOCAT_QR_SIZE; ++c) {
                if (s_wifi_qr_mat[r * VOCAT_QR_SIZE + c]) {
                    fill_rect(fb, ox + c * sc, oy + r * sc, sc, sc, vocat_rgb565(0, 0, 0));
                }
            }
        }
        draw_text_centered(fb, qr_top + qr_px + 2 * qz + 8,
                           ns == VOCAT_NET_AP_SETUP ? "QR: WLAN VERBINDEN" : "QR: WEB-UI ÖFFNEN",
                           1, vocat_rgb565(145, 190, 235));
    }

    /* Reset Wi-Fi button (revealed smoothly by scrolling down!) */
    int btn_y = 358 - sy;
    bool pulse = s_wifi_reset_armed && (((now_ms / 350U) & 1U) != 0);
    uint16_t r_border = pulse ? vocat_rgb565(255, 170, 120) : vocat_rgb565(245, 95, 95);
    uint16_t r_bg     = s_wifi_reset_armed ? vocat_rgb565(205, 36, 40) : vocat_rgb565(135, 32, 38);
    fill_rounded_rect(fb, 66, btn_y - 2, 228, 46, 15, r_border);
    fill_rounded_rect(fb, 68, btn_y,     224, 42, 13, r_bg);
    draw_text_centered(fb, btn_y + 14,
                       s_wifi_reset_armed ? "RESET BESTÄTIGEN?" : "WLAN ZURÜCKSETZEN",
                       2, vocat_rgb565(255, 245, 245));
    if (s_wifi_reset_armed) {
        draw_text_centered(fb, btn_y + 52, "NOCHMAL TIPPEN: AP SETUP", 1, vocat_rgb565(255, 175, 175));
    }

    s_clip_y_min = 0;
    s_clip_y_max = VOCAT_DISPLAY_HEIGHT;

    /* Subtle scroll indicator bar on right side & hint if scrollable content lies below */
    int max_scroll = 160;
    int bar_h = 34;
    int bar_y = 110 + (sy * 100) / max_scroll;
    fill_rounded_rect(fb, 336, 110, 4, 134, 2, vocat_rgb565(26, 36, 54));
    fill_rounded_rect(fb, 336, bar_y, 4, bar_h, 2, vocat_rgb565(95, 200, 255));
    if (sy < 30) {
        draw_text_centered(fb, 330, "V  WEITER SCROLLEN  V", 1, vocat_rgb565(120, 160, 200));
    }

    /* Always draw pinned top-center Back button last so nothing overlaps it */
    draw_menu_top_back_btn(fb, false);
}

static void render_slider_page(uint16_t *fb, bool is_volume)
{
    uint16_t bg = vocat_rgb565(10, 14, 24);
    size_t total = VOCAT_DISPLAY_WIDTH * VOCAT_DISPLAY_HEIGHT;
    for (size_t i = 0; i < total; ++i) fb[i] = bg;

    uint16_t accent = is_volume ? vocat_rgb565(85, 235, 155) : vocat_rgb565(255, 195, 70);
    draw_ring(fb, 180, 180, 172, 178, vocat_rgb565(36, 66, 94));
    draw_menu_top_back_btn(fb, false);

    vocat_media_status_t ms;
    vocat_media_get_status(&ms);
    int val = is_volume ? (int)ms.volume : (int)s_user_brightness;

    draw_text_centered(fb, 76, is_volume ? "LAUTSTÄRKE" : "HELLIGKEIT", 2, accent);

    char pct[16];
    snprintf(pct, sizeof(pct), "%d%%", val);
    draw_text_centered(fb, 112, pct, 4, vocat_rgb565(245, 250, 255));

    /* Interactive horizontal slider track (x=56..304, y=174..194) */
    const int sx = 56, sw = 248, sy = 176, sh = 18;
    fill_rounded_rect(fb, sx, sy, sw, sh, 9, vocat_rgb565(28, 38, 56));
    int fill_w = (sw * val) / 100;
    if (fill_w < 14 && val > 0) fill_w = 14;
    if (fill_w > 0) fill_rounded_rect(fb, sx, sy, fill_w, sh, 9, accent);
    int knob_x = sx + (sw * val) / 100;
    if (knob_x < sx + 8) knob_x = sx + 8;
    if (knob_x > sx + sw - 8) knob_x = sx + sw - 8;
    fill_circle(fb, knob_x, sy + sh / 2, 15, vocat_rgb565(255, 255, 255));
    fill_circle(fb, knob_x, sy + sh / 2, 10, accent);

    /* Big '-' and '+' step buttons (y=222..268) */
    fill_rounded_rect(fb, 66,  222, 92, 46, 14, vocat_rgb565(64, 88, 122));
    fill_rounded_rect(fb, 68,  224, 88, 42, 12, vocat_rgb565(24, 34, 52));
    draw_text_centered(fb, 236, "", 1, 0);
    fill_rect(fb, 102, 243, 20, 4, vocat_rgb565(240, 248, 255));

    fill_rounded_rect(fb, 202, 222, 92, 46, 14, vocat_rgb565(64, 88, 122));
    fill_rounded_rect(fb, 204, 224, 88, 42, 12, vocat_rgb565(24, 34, 52));
    fill_rect(fb, 238, 243, 20, 4, vocat_rgb565(240, 248, 255));
    fill_rect(fb, 246, 235, 4, 20, vocat_rgb565(240, 248, 255));

    if (is_volume) {
        uint16_t m_bg = ms.muted ? vocat_rgb565(175, 42, 46) : vocat_rgb565(26, 36, 54);
        fill_rounded_rect(fb, 114, 284, 132, 34, 14, ms.muted ? vocat_rgb565(255, 115, 115) : vocat_rgb565(72, 96, 128));
        fill_rounded_rect(fb, 116, 286, 128, 30, 12, m_bg);
        draw_text_centered(fb, 294, ms.muted ? "TON AUS" : "STUMM", 2, vocat_rgb565(240, 246, 255));
    }
}

static void render_timers_page(uint16_t *fb, uint32_t now_ms)
{
    uint16_t bg = vocat_rgb565(10, 14, 24);
    size_t total = VOCAT_DISPLAY_WIDTH * VOCAT_DISPLAY_HEIGHT;
    for (size_t i = 0; i < total; ++i) fb[i] = bg;

    uint16_t accent = vocat_rgb565(255, 195, 70);
    draw_ring(fb, 180, 180, 172, 178, vocat_rgb565(92, 72, 34));
    draw_menu_top_back_btn(fb, false);

    draw_text_centered(fb, 58, "TIMER", 2, accent);

    vocat_timer_view_t views[VOCAT_MAX_TIMERS];
    size_t count = vocat_time_get_snapshot(views, VOCAT_MAX_TIMERS);

    if (count == 0) {
        s_timer_del_armed_id[0] = '\0';
        draw_icon_timer(fb, 180, 158, vocat_rgb565(95, 118, 150), bg);
        draw_text_centered(fb, 212, "KEINE TIMER", 2, vocat_rgb565(195, 212, 235));
        draw_text_centered(fb, 242, "PER SPRACHE ODER WEB-UI", 1, vocat_rgb565(120, 148, 182));
        return;
    }

    bool pulse = ((now_ms / 350U) & 1U) != 0;
    for (size_t i = 0; i < count; ++i) {
        const vocat_timer_view_t *v = &views[i];
        int cy = 82 + (int)i * 70;
        bool armed = (s_timer_del_armed_id[0] != '\0' && strcmp(s_timer_del_armed_id, v->id) == 0);

        uint16_t c_border = armed ? (pulse ? vocat_rgb565(255, 130, 110) : vocat_rgb565(235, 70, 70))
                                  : vocat_rgb565(58, 76, 106);
        uint16_t c_bg     = armed ? vocat_rgb565(56, 22, 28) : vocat_rgb565(20, 29, 46);
        fill_rounded_rect(fb, 46, cy - 1, 268, 64, 14, c_border);
        fill_rounded_rect(fb, 47, cy,     266, 62, 13, c_bg);

        /* Primary time / countdown line */
        char main_t[24];
        if (v->is_relative) {
            int64_t r = v->remaining_sec > 0 ? v->remaining_sec : 0;
            unsigned hh = (unsigned)(r / 3600);
            unsigned mm = (unsigned)((r % 3600) / 60);
            unsigned ss = (unsigned)(r % 60);
            if (hh > 0) snprintf(main_t, sizeof(main_t), "%u:%02u:%02u", hh, mm, ss);
            else        snprintf(main_t, sizeof(main_t), "%02u:%02u", mm, ss);
        } else {
            snprintf(main_t, sizeof(main_t), "%02u:%02u", (unsigned)v->hour, (unsigned)v->minute);
        }
        draw_text_left(fb, 60, cy + 10, main_t, 2,
                       v->is_relative ? vocat_rgb565(120, 238, 255) : vocat_rgb565(255, 225, 130), 10);

        /* Compact remaining badge next to wall-clock time */
        if (!v->is_relative && v->remaining_sec >= 0) {
            char rem_s[32];
            unsigned long mins = (unsigned long)((v->remaining_sec + 59) / 60);
            if (mins > 99999UL) mins = 99999UL;
            if (mins >= 60) snprintf(rem_s, sizeof(rem_s), "IN %luH %luM", mins / 60UL, mins % 60UL);
            else            snprintf(rem_s, sizeof(rem_s), "IN %luM", mins);
            draw_text_left(fb, 136, cy + 14, rem_s, 1, vocat_rgb565(150, 195, 225), 14);
        }

        /* Subtitle line: label + repeat / mode */
        const char *rep_s = (v->repeat == VOCAT_TIMER_REP_DAILY) ? "TÄGLICH" :
                            (v->repeat == VOCAT_TIMER_REP_WEEKDAYS) ? "MO-FR" :
                            (v->action == VOCAT_TIMER_ACT_WAKEUP) ? "WAKEUP" :
                            (v->is_relative ? "COUNTDOWN" : "EINMALIG");
        char sub[44];
        snprintf(sub, sizeof(sub), "%.14s - %s", v->label[0] ? v->label : "TIMER", rep_s);
        draw_text_left(fb, 60, cy + 40, sub, 1, vocat_rgb565(185, 205, 228), 30);

        /* Right-side delete icon button (✕) */
        int bx = 268, by = cy + 13, bw = 34, bh = 36;
        uint16_t del_bg = armed ? vocat_rgb565(205, 36, 40) : vocat_rgb565(68, 28, 36);
        uint16_t del_fg = armed ? vocat_rgb565(255, 248, 248) : vocat_rgb565(245, 125, 125);
        fill_rounded_rect(fb, bx, by, bw, bh, 10, del_bg);
        int xcx = bx + bw / 2, xcy = by + bh / 2;
        draw_line_thick(fb, xcx - 6, xcy - 6, xcx + 6, xcy + 6, 3, del_fg);
        draw_line_thick(fb, xcx + 6, xcy - 6, xcx - 6, xcy + 6, 3, del_fg);
    }

    draw_text_centered(fb, 304,
                       s_timer_del_armed_id[0] ? "NOCHMAL TIPPEN: LÖSCHEN" : "X ANTIPPEN: LÖSCHEN",
                       1, s_timer_del_armed_id[0] ? vocat_rgb565(255, 145, 145) : vocat_rgb565(115, 142, 175));
}

static void render_battery_page(uint16_t *fb)
{
    uint16_t bg = vocat_rgb565(10, 14, 24);
    size_t total = VOCAT_DISPLAY_WIDTH * VOCAT_DISPLAY_HEIGHT;
    for (size_t i = 0; i < total; ++i) fb[i] = bg;

    vocat_battery_status_t bat;
    vocat_battery_get_status(&bat);
    uint16_t accent = battery_accent_color(&bat);
    bool low = bat.available && !bat.charging && bat.percent < 20;

    draw_ring(fb, 180, 180, 172, 178, low ? vocat_rgb565(185, 45, 48) : vocat_rgb565(36, 74, 72));
    draw_menu_top_back_btn(fb, false);

    draw_text_centered(fb, 56, "AKKU", 2, accent);
    draw_icon_battery(fb, 180, 108, &bat, accent, bg);

    if (!bat.available) {
        draw_text_centered(fb, 154, "KEIN AKKU", 3, vocat_rgb565(195, 210, 232));
        draw_text_centered(fb, 198, "USB-BETRIEB ODER", 1, vocat_rgb565(130, 155, 188));
        draw_text_centered(fb, 214, "KEIN BQ27220 ERKANNT", 1, vocat_rgb565(130, 155, 188));
        return;
    }

    /* Primary #1: Integer percentage (no decimals) */
    char pct_s[12];
    snprintf(pct_s, sizeof(pct_s), "%u%%", (unsigned)bat.percent);
    draw_text_centered(fb, 144, pct_s, 4, low ? vocat_rgb565(255, 105, 105) : vocat_rgb565(245, 250, 255));

    /* Primary #2: Remaining runtime (hours + minutes) or charge status */
    char rt_s[32];
    if (bat.full && !bat.charging) {
        strlcpy(rt_s, "VOLL GELADEN", sizeof(rt_s));
    } else if (bat.charging) {
        if (bat.time_to_full_min >= 0) {
            char hm[20];
            format_hm_duration(bat.time_to_full_min, hm, sizeof(hm));
            snprintf(rt_s, sizeof(rt_s), "VOLL IN %s", hm);
        } else {
            strlcpy(rt_s, "LÄDT...", sizeof(rt_s));
        }
    } else if (bat.time_to_empty_min >= 0) {
        char hm[20];
        format_hm_duration(bat.time_to_empty_min, hm, sizeof(hm));
        snprintf(rt_s, sizeof(rt_s), "REST: %s", hm);
    } else {
        strlcpy(rt_s, "BERECHNE ZEIT...", sizeof(rt_s));
    }

    uint16_t pill_bg = low ? vocat_rgb565(68, 22, 26) : vocat_rgb565(22, 34, 52);
    fill_rounded_rect(fb, 56, 188, 248, 36, 13, low ? vocat_rgb565(225, 72, 72) : vocat_rgb565(56, 86, 118));
    fill_rounded_rect(fb, 57, 189, 246, 34, 12, pill_bg);
    draw_text_centered(fb, 199, rt_s, 2, low ? vocat_rgb565(255, 180, 180) : accent);

    /* Secondary telemetry card: Voltage, Current, Capacity & State */
    fill_rounded_rect(fb, 56, 236, 248, 60, 14, vocat_rgb565(20, 29, 46));
    char l1[40], l2[40];
    unsigned v_whole = (unsigned)(bat.voltage_mv / 1000U);
    unsigned v_frac  = (unsigned)((bat.voltage_mv % 1000U) / 10U);
    snprintf(l1, sizeof(l1), "%u.%02uV   %s%d MA",
             v_whole, v_frac,
             (bat.current_ma > 0) ? "+" : "", (int)bat.current_ma);
    if (bat.full_mah > 0) {
        snprintf(l2, sizeof(l2), "%u / %u MAH", (unsigned)bat.remaining_mah, (unsigned)bat.full_mah);
    } else {
        strlcpy(l2, bat.charging ? "STATUS: LÄDT" : (low ? "AKKU SCHWACH!" : "STATUS: AKKU"), sizeof(l2));
    }
    draw_text_centered(fb, 249, l1, 1, vocat_rgb565(220, 234, 250));
    draw_text_centered(fb, 272, l2, 1, low ? vocat_rgb565(255, 130, 130) : vocat_rgb565(145, 178, 212));
}

static void render_reboot_confirm_page(uint16_t *fb, uint32_t now_ms)
{
    uint16_t bg = vocat_rgb565(18, 9, 12);
    size_t total = VOCAT_DISPLAY_WIDTH * VOCAT_DISPLAY_HEIGHT;
    for (size_t i = 0; i < total; ++i) fb[i] = bg;

    bool pulse = ((now_ms / 450U) & 1U) != 0;
    draw_ring(fb, 180, 180, 170, 178, pulse ? vocat_rgb565(255, 85, 85) : vocat_rgb565(170, 46, 50));
    draw_menu_top_back_btn(fb, false);

    draw_icon_reboot(fb, 180, 112, vocat_rgb565(255, 105, 105), bg);
    draw_text_centered(fb, 158, s_rebooting_now ? "NEUSTART..." : "NEUSTART?", 2, vocat_rgb565(255, 220, 220));
    draw_text_centered(fb, 184, s_rebooting_now ? "BITTE WARTEN" : "VOCAT WIRD NEU GESTARTET",
                       1, vocat_rgb565(205, 155, 160));

    if (!s_rebooting_now) {
        /* Left: Abbrechen | Right: Neustart */
        fill_rounded_rect(fb, 46,  214, 124, 48, 14, vocat_rgb565(92, 114, 145));
        fill_rounded_rect(fb, 48,  216, 120, 44, 12, vocat_rgb565(30, 40, 58));
        draw_text_centered(fb, 0, "", 1, 0);
        {
            const char *lbl = "NEIN";
            uint8_t g[10];
            int n = decode_utf8_glyphs(lbl, g, 8);
            int x0 = 108 - (n * 12) / 2;
            for (int i = 0; i < n; ++i) draw_glyph(fb, x0 + i * 12, 231, g[i], 2, vocat_rgb565(230, 240, 255));
        }

        fill_rounded_rect(fb, 190, 214, 124, 48, 14, vocat_rgb565(255, 125, 125));
        fill_rounded_rect(fb, 192, 216, 120, 44, 12, vocat_rgb565(195, 36, 40));
        {
            const char *lbl = "NEUSTART";
            uint8_t g[12];
            int n = decode_utf8_glyphs(lbl, g, 10);
            int x0 = 252 - (n * 12) / 2;
            for (int i = 0; i < n; ++i) draw_glyph(fb, x0 + i * 12, 231, g[i], 2, vocat_rgb565(255, 248, 248));
        }
    }
}

static void save_hw_levels_to_nvs(void)
{
    vocat_config_t *cfg = malloc(sizeof(vocat_config_t));
    if (!cfg) return;
    vocat_config_get(cfg);
    vocat_media_status_t ms;
    vocat_media_get_status(&ms);
    bool changed = (cfg->volume != ms.volume) || (cfg->brightness != s_user_brightness);
    if (changed) {
        cfg->volume = ms.volume;
        cfg->brightness = s_user_brightness;
        vocat_config_save(cfg);
    }
    free(cfg);
}

static void delayed_restart_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(600));
    esp_restart();
}

static void render_companion_face(uint16_t *fb, uint32_t now_ms, float gaze_x, float gaze_y, float blink)
{
    if (s_menu != MENU_NONE && s_mood != VOCAT_UI_ALARM) {
        s_sleep_state_str = "awake";
        apply_hw_brightness_if_changed(s_user_brightness);
        switch (s_menu) {
        case MENU_TOP:            render_carousel_menu(fb, true,  s_top_idx, 4); break;
        case MENU_SETTINGS:       render_carousel_menu(fb, false, s_settings_idx, 3); break;
        case MENU_TIMERS:         render_timers_page(fb, now_ms); break;
        case MENU_BATTERY:        render_battery_page(fb); break;
        case MENU_WIFI_INFO:      render_wifi_info_page(fb, now_ms); break;
        case MENU_VOLUME:         render_slider_page(fb, true); break;
        case MENU_BRIGHTNESS:     render_slider_page(fb, false); break;
        case MENU_REBOOT_CONFIRM: render_reboot_confirm_page(fb, now_ms); break;
        default: break;
        }
        return;
    }
    if (s_showing_error && s_mood != VOCAT_UI_ALARM) {
        if (s_err_expire_ms > 0 && (int32_t)(now_ms - s_err_expire_ms) >= 0) {
            s_showing_error = false;
        } else {
            s_sleep_state_str = "awake";
            apply_hw_brightness_if_changed(s_user_brightness);
            render_error_overlay(fb, now_ms);
            return;
        }
    }
    if (s_mood == VOCAT_UI_AP_SETUP) {
        s_sleep_state_str = "awake";
        apply_hw_brightness_if_changed(s_user_brightness);
        render_ap_setup_screen(fb);
        return;
    }
    bool rt_active = vocat_realtime_is_active();
    bool mic_muted = vocat_realtime_is_mic_muted();
    bool rt_muted  = rt_active && mic_muted;
    vocat_media_status_t ms;
    vocat_media_get_status(&ms);
    bool media_open = (ms.state == VOCAT_MEDIA_PLAYING || ms.state == VOCAT_MEDIA_PAUSED);
    bool show_media_ui = !rt_active && media_open && s_mood != VOCAT_UI_ALARM;
    bool pure_idle = (s_mood == VOCAT_UI_IDLE && !rt_active && !media_open);

    /* Compute idle sleep progression (30s drowsy -> 45s sleeping -> 60s clock @ 50% or off) */
    uint8_t sleep_mode = vocat_config_get_idle_sleep_mode(); /* 0=clock, 1=off, 2=never */
    float drowsy_t = 0.0f;   /* 0..1 during 30..45s */
    bool  falling_asleep = false;

    if (!pure_idle || sleep_mode == 2) {
        if (!pure_idle) {
            s_last_wake_ms = now_ms;
            s_debug_idle_offset_ms = 0;
        }
        s_sleep_state_str = "awake";
        apply_hw_brightness_if_changed(s_user_brightness);
    } else {
        uint32_t idle_ms = (now_ms - s_last_wake_ms) + s_debug_idle_offset_ms;
        if (idle_ms >= 60000U) {
            if (sleep_mode == 1) {
                /* Display OFF */
                s_sleep_state_str = "off";
                apply_hw_brightness_if_changed(0);
                memset(fb, 0, VOCAT_DISPLAY_WIDTH * VOCAT_DISPLAY_HEIGHT * sizeof(uint16_t));
                return;
            }
            /* Clock @ 50% brightness */
            s_sleep_state_str = "clock";
            uint8_t half_bri = (uint8_t)(s_user_brightness / 2U);
            if (half_bri < 5) half_bri = 5;
            apply_hw_brightness_if_changed(half_bri);
            render_idle_clock_screen(fb, now_ms, mic_muted);
            return;
        } else if (idle_ms >= 45000U) {
            falling_asleep = true;
            drowsy_t = 1.0f;
            s_sleep_state_str = "sleeping";
            float f = (float)(idle_ms - 45000U) / 15000.0f;
            uint8_t b = (uint8_t)((float)s_user_brightness * (0.75f - 0.25f * f));
            if (b < 5) b = 5;
            apply_hw_brightness_if_changed(b);
        } else if (idle_ms >= 30000U) {
            drowsy_t = (float)(idle_ms - 30000U) / 15000.0f;
            s_sleep_state_str = "drowsy";
            uint8_t b = (uint8_t)((float)s_user_brightness * (1.0f - 0.25f * drowsy_t));
            if (b < 5) b = 5;
            apply_hw_brightness_if_changed(b);
        } else {
            s_sleep_state_str = "awake";
            apply_hw_brightness_if_changed(s_user_brightness);
        }
    }

    uint8_t ar = 56, ag = 224, ab = 255; /* Idle Cyan */
    switch (s_mood) {
    case VOCAT_UI_LISTENING:
        if (rt_muted) { ar = 175; ag = 135; ab = 95; }   /* Muted Warm Grey/Amber */
        else          { ar = 80;  ag = 255; ab = 150; }  /* Mint */
        break;
    case VOCAT_UI_THINKING:      ar = 195; ag = 120; ab = 255; break; /* Violet */
    case VOCAT_UI_SPEAKING:      ar = 90;  ag = 200; ab = 255; break; /* Sky */
    case VOCAT_UI_PLAYING_MEDIA:
        if (ms.state == VOCAT_MEDIA_PAUSED) { ar = 175; ag = 145; ab = 85; }
        else                                { ar = 255; ag = 185; ab = 64; } /* Amber */
        break;
    case VOCAT_UI_ALARM: {
        bool flash = ((now_ms / 250U) & 1U) != 0;
        ar = 255; ag = flash ? 75 : 185; ab = flash ? 60 : 40;
        break;
    }
    case VOCAT_UI_AP_SETUP:      ar = 255; ag = 130; ab = 50;  break; /* Orange */
    case VOCAT_UI_ERROR:         ar = 255; ag = 80;  ab = 80;  break; /* Red */
    default: break;
    }

    uint16_t bg     = vocat_rgb565(12, 16, 26);
    uint16_t accent = vocat_rgb565(ar, ag, ab);
    uint16_t ring   = vocat_rgb565(ar / 3, ag / 3, ab / 3);
    uint16_t pupil  = vocat_rgb565(10, 14, 24);
    uint16_t shine  = vocat_rgb565(245, 252, 255);

    size_t total = VOCAT_DISPLAY_WIDTH * VOCAT_DISPLAY_HEIGHT;
    for (size_t i = 0; i < total; ++i) fb[i] = bg;

    int ring_w = 5 + (int)(s_audio_level * 14.0f);
    if (s_mood == VOCAT_UI_ALARM) {
        ring_w = 10 + (((now_ms / 250U) & 1U) ? 8 : 0);
    }
    draw_ring(fb, 180, 180, 178 - ring_w, 178,
              ((s_mood == VOCAT_UI_LISTENING && !rt_muted) || s_mood == VOCAT_UI_SPEAKING || s_mood == VOCAT_UI_ALARM) ? accent : ring);

    int eye_w = 64;
    int eye_h = (int)(84.0f * (1.0f - blink * 0.90f));
    if (eye_h < 8) eye_h = 8;

    int ox = (int)(gaze_x * (falling_asleep ? 0.0f : (22.0f * (1.0f - 0.7f * drowsy_t))));
    int oy = (int)(gaze_y * (falling_asleep ? 0.0f : (16.0f * (1.0f - 0.7f * drowsy_t)))) + (int)(drowsy_t * 10.0f);
    int lcx = 124 + ox, rcx = 236 + ox, ecy = (show_media_ui ? 138 : 150) + oy;

    if (falling_asleep) {
        /* Cute closed sleeping eyes + soft floating Zzz */
        uint16_t sleep_col = vocat_rgb565(ar / 2, ag / 2, ab / 2);
        fill_rounded_rect(fb, lcx - 28, ecy + 10, 56, 9, 4, sleep_col);
        fill_rounded_rect(fb, rcx - 28, ecy + 10, 56, 9, 4, sleep_col);

        int z_bob = (int)(6.0f * sinf((float)now_ms * 0.003f));
        draw_glyph(fb, 272, 92 - z_bob, 'Z', 2, vocat_rgb565(120, 195, 225));
        draw_glyph(fb, 290, 72 - z_bob / 2, 'Z', 1, vocat_rgb565(85, 145, 175));
    } else {
        fill_rounded_rect(fb, lcx - eye_w / 2, ecy - eye_h / 2, eye_w, eye_h, 24, accent);
        fill_rounded_rect(fb, rcx - eye_w / 2, ecy - eye_h / 2, eye_w, eye_h, 24, accent);

        if (eye_h > 26) {
            int px = (int)(gaze_x * 7.0f), py = (int)(gaze_y * 7.0f) + (int)(drowsy_t * 6.0f);
            fill_circle(fb, lcx + px, ecy + py, 12, pupil);
            fill_circle(fb, rcx + px, ecy + py, 12, pupil);
            fill_circle(fb, lcx + px - 6, ecy + py - 8, 5, shine);
            fill_circle(fb, rcx + px - 6, ecy + py - 8, 5, shine);
        }

        /* Drooping sleepy upper eyelids during 30..45s drowsy transition */
        if (drowsy_t > 0.01f) {
            int lid_h = (int)((float)eye_h * (0.68f * drowsy_t));
            int top_y = ecy - eye_h / 2 - 2;
            fill_rect(fb, lcx - eye_w / 2 - 2, top_y, eye_w + 4, lid_h, bg);
            fill_rect(fb, rcx - eye_w / 2 - 2, top_y, eye_w + 4, lid_h, bg);
            fill_rounded_rect(fb, lcx - eye_w / 2, top_y + lid_h - 3, eye_w, 5, 2, vocat_rgb565(ar / 2, ag / 2, ab / 2));
            fill_rounded_rect(fb, rcx - eye_w / 2, top_y + lid_h - 3, eye_w, 5, 2, vocat_rgb565(ar / 2, ag / 2, ab / 2));
        }
    }

    int mw = 40 + (int)(s_audio_level * 40.0f);
    int mh = 10 + (int)(s_audio_level * 26.0f);
    if (s_mood == VOCAT_UI_THINKING) {
        mw = 28 + (int)(12.0f * sinf((float)now_ms * 0.008f));
        mh = 12;
    } else if (falling_asleep) {
        mw = 18 + (int)(4.0f * sinf((float)now_ms * 0.0025f));
        mh = 8;
    } else if (drowsy_t > 0.01f) {
        mw = (int)(40.0f - 18.0f * drowsy_t);
        mh = 10;
    }
    int mouth_y = show_media_ui ? 206 : 224;
    fill_rounded_rect(fb, 180 - mw / 2, mouth_y - mh / 2, mw, mh, mh / 2,
                      falling_asleep ? vocat_rgb565(ar / 2, ag / 2, ab / 2) : accent);

    /* Compact Timer / Alarm countdown badge near top of circular display (or Track counter in media mode) */
    char badge[40];
    if (vocat_time_get_display_badge(badge, sizeof(badge))) {
        uint8_t tmp_g[20];
        int blen = decode_utf8_glyphs(badge, tmp_g, 18);
        int pill_w = blen * 12 + 22;
        if (pill_w > 248) pill_w = 248;
        uint16_t pill_bg = (s_mood == VOCAT_UI_ALARM) ? vocat_rgb565(170, 35, 30) : vocat_rgb565(24, 34, 54);
        uint16_t pill_fg = (s_mood == VOCAT_UI_ALARM) ? vocat_rgb565(255, 245, 220) : vocat_rgb565(130, 235, 255);
        fill_rounded_rect(fb, 180 - pill_w / 2, 42, pill_w, 26, 12, pill_bg);
        draw_text_centered(fb, 48, badge, 2, pill_fg);
    } else if (show_media_ui && ms.track_count > 1) {
        snprintf(badge, sizeof(badge), "%s%u/%u",
                 ms.state == VOCAT_MEDIA_PAUSED ? "PAUSE " : "",
                 (unsigned)(ms.track_index + 1), (unsigned)ms.track_count);
        uint8_t tmp_g[20];
        int blen = decode_utf8_glyphs(badge, tmp_g, 18);
        int pill_w = blen * 12 + 22;
        if (pill_w > 220) pill_w = 220;
        fill_rounded_rect(fb, 180 - pill_w / 2, 42, pill_w, 26, 12, vocat_rgb565(34, 30, 22));
        draw_text_centered(fb, 48, badge, 2, vocat_rgb565(255, 200, 95));
    }

    /* During active Voice Session: compact status label above bottom mic icon */
    if (rt_active && s_mood != VOCAT_UI_ALARM) {
        const char *st_lbl = (rt_muted && s_mood == VOCAT_UI_LISTENING) ? "MIKRO STUMM" : s_status_text;
        draw_text_centered(fb, 268, st_lbl, 2, vocat_rgb565(185, 205, 228));
    } else if (show_media_ui) {
        /* Media Playback Controls (only when no Voice Session is active): Prev | Play/Pause | Next | Stop */
        static uint32_t s_media_title_hash = 0;
        static uint32_t s_media_title_t0   = 0;
        const char *raw_t = (ms.state == VOCAT_MEDIA_PAUSED && !ms.title[0]) ? "PAUSE" :
                            (ms.title[0] ? ms.title : "MEDIA");
        draw_text_marquee_centered(fb, 232, 42, 318, raw_t, 2,
                                   vocat_rgb565(245, 225, 185), now_ms,
                                   &s_media_title_hash, &s_media_title_t0);

        uint16_t b_bg     = vocat_rgb565(26, 36, 54);
        uint16_t b_border = vocat_rgb565(74, 98, 132);
        uint16_t b_icon   = vocat_rgb565(235, 242, 252);

        /* Prev (|<) */
        fill_rounded_rect(fb, MEDIA_PREV_X - 1, MEDIA_BTN_Y - 1, MEDIA_PREV_W + 2, MEDIA_BTN_H + 2, 13, b_border);
        fill_rounded_rect(fb, MEDIA_PREV_X, MEDIA_BTN_Y, MEDIA_PREV_W, MEDIA_BTN_H, 12, b_bg);
        fill_rect(fb, MEDIA_PREV_X + 14, MEDIA_BTN_Y + 13, 3, 14, b_icon);
        draw_tri_left(fb, MEDIA_PREV_X + 19, MEDIA_BTN_Y + 13, 11, 14, b_icon);

        /* Play / Pause (|| or >) */
        uint16_t p_bg     = (ms.state == VOCAT_MEDIA_PAUSED) ? vocat_rgb565(46, 138, 86) : vocat_rgb565(205, 135, 32);
        uint16_t p_border = (ms.state == VOCAT_MEDIA_PAUSED) ? vocat_rgb565(115, 235, 165) : vocat_rgb565(255, 205, 100);
        fill_rounded_rect(fb, MEDIA_PLAY_X - 1, MEDIA_BTN_Y - 1, MEDIA_PLAY_W + 2, MEDIA_BTN_H + 2, 13, p_border);
        fill_rounded_rect(fb, MEDIA_PLAY_X, MEDIA_BTN_Y, MEDIA_PLAY_W, MEDIA_BTN_H, 12, p_bg);
        if (ms.state == VOCAT_MEDIA_PAUSED) {
            draw_tri_right(fb, MEDIA_PLAY_X + 21, MEDIA_BTN_Y + 12, 13, 16, b_icon);
        } else {
            fill_rect(fb, MEDIA_PLAY_X + 18, MEDIA_BTN_Y + 12, 5, 16, b_icon);
            fill_rect(fb, MEDIA_PLAY_X + 29, MEDIA_BTN_Y + 12, 5, 16, b_icon);
        }

        /* Next (>|) */
        fill_rounded_rect(fb, MEDIA_NEXT_X - 1, MEDIA_BTN_Y - 1, MEDIA_NEXT_W + 2, MEDIA_BTN_H + 2, 13, b_border);
        fill_rounded_rect(fb, MEDIA_NEXT_X, MEDIA_BTN_Y, MEDIA_NEXT_W, MEDIA_BTN_H, 12, b_bg);
        draw_tri_right(fb, MEDIA_NEXT_X + 16, MEDIA_BTN_Y + 13, 11, 14, b_icon);
        fill_rect(fb, MEDIA_NEXT_X + 29, MEDIA_BTN_Y + 13, 3, 14, b_icon);

        /* Stop ([]) */
        fill_rounded_rect(fb, MEDIA_STOP_X - 1, MEDIA_BTN_Y - 1, MEDIA_STOP_W + 2, MEDIA_BTN_H + 2, 13, vocat_rgb565(235, 95, 95));
        fill_rounded_rect(fb, MEDIA_STOP_X, MEDIA_BTN_Y, MEDIA_STOP_W, MEDIA_BTN_H, 12, vocat_rgb565(155, 34, 38));
        fill_rect(fb, MEDIA_STOP_X + 17, MEDIA_BTN_Y + 14, 13, 13, b_icon);
    } else if (s_mood != VOCAT_UI_IDLE && s_status_text[0]) {
        /* Show bottom text only when not in pure idle (e.g. alarm, error, booting) */
        draw_text_centered(fb, 268, s_status_text, 2, vocat_rgb565(200, 215, 235));
    }

    /* Compact always-visible Mic-Mute icon at bottom edge (also blocks WakeWord when muted!) */
    if (s_mood != VOCAT_UI_ALARM) {
        draw_low_battery_top_badge(fb, now_ms);
        draw_mic_mute_icon(fb, mic_muted, rt_active);
    }
}

static void menu_apply_slider_x(int tx, bool is_volume)
{
    int pct = ((tx - 56) * 100) / 248;
    if (is_volume) {
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        vocat_media_set_volume((uint8_t)pct);
    } else {
        if (pct < 5) pct = 5;
        if (pct > 100) pct = 100;
        vocat_display_set_brightness((uint8_t)pct);
    }
}

static void menu_go_back(void)
{
    s_wifi_reset_armed = false;
    s_timer_del_armed_id[0] = '\0';
    s_menu_scroll_y = 0;
    if (s_menu == MENU_VOLUME || s_menu == MENU_BRIGHTNESS) {
        save_hw_levels_to_nvs();
        s_menu = MENU_SETTINGS;
    } else if (s_menu == MENU_WIFI_INFO) {
        s_menu = MENU_SETTINGS;
    } else if (s_menu == MENU_SETTINGS || s_menu == MENU_TIMERS ||
               s_menu == MENU_BATTERY || s_menu == MENU_REBOOT_CONFIRM) {
        s_menu = MENU_TOP;
    } else {
        s_menu = MENU_NONE;
    }
    ESP_LOGI(TAG, "Menu back -> %s", vocat_display_get_menu_state());
}

static void ui_task(void *arg)
{
    (void)arg;
    float gx = 0.0f, gy = 0.0f, blink = 0.0f;
    bool blinking = false;
    uint32_t next_blink = vocat_hal_millis() + 2500;
    bool prev_touch = false;
    bool head_active = false, head_long_fired = false;
    uint32_t head_down_ms = 0, head_cooldown_until_ms = 0;
    int down_x = 0, down_y = 0, last_x = 0, last_y = 0;
    bool wake_consumed = false;
    bool dragging_slider = false;

    while (1) {
        uint32_t now = vocat_hal_millis();

        /* Poll Touchscreen (gestures: swipe-down menu, left/right carousel, vertical scroll, tap) */
        vocat_touch_point_t tp = {0};
        bool touched = vocat_hal_touch_read(&tp);

        if (touched && !prev_touch) {
            down_x = last_x = (int)tp.x;
            down_y = last_y = (int)tp.y;
            dragging_slider = false;
            wake_consumed = false;

            bool was_asleep = (strcmp(s_sleep_state_str, "clock") == 0 ||
                               strcmp(s_sleep_state_str, "off") == 0 ||
                               strcmp(s_sleep_state_str, "sleeping") == 0);
            vocat_display_wake();

            if (vocat_time_is_alarm_ringing()) {
                vocat_time_stop_alarm();
                wake_consumed = true;
                ESP_LOGI(TAG, "Alarm dismissed by touch");
            } else if (was_asleep) {
                wake_consumed = true;
                ESP_LOGI(TAG, "Display woken up by touch");
            } else if ((s_menu == MENU_VOLUME || s_menu == MENU_BRIGHTNESS) &&
                       down_y >= 152 && down_y <= 214 && down_x >= 36 && down_x <= 324) {
                dragging_slider = true;
                menu_apply_slider_x(down_x, s_menu == MENU_VOLUME);
            }
        } else if (touched && prev_touch) {
            int cur_x = (int)tp.x, cur_y = (int)tp.y;
            if (!wake_consumed) {
                if (dragging_slider && (s_menu == MENU_VOLUME || s_menu == MENU_BRIGHTNESS)) {
                    menu_apply_slider_x(cur_x, s_menu == MENU_VOLUME);
                } else if (s_menu == MENU_WIFI_INFO && cur_y > 60) {
                    int delta = last_y - cur_y;
                    if (abs(delta) >= 2) {
                        s_menu_scroll_y += delta;
                        if (s_menu_scroll_y < 0) s_menu_scroll_y = 0;
                        if (s_menu_scroll_y > 160) s_menu_scroll_y = 160;
                    }
                }
            }
            last_x = cur_x;
            last_y = cur_y;
        } else if (!touched && prev_touch) {
            /* Touch released -> classify swipe vs tap */
            int dx = last_x - down_x;
            int dy = last_y - down_y;
            int adx = abs(dx);
            int ady = abs(dy);

            if (wake_consumed || dragging_slider) {
                /* Already handled on touch-down / drag */
            } else if (s_menu == MENU_NONE) {
                /* Swipe down from top edge -> open circular Icon Menu! */
                if (down_y <= 95 && dy >= 50 && ady > adx) {
                    s_menu = MENU_TOP;
                    s_top_idx = 0;
                    s_menu_scroll_y = 0;
                    s_wifi_reset_armed = false;
                    s_showing_error = false;
                    s_showing_image = false;
                    ESP_LOGI(TAG, "Swipe down -> Open Menu (top)");
                } else if (adx < 28 && ady < 28) {
                    /* Normal Tap on Face / Media / Image / Error */
                    if (s_showing_error) {
                        vocat_display_clear_error();
                        ESP_LOGI(TAG, "Error overlay dismissed by touch");
                    } else if (s_showing_image) {
                        xSemaphoreTake(s_disp_mux, portMAX_DELAY);
                        s_showing_image = false;
                        xSemaphoreGive(s_disp_mux);
                        ESP_LOGI(TAG, "Image dismissed by touch");
                    } else if (s_mood != VOCAT_UI_AP_SETUP &&
                               last_x >= (MIC_ICON_CX - 32) && last_x <= (MIC_ICON_CX + 32) &&
                               last_y >= (MIC_ICON_CY - 22) && last_y <= 359) {
                        bool next_muted = !vocat_realtime_is_mic_muted();
                        vocat_realtime_set_mic_muted(next_muted);
                    } else if (!vocat_realtime_is_active() && s_mood != VOCAT_UI_AP_SETUP &&
                               last_y >= (MEDIA_BTN_Y - 12) && last_y <= (MEDIA_BTN_Y + MEDIA_BTN_H + 8)) {
                        vocat_media_status_t ms;
                        vocat_media_get_status(&ms);
                        if (ms.state == VOCAT_MEDIA_PLAYING || ms.state == VOCAT_MEDIA_PAUSED) {
                            if (last_x >= (MEDIA_PREV_X - 14) && last_x < (MEDIA_PLAY_X - 3)) {
                                ESP_LOGI(TAG, "Touch -> Media PREV");
                                vocat_media_prev();
                            } else if (last_x >= (MEDIA_PLAY_X - 3) && last_x < (MEDIA_NEXT_X - 3)) {
                                ESP_LOGI(TAG, "Touch -> Media PLAY/PAUSE");
                                vocat_media_pause();
                            } else if (last_x >= (MEDIA_NEXT_X - 3) && last_x < (MEDIA_STOP_X - 3)) {
                                ESP_LOGI(TAG, "Touch -> Media NEXT");
                                vocat_media_next();
                            } else if (last_x >= (MEDIA_STOP_X - 3) && last_x <= (MEDIA_STOP_X + MEDIA_STOP_W + 14)) {
                                ESP_LOGI(TAG, "Touch -> Media STOP");
                                vocat_media_stop();
                            }
                        }
                    }
                }
            } else {
                /* Inside Menu: check horizontal carousel swipe first */
                if ((s_menu == MENU_TOP || s_menu == MENU_SETTINGS) && adx >= 40 && adx > ady) {
                    int cnt = (s_menu == MENU_TOP) ? 4 : 3;
                    int *pidx = (s_menu == MENU_TOP) ? &s_top_idx : &s_settings_idx;
                    if (dx < 0) *pidx = (*pidx + 1) % cnt;
                    else        *pidx = (*pidx + cnt - 1) % cnt;
                    ESP_LOGI(TAG, "Menu swipe %s -> idx=%d", dx < 0 ? "LEFT" : "RIGHT", *pidx);
                } else if (adx < 28 && ady < 28) {
                    /* Tap inside Menu */
                    if (last_x >= 100 && last_x <= 260 && last_y <= 68) {
                        menu_go_back();
                    } else if (s_menu == MENU_TOP) {
                        if (last_x < 85 && last_y >= 110 && last_y <= 230) {
                            s_top_idx = (s_top_idx + 3) % 4;
                        } else if (last_x > 275 && last_y >= 110 && last_y <= 230) {
                            s_top_idx = (s_top_idx + 1) % 4;
                        } else if (last_x >= 95 && last_x <= 265 && last_y >= 90 && last_y <= 285) {
                            if (s_top_idx == 0) {
                                s_menu = MENU_SETTINGS;
                                s_settings_idx = 0;
                            } else if (s_top_idx == 1) {
                                s_menu = MENU_TIMERS;
                                s_timer_del_armed_id[0] = '\0';
                            } else if (s_top_idx == 2) {
                                s_menu = MENU_BATTERY;
                            } else {
                                s_menu = MENU_REBOOT_CONFIRM;
                                s_rebooting_now = false;
                            }
                            ESP_LOGI(TAG, "Menu select -> %s", vocat_display_get_menu_state());
                        }
                    } else if (s_menu == MENU_TIMERS) {
                        vocat_timer_view_t views[VOCAT_MAX_TIMERS];
                        size_t count = vocat_time_get_snapshot(views, VOCAT_MAX_TIMERS);
                        bool hit_del = false;
                        for (size_t i = 0; i < count; ++i) {
                            int cy = 82 + (int)i * 70;
                            if (last_x >= 256 && last_x <= 316 && last_y >= cy && last_y <= cy + 62) {
                                hit_del = true;
                                if (strcmp(s_timer_del_armed_id, views[i].id) == 0) {
                                    vocat_time_cancel_by_id(views[i].id);
                                    s_timer_del_armed_id[0] = '\0';
                                } else {
                                    strlcpy(s_timer_del_armed_id, views[i].id, sizeof(s_timer_del_armed_id));
                                    ESP_LOGI(TAG, "Timer %s delete armed (tap again to delete)", views[i].id);
                                }
                                break;
                            }
                        }
                        if (!hit_del) {
                            s_timer_del_armed_id[0] = '\0';
                        }
                    } else if (s_menu == MENU_SETTINGS) {
                        if (last_x < 85 && last_y >= 110 && last_y <= 230) {
                            s_settings_idx = (s_settings_idx + 2) % 3;
                        } else if (last_x > 275 && last_y >= 110 && last_y <= 230) {
                            s_settings_idx = (s_settings_idx + 1) % 3;
                        } else if (last_x >= 95 && last_x <= 265 && last_y >= 90 && last_y <= 285) {
                            s_menu_scroll_y = 0;
                            s_wifi_reset_armed = false;
                            if (s_settings_idx == 0)      s_menu = MENU_WIFI_INFO;
                            else if (s_settings_idx == 1) s_menu = MENU_VOLUME;
                            else                          s_menu = MENU_BRIGHTNESS;
                            ESP_LOGI(TAG, "Settings select -> %s", vocat_display_get_menu_state());
                        }
                    } else if (s_menu == MENU_WIFI_INFO) {
                        int btn_y = 358 - s_menu_scroll_y;
                        if (last_x >= 60 && last_x <= 300 && last_y >= btn_y - 6 && last_y <= btn_y + 48 && last_y >= 64) {
                            if (!s_wifi_reset_armed) {
                                s_wifi_reset_armed = true;
                                ESP_LOGI(TAG, "Wi-Fi reset armed (tap again to confirm)");
                            } else {
                                s_wifi_reset_armed = false;
                                s_menu = MENU_NONE;
                                s_menu_scroll_y = 0;
                                ESP_LOGW(TAG, "Wi-Fi reset confirmed from on-device menu!");
                                vocat_net_reset_wifi_to_ap();
                            }
                        } else {
                            s_wifi_reset_armed = false;
                        }
                    } else if (s_menu == MENU_VOLUME) {
                        vocat_media_status_t ms;
                        vocat_media_get_status(&ms);
                        if (last_y >= 216 && last_y <= 274 && last_x >= 56 && last_x <= 166) {
                            int v = (int)ms.volume - 10;
                            if (v < 0) v = 0;
                            vocat_media_set_volume((uint8_t)v);
                        } else if (last_y >= 216 && last_y <= 274 && last_x >= 194 && last_x <= 304) {
                            int v = (int)ms.volume + 10;
                            if (v > 100) v = 100;
                            vocat_media_set_volume((uint8_t)v);
                        } else if (last_y >= 278 && last_y <= 326 && last_x >= 106 && last_x <= 254) {
                            vocat_media_set_mute(!ms.muted);
                        }
                    } else if (s_menu == MENU_BRIGHTNESS) {
                        if (last_y >= 216 && last_y <= 274 && last_x >= 56 && last_x <= 166) {
                            int b = (int)s_user_brightness - 10;
                            if (b < 5) b = 5;
                            vocat_display_set_brightness((uint8_t)b);
                        } else if (last_y >= 216 && last_y <= 274 && last_x >= 194 && last_x <= 304) {
                            int b = (int)s_user_brightness + 10;
                            if (b > 100) b = 100;
                            vocat_display_set_brightness((uint8_t)b);
                        }
                    } else if (s_menu == MENU_REBOOT_CONFIRM && !s_rebooting_now) {
                        if (last_y >= 206 && last_y <= 268 && last_x >= 40 && last_x <= 176) {
                            menu_go_back();
                        } else if (last_y >= 206 && last_y <= 268 && last_x >= 184 && last_x <= 320) {
                            s_rebooting_now = true;
                            ESP_LOGW(TAG, "Reboot confirmed from on-device menu!");
                            xTaskCreate(delayed_restart_task, "ui_reboot", 2048, NULL, 5, NULL);
                        }
                    }
                }
            }
        }
        prev_touch = touched;

        /* Poll Housing Capacitive Touch Pads (CH6 + CH7 combined as ONE unified head sensor:
         * Short tap (<800ms) -> gesture 0 | Long hold (>=800ms) -> gesture 1; 350ms cooldown) */
        bool head_raw = vocat_hal_pad_is_pressed(VOCAT_PAD_1) || vocat_hal_pad_is_pressed(VOCAT_PAD_2);
        if (head_raw && !head_active) {
            if ((int32_t)(now - head_cooldown_until_ms) >= 0) {
                head_active = true;
                head_long_fired = false;
                head_down_ms = now;
                vocat_display_wake();
            }
        } else if (head_raw && head_active) {
            if (!head_long_fired && (now - head_down_ms) >= 800U) {
                head_long_fired = true;
                head_cooldown_until_ms = now + 350U;
                ESP_LOGI(TAG, "Head touch -> LONG HOLD (800ms)");
                if (s_pad_cb) s_pad_cb(1);
            }
        } else if (!head_raw && head_active) {
            uint32_t held = now - head_down_ms;
            head_active = false;
            head_cooldown_until_ms = now + 350U;
            if (!head_long_fired && held >= 30U) {
                ESP_LOGI(TAG, "Head touch -> SHORT TAP (%lu ms)", (unsigned long)held);
                if (s_pad_cb) s_pad_cb(0);
            }
        }

        float tgx = touched ? ((float)tp.x - 180.0f) / 180.0f : 0.25f * sinf((float)now * 0.0007f);
        float tgy = touched ? ((float)tp.y - 180.0f) / 180.0f : 0.12f * cosf((float)now * 0.0005f);
        gx += (tgx - gx) * 0.25f;
        gy += (tgy - gy) * 0.25f;

        if (!blinking && now >= next_blink) blinking = true;
        if (blinking) {
            blink += 0.35f;
            if (blink >= 1.0f) { blink = 1.0f; blinking = false; next_blink = now + 2600 + (now % 1800); }
        } else if (blink > 0.0f) {
            blink -= 0.35f;
            if (blink < 0.0f) blink = 0.0f;
        }

        uint16_t *fb = vocat_hal_display_get_framebuffer();
        if (fb) {
            xSemaphoreTake(s_disp_mux, portMAX_DELAY);
            if (s_showing_image && s_img_expire_ms > 0 && now >= s_img_expire_ms) {
                s_showing_image = false;
            }
            if (s_showing_image && s_img_fb) {
                memcpy(fb, s_img_fb, VOCAT_DISPLAY_WIDTH * VOCAT_DISPLAY_HEIGHT * sizeof(uint16_t));
                if (s_img_caption[0]) {
                    static uint32_t s_img_cap_hash = 0;
                    static uint32_t s_img_cap_t0   = 0;
                    fill_rounded_rect(fb, 40, 294, 280, 28, 10, vocat_rgb565(12, 16, 26));
                    draw_text_marquee_centered(fb, 301, 56, 304, s_img_caption, 2,
                                               vocat_rgb565(240, 248, 255), now,
                                               &s_img_cap_hash, &s_img_cap_t0);
                }
            } else {
                render_companion_face(fb, now, gx, gy, blink);
            }
            xSemaphoreGive(s_disp_mux);
            vocat_hal_display_flush(0, 0, VOCAT_DISPLAY_WIDTH - 1, VOCAT_DISPLAY_HEIGHT - 1);
        }

        vTaskDelay(pdMS_TO_TICKS(33));
    }
}

esp_err_t vocat_display_init(vocat_pad_cb_t on_pad_press)
{
    s_disp_mux = xSemaphoreCreateMutex();
    s_pad_cb = on_pad_press;
    s_last_wake_ms = vocat_hal_millis();
    vocat_config_t cfg;
    vocat_config_get(&cfg);
    s_user_brightness = (cfg.brightness >= 5 && cfg.brightness <= 100) ? cfg.brightness : 90;
    s_applied_brightness = s_user_brightness;
    vocat_hal_display_set_brightness(s_user_brightness);
    s_img_fb = heap_caps_calloc(VOCAT_DISPLAY_WIDTH * VOCAT_DISPLAY_HEIGHT, sizeof(uint16_t),
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    /* Pin to Core 0 (same core as bsp_display_new / SPI2 ISR) to prevent dual-core spi_intr vs polling_start race */
    xTaskCreatePinnedToCore(ui_task, "vocat_ui", 6144, NULL, 4, NULL, 0);
    return ESP_OK;
}

void vocat_display_set_mood(vocat_ui_mood_t mood, const char *status_text)
{
    if (!s_disp_mux) return;
    xSemaphoreTake(s_disp_mux, portMAX_DELAY);
    if (mood != VOCAT_UI_IDLE || s_mood != VOCAT_UI_IDLE) {
        s_last_wake_ms = vocat_hal_millis();
        s_debug_idle_offset_ms = 0;
    }
    s_mood = mood;
    if (status_text) {
        strlcpy(s_status_text, status_text, sizeof(s_status_text));
    }
    xSemaphoreGive(s_disp_mux);
}

void vocat_display_set_audio_level(float level_0_to_1)
{
    if (level_0_to_1 < 0.0f) level_0_to_1 = 0.0f;
    if (level_0_to_1 > 1.0f) level_0_to_1 = 1.0f;
    s_audio_level = s_audio_level * 0.65f + level_0_to_1 * 0.35f;
}

void vocat_display_set_brightness(uint8_t percent)
{
    if (percent > 100) percent = 100;
    s_user_brightness = percent;
    s_applied_brightness = percent;
    s_last_wake_ms = vocat_hal_millis();
    s_debug_idle_offset_ms = 0;
    vocat_hal_display_set_brightness(percent);
}

uint8_t vocat_display_get_brightness(void)
{
    return s_user_brightness;
}

void vocat_display_wake(void)
{
    s_last_wake_ms = vocat_hal_millis();
    s_debug_idle_offset_ms = 0;
    apply_hw_brightness_if_changed(s_user_brightness);
}

const char *vocat_display_get_sleep_state(void)
{
    return s_sleep_state_str;
}

void vocat_display_debug_set_idle_sec(uint32_t sec)
{
    s_last_wake_ms = vocat_hal_millis();
    s_debug_idle_offset_ms = sec * 1000U;
}

void vocat_display_show_error(const char *title, const char *detail, uint32_t duration_ms)
{
    if (!s_disp_mux) return;
    xSemaphoreTake(s_disp_mux, portMAX_DELAY);
    strlcpy(s_err_title, (title && title[0]) ? title : "FEHLER", sizeof(s_err_title));
    strlcpy(s_err_detail, (detail && detail[0]) ? detail : "", sizeof(s_err_detail));
    uint32_t now = vocat_hal_millis();
    s_err_expire_ms = duration_ms > 0 ? (now + duration_ms) : 0;
    s_showing_error = true;
    s_last_wake_ms = now;
    s_debug_idle_offset_ms = 0;
    xSemaphoreGive(s_disp_mux);
}

void vocat_display_clear_error(void)
{
    if (!s_disp_mux) return;
    xSemaphoreTake(s_disp_mux, portMAX_DELAY);
    s_showing_error = false;
    s_err_expire_ms = 0;
    if (s_mood == VOCAT_UI_ERROR) {
        s_mood = VOCAT_UI_IDLE;
        s_status_text[0] = '\0';
    }
    xSemaphoreGive(s_disp_mux);
}

bool vocat_display_is_showing_error(void)
{
    return s_showing_error;
}

const char *vocat_display_get_menu_state(void)
{
    switch (s_menu) {
    case MENU_TOP:            return "top";
    case MENU_SETTINGS:       return "settings";
    case MENU_TIMERS:         return "timers";
    case MENU_BATTERY:        return "battery";
    case MENU_WIFI_INFO:      return "wifi";
    case MENU_VOLUME:         return "volume";
    case MENU_BRIGHTNESS:     return "brightness";
    case MENU_REBOOT_CONFIRM: return "reboot";
    default:                  return "none";
    }
}

bool vocat_display_is_menu_open(void)
{
    return s_menu != MENU_NONE;
}

void vocat_display_close_menu(void)
{
    if (s_menu == MENU_VOLUME || s_menu == MENU_BRIGHTNESS) {
        save_hw_levels_to_nvs();
    }
    s_menu = MENU_NONE;
    s_menu_scroll_y = 0;
    s_wifi_reset_armed = false;
    s_timer_del_armed_id[0] = '\0';
}

esp_err_t vocat_display_show_image_mem(const uint8_t *data, size_t len,
                                       const char *caption, int duration_sec)
{
    if (!data || len == 0 || !s_img_fb) return ESP_ERR_INVALID_ARG;

    int w = 0, h = 0, comp = 0;
    uint8_t *rgb = stbi_load_from_memory(data, (int)len, &w, &h, &comp, 3);
    if (!rgb || w <= 0 || h <= 0) {
        ESP_LOGE(TAG, "Image decode failed: %s", stbi_failure_reason());
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Decoded image %dx%d (comp=%d, %u bytes)", w, h, comp, (unsigned)len);

    /* Center-fit / scale into 360x360 RGB565 buffer in PSRAM */
    float scale_x = (float)VOCAT_DISPLAY_WIDTH / (float)w;
    float scale_y = (float)VOCAT_DISPLAY_HEIGHT / (float)h;
    float scale = (scale_x < scale_y) ? scale_x : scale_y; /* contain full image */
    int dst_w = (int)((float)w * scale);
    int dst_h = (int)((float)h * scale);
    if (dst_w < 1) dst_w = 1;
    if (dst_h < 1) dst_h = 1;
    int off_x = (VOCAT_DISPLAY_WIDTH - dst_w) / 2;
    int off_y = (VOCAT_DISPLAY_HEIGHT - dst_h) / 2;

    xSemaphoreTake(s_disp_mux, portMAX_DELAY);
    memset(s_img_fb, 0, VOCAT_DISPLAY_WIDTH * VOCAT_DISPLAY_HEIGHT * sizeof(uint16_t));
    for (int y = 0; y < dst_h; ++y) {
        int sy = (y * h) / dst_h;
        if (sy >= h) sy = h - 1;
        uint16_t *dst_row = &s_img_fb[(off_y + y) * VOCAT_DISPLAY_WIDTH + off_x];
        const uint8_t *src_row = rgb + sy * w * 3;
        for (int x = 0; x < dst_w; ++x) {
            int sx = (x * w) / dst_w;
            if (sx >= w) sx = w - 1;
            const uint8_t *p = src_row + sx * 3;
            dst_row[x] = vocat_rgb565(p[0], p[1], p[2]);
        }
    }
    strlcpy(s_img_caption, caption ? caption : "", sizeof(s_img_caption));
    s_img_expire_ms = (duration_sec > 0) ? (vocat_hal_millis() + (uint32_t)duration_sec * 1000U) : 0;
    s_showing_image = true;
    xSemaphoreGive(s_disp_mux);

    stbi_image_free(rgb);
    return ESP_OK;
}

esp_err_t vocat_display_show_image_url(const char *url, const char *caption, int duration_sec)
{
    if (!url || !url[0]) return ESP_ERR_INVALID_ARG;

    const size_t MAX_IMG_BYTES = 1024 * 1024; /* 1 MB limit in PSRAM */
    uint8_t *buf = heap_caps_malloc(MAX_IMG_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) return ESP_ERR_NO_MEM;

    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 10000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 4096,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        free(buf);
        return ESP_FAIL;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP open failed for %s: %s", url, esp_err_to_name(err));
        esp_http_client_cleanup(client);
        free(buf);
        return err;
    }

    esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    size_t total = 0;
    if (status >= 200 && status < 300) {
        while (total < MAX_IMG_BYTES) {
            int r = esp_http_client_read(client, (char *)(buf + total),
                                         (int)((MAX_IMG_BYTES - total) > 4096 ? 4096 : (MAX_IMG_BYTES - total)));
            if (r <= 0) break;
            total += (size_t)r;
        }
    } else {
        ESP_LOGE(TAG, "HTTP status %d for %s", status, url);
        err = ESP_FAIL;
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (err == ESP_OK && total > 0) {
        err = vocat_display_show_image_mem(buf, total, caption, duration_sec);
    } else {
        err = ESP_FAIL;
    }
    free(buf);
    return err;
}

esp_err_t vocat_display_show_image_file(const char *path, const char *caption, int duration_sec)
{
    if (!path || !path[0]) return ESP_ERR_INVALID_ARG;
    FILE *f = fopen(path, "rb");
    if (!f) return ESP_ERR_NOT_FOUND;

    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz <= 0 || fsz > 1024 * 1024) {
        fclose(f);
        return ESP_ERR_INVALID_SIZE;
    }
    uint8_t *buf = heap_caps_malloc((size_t)fsz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        fclose(f);
        return ESP_ERR_NO_MEM;
    }
    size_t n = fread(buf, 1, (size_t)fsz, f);
    fclose(f);

    esp_err_t err = vocat_display_show_image_mem(buf, n, caption, duration_sec);
    free(buf);
    return err;
}

void vocat_display_clear_image(void)
{
    if (!s_disp_mux) return;
    xSemaphoreTake(s_disp_mux, portMAX_DELAY);
    s_showing_image = false;
    xSemaphoreGive(s_disp_mux);
}

bool vocat_display_is_showing_image(void)
{
    return s_showing_image;
}

void vocat_display_get_image_caption(char *buf, size_t len)
{
    if (!buf || len == 0) return;
    buf[0] = '\0';
    if (!s_disp_mux || !s_showing_image) return;
    xSemaphoreTake(s_disp_mux, portMAX_DELAY);
    if (s_showing_image) {
        strlcpy(buf, s_img_caption, len);
    }
    xSemaphoreGive(s_disp_mux);
}
