#include "clock_screen.h"
#include "lvgl_adapter.h"
#include "font_digital.h"
#include "font_station.h"
#include "agent_api.h"
#include "ssd1322_driver.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include <string.h>
#include <time.h>
#include <stdio.h>
#include <math.h>

static const char *TAG = "WEATHER_CHART";

#define CANVAS_W 256
#define CANVAS_H 64
#define TIME_W   128
#define SEP_X    TIME_W

/* The canvas only uses 16 SSD1322 gray levels, so an indexed 4-bit canvas is
 * sufficient. LVGL stores a 16-entry ARGB palette before the packed pixels. */
#define CANVAS_PALETTE_ENTRIES 16
#define CANVAS_STRIDE          (CANVAS_W / 2)
#define CANVAS_PIXEL_BYTES     (CANVAS_STRIDE * CANVAS_H)
#define CANVAS_BUF_BYTES       (CANVAS_PIXEL_BYTES + \
                                CANVAS_PALETTE_ENTRIES * sizeof(lv_color32_t) + \
                                LV_DRAW_BUF_ALIGN)

#define COL_DATE   0xFF
#define COL_TEMP   0xFF
#define COL_LOW    0xFF
#define COL_SEP    0xFF

static lv_obj_t *container = NULL;
static lv_obj_t *canvas = NULL;
static lv_draw_buf_t canvas_draw_buf;
static uint8_t *canvas_buf = NULL;
static uint8_t *canvas_pixels = NULL;
static lv_obj_t *time_label = NULL;
static lv_obj_t *weather_label = NULL;
static lv_obj_t *temp_label = NULL;
static lv_obj_t *station_label = NULL;
static lv_obj_t *ble_indicator_label = NULL;
static char s_indoor_suffix[32] = {0};
static bool s_indicator_on = false;
static volatile bool s_ble_indicator_visible = false;
static volatile bool s_ble_indicator_blinking = false;
static bool s_ble_indicator_phase = false;

static const weather_data_t *weather = NULL;
static bool night_mode = false;
static int8_t s_night_override = -1;  /* -1=auto, 0=force day, 1=force night */
static int s_last_day_hm = -1;        /* last HH*60+MM rendered in day mode */
static int s_last_night_min = -1;     /* last minute rendered in night mode */
static bool s_last_night_ind = false;

/* ── Lazy night-mode canvas lifecycle (~8.2KB RAM reclaimed in day mode) ── */
static bool ensure_night_canvas(void)
{
    if (canvas && canvas_buf) return true;
    if (!container) return false;

    canvas_buf = heap_caps_calloc(1, CANVAS_BUF_BYTES, MALLOC_CAP_8BIT);
    if (!canvas_buf) {
        ESP_LOGE(TAG, "OOM for packed I4 night canvas buffer");
        return false;
    }
    if (lv_draw_buf_init(&canvas_draw_buf, CANVAS_W, CANVAS_H,
                         LV_COLOR_FORMAT_I4, CANVAS_STRIDE,
                         canvas_buf, CANVAS_BUF_BYTES) != LV_RESULT_OK) {
        ESP_LOGE(TAG, "Failed to initialize packed I4 canvas buffer");
        heap_caps_free(canvas_buf);
        canvas_buf = NULL;
        return false;
    }
    canvas_pixels = lv_draw_buf_goto_xy(&canvas_draw_buf, 0, 0);
    memset(canvas_pixels, 0, CANVAS_PIXEL_BYTES);

    canvas = lv_canvas_create(container);
    lv_canvas_set_draw_buf(canvas, &canvas_draw_buf);
    for (uint8_t i = 0; i < CANVAS_PALETTE_ENTRIES; i++) {
        uint8_t gray = i * 0x11;
        lv_canvas_set_palette(canvas, i,
                              lv_color_to_32(lv_color_make(gray, gray, gray),
                                             LV_OPA_COVER));
    }
    lv_obj_set_pos(canvas, 0, 0);
    lv_obj_move_background(canvas);
    s_last_night_min = -1;
    return true;
}

static void release_night_canvas(void)
{
    if (canvas) {
        lv_obj_delete(canvas);
        canvas = NULL;
    }
    if (canvas_buf) {
        heap_caps_free(canvas_buf);
        canvas_buf = NULL;
        canvas_pixels = NULL;
    }
    s_last_night_min = -1;
}

/* ── Canvas drawing helpers ── */

static void draw_pixel(int x, int y, uint8_t gray)
{
    if (x < 0 || x >= CANVAS_W || y < 0 || y >= CANVAS_H) return;
    uint8_t *px = &canvas_pixels[y * CANVAS_STRIDE + x / 2];
    uint8_t index = gray >> 4;
    if (x & 1) {
        *px = (*px & 0xF0) | index;
    } else {
        *px = (*px & 0x0F) | (index << 4);
    }
}

static void clear_canvas(void)
{
    if (canvas_pixels) {
        memset(canvas_pixels, 0, CANVAS_PIXEL_BYTES);
    }
}

static void draw_line(int x0, int y0, int x1, int y1, uint8_t gray)
{
    int dx = x1 > x0 ? x1 - x0 : x0 - x1;
    int dy = y1 > y0 ? y1 - y0 : y0 - y1;
    int sx = x0 < x1 ? 1 : -1;
    int sy = y0 < y1 ? 1 : -1;
    int err = dx - dy;
    while (1) {
        draw_pixel(x0, y0, gray);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 > -dy) { err -= dy; x0 += sx; }
        if (e2 < dx)  { err += dx; y0 += sy; }
    }
}

/* ── Draw chart ── */

static void draw_chart(void)
{
    if (!weather || !weather->valid || weather->count < 1) return;
    /* Night mode: canvas shows the dim clock, not the weather chart.
     * Don't overwrite — avoids the 10s flicker (set_indoor_env triggers
     * draw_chart every ~10s but night clock draws every 1s). */
    if (night_mode) return;

    /* ── Left: Time ── */
    time_t now = time(NULL);
    struct tm tm_now = {0};
    localtime_r(&now, &tm_now);
    {
        int hm = tm_now.tm_hour * 60 + tm_now.tm_min;
        char buf[8];
        snprintf(buf, sizeof(buf), "%02d:%02d",
                 (unsigned char)tm_now.tm_hour, (unsigned char)tm_now.tm_min);
        lv_label_set_text(time_label, buf);
        s_last_day_hm = hm;
    }
    /* ── Right: Weather (current condition + indoor temp in parens) ── */
    {
        char buf[64];
        const char *indoor = s_indoor_suffix[0] ? s_indoor_suffix : NULL;
        ESP_LOGI(TAG, "weather row: text='%s' indoor=%s",
                 weather->daily[0].current_text, indoor ? indoor : "(none)");
        if (indoor) {
            snprintf(buf, sizeof(buf), "%s %d\xc2\xb0 %s",
                     weather->daily[0].current_text,
                     weather->daily[0].current, indoor);
        } else {
            snprintf(buf, sizeof(buf), "%s %d\xc2\xb0",
                     weather->daily[0].current_text,
                     weather->daily[0].current);
        }
        lv_label_set_text(weather_label, buf);
    }

    {
        char buf[24];
        snprintf(buf, sizeof(buf), "%d\xc2\xb0 - %d\xc2\xb0",
                 weather->daily[0].low, weather->daily[0].high);
        lv_label_set_text(temp_label, buf);
    }
}

/* ── 7-segment digit drawing for night mode (1px-wide strokes) ── */

#define NIGHT_COLOR 0x11
#define SEG_W 24   /* digit cell width (multiple of 8: 0..23, right edge at 16) */
#define SEG_H 32   /* digit cell height (multiple of 8: 0..31, bottom at 32) */
#define SEG_GAP 8  /* gap between digits (multiple of 8) */
#define COLON_W 8  /* colon width (multiple of 8) */

static const uint8_t seg7_map[10] = {
    /* 0 */ 0x3F, /* A,B,C,D,E,F */
    /* 1 */ 0x06, /* B,C */
    /* 2 */ 0x5B, /* A,B,G,E,D */
    /* 3 */ 0x4F, /* A,B,G,C,D */
    /* 4 */ 0x66, /* F,G,B,C */
    /* 5 */ 0x6D, /* A,F,G,C,D */
    /* 6 */ 0x7D, /* A,F,G,E,D,C */
    /* 7 */ 0x07, /* A,B,C */
    /* 8 */ 0x7F, /* A,B,C,D,E,F,G */
    /* 9 */ 0x6F, /* A,F,G,B,C,D */
};

/* 8x8 grid mask: keep only top-left pixel in each 8x8 block (1/64 density) */
static void apply_grid_mask(void)
{
    for (int y = 0; y < CANVAS_H; y++) {
        for (int x = 0; x < CANVAS_W; x++) {
            if ((x & 7) || (y & 7)) {
                draw_pixel(x, y, 0);
            }
        }
    }
}

/* Bit positions: A=0, B=1, C=2, D=3, E=4, F=5, G=6
   All coordinates are multiples of 8 so 8x8 grid mask works uniformly. */
static void draw_seg7_digit(int ox, int oy, int digit, uint8_t gray)
{
    if (digit < 0 || digit > 9) return;
    uint8_t seg = seg7_map[digit];

    /* A: top horizontal y=0, x=0..16 */
    if (seg & 0x01) draw_line(ox + 0, oy + 0, ox + 16, oy + 0, gray);
    /* B: top-right vertical x=16, y=0..16 */
    if (seg & 0x02) draw_line(ox + 16, oy + 0, ox + 16, oy + 16, gray);
    /* C: bottom-right vertical x=16, y=16..32 */
    if (seg & 0x04) draw_line(ox + 16, oy + 16, ox + 16, oy + 32, gray);
    /* D: bottom horizontal y=32, x=0..16 */
    if (seg & 0x08) draw_line(ox + 0, oy + 32, ox + 16, oy + 32, gray);
    /* E: bottom-left vertical x=0, y=16..32 */
    if (seg & 0x10) draw_line(ox + 0, oy + 16, ox + 0, oy + 32, gray);
    /* F: top-left vertical x=0, y=0..16 */
    if (seg & 0x20) draw_line(ox + 0, oy + 0, ox + 0, oy + 16, gray);
    /* G: middle horizontal y=16, x=0..16 */
    if (seg & 0x40) draw_line(ox + 0, oy + 16, ox + 16, oy + 16, gray);
}

static void draw_night_clock(void)
{
    if (!ensure_night_canvas()) return;

    time_t now = time(NULL);
    struct tm tm_now = {0};
    localtime_r(&now, &tm_now);
    int h0 = tm_now.tm_hour / 10;
    int h1 = tm_now.tm_hour % 10;
    int m0 = tm_now.tm_min / 10;
    int m1 = tm_now.tm_min % 10;

    /* Night clock only shows HH:MM — redraw once per minute instead of
     * every second. */
    if (tm_now.tm_min == s_last_night_min && s_indicator_on == s_last_night_ind) return;
    s_last_night_min = tm_now.tm_min;
    s_last_night_ind = s_indicator_on;

    clear_canvas();

    /* OLED burn-in protection: shift 8px-aligned origin across 6 safe positions
     * every 5 minutes so the 7-seg dots never stress the same pixels all night. */
    static const int8_t SHIFT_X[3] = { -8, 0, 8 };
    static const int8_t SHIFT_Y[2] = { 0, 8 };
    int slot = (tm_now.tm_hour * 12 + tm_now.tm_min / 5);
    int dx = SHIFT_X[slot % 3];
    int dy = SHIFT_Y[(slot / 3) % 2];

    int total_w = SEG_W * 4 + COLON_W + SEG_GAP * 4;
    int start_x = (((CANVAS_W - total_w) / 2) & ~7) + dx;
    if (start_x < 0) start_x = 0;
    if (start_x + total_w > CANVAS_W) start_x = (CANVAS_W - total_w) & ~7;
    int start_y = dy; /* multiple of 8, 0..16 so digit height 32 fits inside 64 */

    int x = start_x;
    draw_seg7_digit(x, start_y, h0, NIGHT_COLOR); x += SEG_W + SEG_GAP;
    draw_seg7_digit(x, start_y, h1, NIGHT_COLOR); x += SEG_W + SEG_GAP;

    /* Colon: two single dots at multiples of 8 */
    draw_pixel(x + 0, start_y + 16, NIGHT_COLOR);
    draw_pixel(x + 0, start_y + 24, NIGHT_COLOR);
    x += COLON_W + SEG_GAP;

    draw_seg7_digit(x, start_y, m0, NIGHT_COLOR); x += SEG_W + SEG_GAP;
    draw_seg7_digit(x, start_y, m1, NIGHT_COLOR);

    apply_grid_mask();

    /* Audio indicator — drawn after grid mask, top-left 2x2 dot */
    if (s_indicator_on) {
        for (int y = 0; y < 2; y++)
            for (int x = 0; x < 2; x++)
                draw_pixel(x, y, NIGHT_COLOR);
    }

    lv_obj_invalidate(canvas);
}

void clock_screen_update_time(void)
{
    lvgl_adapter_lock();
    if (!time_label) {
        lvgl_adapter_unlock();
        return;
    }

    if (night_mode) {
        draw_night_clock();
        lvgl_adapter_unlock();
        return;
    }

    if (ble_indicator_label && (s_ble_indicator_visible ||
        !lv_obj_has_flag(ble_indicator_label, LV_OBJ_FLAG_HIDDEN))) {
        const char *alarm = temp_label ? lv_label_get_text(temp_label) : "";
        lv_point_t alarm_size = {0};
        lv_text_get_size(&alarm_size, alarm, &lv_font_station, 0, 0,
                         LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        int x = SEP_X + 7 + alarm_size.x + 3;
        if (x > CANVAS_W - 12) x = CANVAS_W - 12;
        lv_obj_set_pos(ble_indicator_label, x, 18);

        s_ble_indicator_phase = !s_ble_indicator_phase;
        if (s_ble_indicator_visible &&
            (!s_ble_indicator_blinking || s_ble_indicator_phase)) {
            lv_obj_remove_flag(ble_indicator_label, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(ble_indicator_label, LV_OBJ_FLAG_HIDDEN);
        }
    }

    time_t now = time(NULL);
    struct tm tm_now = {0};
    localtime_r(&now, &tm_now);

    int hm = tm_now.tm_hour * 60 + tm_now.tm_min;
    if (hm != s_last_day_hm) {
        char buf[8];
        snprintf(buf, sizeof(buf), "%02d:%02d",
                 (unsigned char)tm_now.tm_hour, (unsigned char)tm_now.tm_min);
        lv_label_set_text(time_label, buf);
        s_last_day_hm = hm;
    }
    lvgl_adapter_unlock();
}

/* ── Public API ── */

lv_obj_t *clock_screen_create(lv_obj_t *parent)
{
    lvgl_adapter_lock();
    container = lv_obj_create(parent);
    lv_obj_set_pos(container, 0, 0);
    lv_obj_set_size(container, CANVAS_W, CANVAS_H);
    lv_obj_set_style_bg_opa(container, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(container, 0, 0);
    lv_obj_remove_flag(container, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(container, LV_OBJ_FLAG_HIDDEN);

    /* Night-mode canvas (~8.2KB) is allocated lazily by ensure_night_canvas()
     * only when entering night mode, freeing precious internal DRAM in day mode
     * for Wi-Fi, BLE, and MP3 streaming. */
    s_last_day_hm = -1;

    /* ── Time label (left, big digital-7) ── */
    time_label = lv_label_create(container);
    lv_obj_set_style_text_color(time_label, lv_color_make(COL_TEMP, COL_TEMP, COL_TEMP), 0);
    lv_obj_set_style_text_font(time_label, &lv_font_digital, 0);
    lv_obj_set_style_text_align(time_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(time_label, 0, 2);
    lv_obj_set_size(time_label, TIME_W, 48);
    lv_label_set_text(time_label, "");

    /* ── Weather text (right half, top row — with indoor in parens) ── */
    weather_label = lv_label_create(container);
    lv_obj_set_style_text_color(weather_label, lv_color_make(0xFF, 0xFF, 0xFF), 0);
    lv_obj_set_style_text_font(weather_label, &lv_font_station, 0);
    lv_obj_set_style_text_align(weather_label, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_pos(weather_label, SEP_X + 7, 0);
    lv_obj_set_size(weather_label, CANVAS_W - SEP_X - 9, 18);
    lv_label_set_long_mode(weather_label, LV_LABEL_LONG_CLIP);
    lv_label_set_text(weather_label, "");
    lv_obj_add_flag(weather_label, LV_OBJ_FLAG_HIDDEN);

    /* ── Temperature range label (right half, second row) ── */
    temp_label = lv_label_create(container);
    lv_obj_set_style_text_color(temp_label, lv_color_make(COL_TEMP, COL_TEMP, COL_TEMP), 0);
    lv_obj_set_style_text_font(temp_label, &lv_font_station, 0);
    lv_obj_set_style_text_align(temp_label, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_pos(temp_label, SEP_X + 7, 18);
    lv_obj_set_size(temp_label, CANVAS_W - SEP_X - 9, 18);
    lv_label_set_long_mode(temp_label, LV_LABEL_LONG_CLIP);
    lv_label_set_text(temp_label, "");
    lv_obj_add_flag(temp_label, LV_OBJ_FLAG_HIDDEN);

    /* ── Station name (bottom row, full width, centered) ── */
    station_label = lv_label_create(container);
    lv_obj_set_style_text_color(station_label, lv_color_make(0xFF, 0xFF, 0xFF), 0);
    lv_obj_set_style_text_font(station_label, &lv_font_station, 0);
    lv_obj_set_style_text_align(station_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(station_label, 0, 36);
    lv_obj_set_size(station_label, CANVAS_W, 18);
    lv_obj_set_style_bg_opa(station_label, LV_OPA_TRANSP, 0);
    lv_label_set_long_mode(station_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(station_label, "");
    lv_obj_add_flag(station_label, LV_OBJ_FLAG_HIDDEN);

    /* A small marker is positioned after the current alarm text by
     * clock_screen_update_time(), which runs inside the LVGL task. */
    ble_indicator_label = lv_label_create(container);
    lv_obj_set_style_text_color(ble_indicator_label, lv_color_make(0xFF, 0xFF, 0xFF), 0);
    lv_obj_set_style_text_font(ble_indicator_label, &lv_font_station, 0);
    lv_obj_set_pos(ble_indicator_label, CANVAS_W - 12, 18);
    lv_obj_set_size(ble_indicator_label, 12, 18);
    lv_label_set_text(ble_indicator_label, "B");
    lv_obj_add_flag(ble_indicator_label, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *result = container;
    lvgl_adapter_unlock();
    return result;
}

void clock_screen_set_station_name(const char *name)
{
    lvgl_adapter_lock();
    if (!station_label || night_mode) {
        lvgl_adapter_unlock();
        return;
    }

    if (name && name[0]) {
        lv_label_set_text(station_label, name);
    } else {
        lv_label_set_text(station_label, "Streaming...");
    }
    lv_obj_clear_flag(station_label, LV_OBJ_FLAG_HIDDEN);
    lvgl_adapter_unlock();
    lvgl_adapter_wake();
}

void clock_screen_set_audio_indicator(bool on)
{
    lvgl_adapter_lock();
    s_indicator_on = on;
    if (canvas) lv_obj_invalidate(canvas);
    lvgl_adapter_unlock();
}

void clock_screen_set_ble_indicator(bool visible, bool blinking)
{
    s_ble_indicator_visible = visible;
    s_ble_indicator_blinking = blinking;
}

void clock_screen_set_indoor_env(float temp_c, float humidity)
{
    lvgl_adapter_lock();
    if (isnan(temp_c)) {  /* sensor absent */
        ESP_LOGI(TAG, "indoor env: sensor absent (NaN)");
        s_indoor_suffix[0] = '\0';
        if (weather && weather->valid) draw_chart();
        lvgl_adapter_unlock();
        return;
    }

    snprintf(s_indoor_suffix, sizeof(s_indoor_suffix),
             "(内%.1f\xc2\xb0%.0f%%)", temp_c, humidity);
    ESP_LOGI(TAG, "indoor env: %.1f°C %.0f%%RH  →  suffix='%s'",
             temp_c, humidity, s_indoor_suffix);
    if (weather && weather->valid) draw_chart();
    lvgl_adapter_unlock();
}

void clock_screen_set_indoor_full(float temp_c, float humidity)
{
    lvgl_adapter_lock();
    if (!weather_label || night_mode) {
        lvgl_adapter_unlock();
        return;
    }

    char buf[32];
    if (isnan(temp_c)) {
        lv_label_set_text(weather_label, "");
    } else {
        snprintf(buf, sizeof(buf), "室内 %.1f\xc2\xb0 %.0f%%", temp_c, humidity);
        lv_label_set_text(weather_label, buf);
    }
    lv_obj_remove_flag(weather_label, LV_OBJ_FLAG_HIDDEN);
    lvgl_adapter_unlock();
}

void clock_screen_set_alarm_time(int hour, int minute)
{
    lvgl_adapter_lock();
    if (!temp_label || night_mode) {
        lvgl_adapter_unlock();
        return;
    }

    char buf[32];
    snprintf(buf, sizeof(buf), "闹钟 %02d:%02d", hour, minute);
    lv_label_set_text(temp_label, buf);
    lv_obj_remove_flag(temp_label, LV_OBJ_FLAG_HIDDEN);
    lvgl_adapter_unlock();
}

void clock_screen_set_alarm_off(void)
{
    lvgl_adapter_lock();
    if (!temp_label || night_mode) {
        lvgl_adapter_unlock();
        return;
    }

    lv_label_set_text(temp_label, "闹铃关闭");
    lv_obj_remove_flag(temp_label, LV_OBJ_FLAG_HIDDEN);
    lvgl_adapter_unlock();
}

void clock_screen_show_button_hint(void)
{
    lvgl_adapter_lock();
    if (!station_label || night_mode) {
        lvgl_adapter_unlock();
        return;
    }

    lv_label_set_text(station_label, "按左键播放");
    lv_obj_clear_flag(station_label, LV_OBJ_FLAG_HIDDEN);
    lvgl_adapter_unlock();
    lvgl_adapter_wake();
}

void clock_screen_show_button_hint_agent_off(void)
{
    lvgl_adapter_lock();
    if (!station_label || night_mode) {
        lvgl_adapter_unlock();
        return;
    }

    lv_label_set_text(station_label, "左键同步时间 · 右键睡眠");
    lv_obj_clear_flag(station_label, LV_OBJ_FLAG_HIDDEN);
    lvgl_adapter_unlock();
    lvgl_adapter_wake();
}

void clock_screen_set_data(const weather_data_t *data)
{
    lvgl_adapter_lock();
    weather = data;
    if (!weather || !weather->valid) {
        ESP_LOGI(TAG, "set_data: invalid weather data");
        lvgl_adapter_unlock();
        return;
    }
    ESP_LOGI(TAG, "set_data: %s %d°/%d°",
             weather->daily[0].day_text,
             weather->daily[0].high, weather->daily[0].low);

    if (night_mode) {
        lvgl_adapter_unlock();
        return; /* Don't change visibility during night mode */
    }

    /* Show weather data */
    if (weather_label) lv_obj_remove_flag(weather_label, LV_OBJ_FLAG_HIDDEN);
    if (temp_label) lv_obj_remove_flag(temp_label, LV_OBJ_FLAG_HIDDEN);
    draw_chart();
    lv_obj_invalidate(container);
    lv_refr_now(lv_disp_get_default());
    lvgl_adapter_unlock();
}

void clock_screen_show(void)
{
    lvgl_adapter_lock();
    if (!container) {
        lvgl_adapter_unlock();
        return;
    }

    /* Apply night/day mode based on current time on first show.
     * night_mode starts as false but the clock may already be in night
     * hours (e.g. after a cold boot at 22:00). Without this, the
     * display shows a broken half-night-half-day state until the user
     * long-presses the button. */
    clock_screen_set_night_mode(clock_screen_is_night_time());

    if (weather && weather->valid) {
        draw_chart();
    }
    lv_obj_remove_flag(container, LV_OBJ_FLAG_HIDDEN);
    lv_obj_invalidate(container);
    lvgl_adapter_unlock();
}

bool clock_screen_is_night_time(void)
{
    /* Override takes priority (session-only, resets to auto on wake) */
    if (s_night_override == 1) return true;   /* force night */
    if (s_night_override == 0) return false;  /* force day */

    time_t now = time(NULL);
    struct tm tm_now = {0};
    localtime_r(&now, &tm_now);
    int h = tm_now.tm_hour;
    int m = tm_now.tm_min;
    int start_h = CONFIG_NIGHT_START_HOUR;
    int start_m = CONFIG_NIGHT_START_MINUTE;
    int end_h = CONFIG_NIGHT_END_HOUR;

    bool after_start = (h > start_h) || (h == start_h && m >= start_m);
    bool before_end = (h < end_h);

    if (start_h > end_h) {
        /* Night crosses midnight (e.g. 22:00 → 06:00) */
        return after_start || before_end;
    } else {
        /* Night within a single day (e.g. 03:00 → 06:00) */
        return after_start && before_end;
    }
}

void clock_screen_set_night_override(int8_t override)
{
    s_night_override = override;
}

int8_t clock_screen_get_night_override(void)
{
    return s_night_override;
}

void clock_screen_set_night_mode(bool enable)
{
    lvgl_adapter_lock();
    if (night_mode == enable) {
        lvgl_adapter_unlock();
        return;
    }
    night_mode = enable;

    if (enable) {
        ssd1322_set_contrast(0x01); /* dim contrast current */
        if (container) lv_obj_set_pos(container, 0, 0);
        if (ensure_night_canvas() && canvas) {
            lv_obj_remove_flag(canvas, LV_OBJ_FLAG_HIDDEN);
        }
        if (time_label) lv_obj_add_flag(time_label, LV_OBJ_FLAG_HIDDEN);
        if (weather_label) lv_obj_add_flag(weather_label, LV_OBJ_FLAG_HIDDEN);
        if (temp_label) lv_obj_add_flag(temp_label, LV_OBJ_FLAG_HIDDEN);
        if (station_label) lv_obj_add_flag(station_label, LV_OBJ_FLAG_HIDDEN);
        if (ble_indicator_label) lv_obj_add_flag(ble_indicator_label, LV_OBJ_FLAG_HIDDEN);
        draw_night_clock();
    } else {
        ssd1322_set_contrast(0x9F); /* restore normal contrast */
        release_night_canvas();     /* reclaim ~8.2KB DRAM for day mode */
        s_last_day_hm = -1;
        if (time_label) lv_obj_remove_flag(time_label, LV_OBJ_FLAG_HIDDEN);
        if ((weather && weather->valid) ||
            (weather_label && lv_label_get_text(weather_label)[0])) {
            if (weather_label) lv_obj_remove_flag(weather_label, LV_OBJ_FLAG_HIDDEN);
        }
        if ((weather && weather->valid) ||
            (temp_label && lv_label_get_text(temp_label)[0])) {
            if (temp_label) lv_obj_remove_flag(temp_label, LV_OBJ_FLAG_HIDDEN);
        }
        if (station_label && lv_label_get_text(station_label)[0]) {
            lv_obj_remove_flag(station_label, LV_OBJ_FLAG_HIDDEN);
        }
        draw_chart();
    }
    lv_obj_invalidate(container);
    lvgl_adapter_unlock();
}

void clock_screen_deinit(void)
{
    lvgl_adapter_lock();
    release_night_canvas();
    lvgl_adapter_unlock();
}
