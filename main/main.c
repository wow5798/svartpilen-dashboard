#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#include "esp_app_desc.h"
#include "esp_err.h"
#include "esp_log.h"
#include "ble_ams.h"
#include "ble_time.h"
#include "can_bus.h"
#include "di_button.h"
#include "sys_diag.h"
#include "trip_odometer.h"
#include "esp_lv_adapter.h"
#include "lvgl.h"
#include "waveshare_rgb_lcd_port.h"

LV_FONT_DECLARE(lv_font_dinish_bold_88);
LV_FONT_DECLARE(lv_font_dinish_bold_96);
/* BIZ UDGothic Bold 24 px: ASCII, Latin-1, JIS X 0208 symbols/kana and
   level 1 + 2 kanji (song title). */
LV_FONT_DECLARE(lv_font_jp_title_24);
/* Digits, "-", "N" and space only (SPEED / GEAR values). */
LV_FONT_DECLARE(lv_font_dinish_bold_112);
LV_FONT_DECLARE(lv_font_dinish_semibold_14);
LV_FONT_DECLARE(lv_font_dinish_semibold_16);
LV_FONT_DECLARE(lv_font_dinish_semibold_20);
LV_FONT_DECLARE(lv_font_dinish_semibold_28);
LV_FONT_DECLARE(lv_font_dinish_semibold_40);

static const char *TAG = "svartpilen_ui";

#define C_BG          0x080E15
#define C_PANEL       0x15212D
#define C_PANEL_ALT   0x192633
#define C_TEXT        0xF4F6F8
#define C_MUTED       0xAAB5C1
#define C_FOOTER_DIM  0x6E7A87   /* darker grey: footer brand text */
#define C_LINE        0x40505F
#define C_ORANGE      0xF58212
#define C_GREEN       0x16C75B
#define C_YELLOW      0xF2C313
#define C_RED         0xF04444
#define C_BAR_OFF     0x263441

#define LCD_W 800
#define LCD_H 480

/* RPM bar: provisional full scale. Not the official rev limit. */
#define RPM_BAR_MAX        10000U
#define RPM_SEGMENT_COUNT  18
#define RPM_BAR_X          16     /* flush with the header text at x=16 */
#define RPM_BAR_W          768
#define RPM_BAR_GAP        3

/* Provisional freshness limits (not yet derived from vehicle log timing). */
#define RPM_HOLD_MS        500U   /* last non-zero 0x120 RPM candidate */
#define GEAR_TIMEOUT_MS    300U   /* 0x129 */
#define COOLANT_TIMEOUT_MS 2000U  /* 0x540 D0 == 0x04 */
#define THROTTLE_TIMEOUT_MS 300U  /* 0x120 D2 */

#define THROTTLE_RAW_MAX   255U
/* Bottom row: THROTTLE panel 458 px, TODAY DISTANCE panel 318 px, 8 px gap.
   Inner content keeps 20 px left/right margins. */
#define THROTTLE_PANEL_W   458

/* SPEED / GEAR values (lv_font_dinish_bold_112: line height 81, baseline 2
   from the bottom). Label top 57 puts the baseline at y=136 in the panel. */
#define BIG_VALUE_H        81
#define BIG_VALUE_Y        (136 - (BIG_VALUE_H - 2))
#define TRIP_PANEL_X       (8 + THROTTLE_PANEL_W + 8)
#define TRIP_PANEL_W       318
#define THROTTLE_BAR_W     (THROTTLE_PANEL_W - 40)

/* Footer labels: height = font line height (15 px) so the text bottom sits
   8 px above the bottom of the 480 px screen, matching the header top margin. */
#define FOOTER_LABEL_H     15
#define FOOTER_Y           (EXAMPLE_LCD_V_RES - FOOTER_LABEL_H - 8)

static lv_obj_t *clock_value;
static lv_obj_t *title_value;
static lv_obj_t *title_icon;
static lv_obj_t *title_remaining;
static lv_obj_t *can_status_label;
static lv_obj_t *can_status_box;
static lv_obj_t *speed_value;
static lv_obj_t *gear_value;
static lv_obj_t *coolant_value;
static lv_obj_t *ride_value;
static lv_obj_t *throttle_value;
static lv_obj_t *trip_value;
static lv_obj_t *throttle_bar;
static lv_obj_t *rpm_segments[RPM_SEGMENT_COUNT];
static lv_obj_t *rpm_value;
static int rpm_lit_count = -1;

/* Written by the CAN RX task callback, applied by the LVGL timer. */
static atomic_int pending_can_state = CAN_BUS_STOPPED;
static int applied_can_state = -1;

static lv_obj_t *make_box(lv_obj_t *parent, int x, int y, int w, int h,
                          uint32_t color, int radius)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_bg_color(obj, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(obj, radius, LV_PART_MAIN);
    lv_obj_set_style_border_width(obj, 0, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(obj, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(obj, 0, LV_PART_MAIN);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(obj, LV_SCROLLBAR_MODE_OFF);
    return obj;
}

static lv_obj_t *make_label(lv_obj_t *parent, const char *text,
                            int x, int y, int w, int h,
                            const lv_font_t *font, uint32_t color,
                            lv_text_align_t align)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_pos(label, x, y);
    lv_obj_remove_flag(label, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(label, w, h);
    lv_obj_set_style_text_font(label, font, LV_PART_MAIN);
    lv_obj_set_style_text_color(label, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_text_align(label, align, LV_PART_MAIN);
    lv_obj_set_style_text_line_space(label, 0, LV_PART_MAIN);
    return label;
}

static void make_separator(lv_obj_t *parent, int x, int y, int w, int h)
{
    make_box(parent, x, y, w, h, C_LINE, 0);
}

static uint32_t rpm_color(int index)
{
    if (index < 10) return C_GREEN;
    if (index < 14) return C_YELLOW;
    return C_RED;
}

/* X position of a given RPM on the bar (0 .. RPM_BAR_MAX -> bar left .. right). */
static int rpm_bar_x(uint32_t rpm)
{
    return RPM_BAR_X + (int)((rpm * RPM_BAR_W) / RPM_BAR_MAX);
}

static void create_rpm_scale(lv_obj_t *screen)
{
    const int y = 94;
    const int segment_h = 14;

    /* Segments fill RPM_BAR_X .. RPM_BAR_X + RPM_BAR_W exactly,
       each covering RPM_BAR_MAX / RPM_SEGMENT_COUNT RPM. */
    for (int i = 0; i < RPM_SEGMENT_COUNT; i++) {
        const int x_start = RPM_BAR_X +
            (i * (RPM_BAR_W + RPM_BAR_GAP)) / RPM_SEGMENT_COUNT;
        const int x_end = RPM_BAR_X +
            ((i + 1) * (RPM_BAR_W + RPM_BAR_GAP)) / RPM_SEGMENT_COUNT -
            RPM_BAR_GAP;
        rpm_segments[i] = make_box(screen, x_start, y,
                                   x_end - x_start, segment_h,
                                   C_BAR_OFF, 4);
    }

    const uint32_t tick_rpm[] = {0, 4000, 8000, RPM_BAR_MAX};
    for (int i = 0; i < 4; i++) {
        int x = rpm_bar_x(tick_rpm[i]) - 1;
        if (x < RPM_BAR_X) x = RPM_BAR_X;
        if (x > RPM_BAR_X + RPM_BAR_W - 2) x = RPM_BAR_X + RPM_BAR_W - 2;
        make_box(screen, x, 115, 2, 8, C_TEXT, 0);
    }

    make_label(screen, "0", RPM_BAR_X, 124, 70, 20,
               &lv_font_dinish_semibold_14, C_MUTED, LV_TEXT_ALIGN_LEFT);
    make_label(screen, "4,000", rpm_bar_x(4000) - 50, 124, 100, 20,
               &lv_font_dinish_semibold_14, C_MUTED, LV_TEXT_ALIGN_CENTER);
    make_label(screen, "8,000", rpm_bar_x(8000) - 50, 124, 100, 20,
               &lv_font_dinish_semibold_14, C_MUTED, LV_TEXT_ALIGN_CENTER);
    make_label(screen, "10,000", RPM_BAR_X + RPM_BAR_W - 80, 124, 80, 20,
               &lv_font_dinish_semibold_14, C_MUTED, LV_TEXT_ALIGN_RIGHT);
}

/* Updates segment colors only when the lit count changes. */
static void set_rpm_bar(bool valid, uint32_t rpm)
{
    int lit = 0;
    if (valid) {
        if (rpm > RPM_BAR_MAX) rpm = RPM_BAR_MAX;
        lit = (int)((rpm * RPM_SEGMENT_COUNT + RPM_BAR_MAX / 2) / RPM_BAR_MAX);
    }
    if (lit == rpm_lit_count) {
        return;
    }

    for (int i = 0; i < RPM_SEGMENT_COUNT; i++) {
        const bool was_on = i < rpm_lit_count;
        const bool on = i < lit;
        if (rpm_lit_count < 0 || was_on != on) {
            lv_obj_set_style_bg_color(rpm_segments[i],
                                      lv_color_hex(on ? rpm_color(i) : C_BAR_OFF),
                                      LV_PART_MAIN);
        }
    }
    rpm_lit_count = lit;
}

static void create_dashboard(void)
{
    lv_obj_t *screen = lv_screen_active();
    lv_obj_remove_style_all(screen);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(screen, lv_color_hex(C_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_scrollbar_mode(screen, LV_SCROLLBAR_MODE_OFF);

    /* Header */
    make_label(screen, "SVARTPILEN", 16, 7, 190, 36,
               &lv_font_dinish_semibold_28, C_TEXT, LV_TEXT_ALIGN_LEFT);
    make_label(screen, "701", 180, 7, 70, 36,
               &lv_font_dinish_semibold_28, C_ORANGE, LV_TEXT_ALIGN_LEFT);
    /* Clock: "--:--" until the first BLE CTS sync from the iPhone. */
    clock_value = make_label(screen, "--:--", 584, 13, 78, 30,
               &lv_font_dinish_semibold_28, C_TEXT, LV_TEXT_ALIGN_RIGHT);
    can_status_box = make_box(screen, 680, 9, 104, 29, 0x087B43, 15);
    can_status_label = make_label(screen, "CAN OFFLINE", 684, 18, 96, 20,
                                  &lv_font_dinish_semibold_14, C_TEXT, LV_TEXT_ALIGN_CENTER);

    /* RPM strip */
    make_label(screen, "ENGINE RPM", 16, 60, 220, 26,
               &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);
    rpm_value = make_label(screen, "---- RPM", 600, 70, 184, 24,
                            &lv_font_dinish_semibold_16, C_ORANGE, LV_TEXT_ALIGN_RIGHT);
    create_rpm_scale(screen);

    /* Main row */
    lv_obj_t *speed_panel = make_box(screen, 8, 151, 322, 160, C_PANEL, 12);
    make_label(speed_panel, "SPEED", 20, 12, 150, 24,
               &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);
    /* "km/h" (45 px wide) ends 20 px before the panel's right edge (x=302),
       matching the 20 px left margin of the title. The 112 px value
       (baseline y=136, same as "km/h") is centred in x=63..265 so the widest
       3 digits (172 px) end at x=250, 7 px before "km/h" (x=257). */
    speed_value = make_label(speed_panel, "--", 63, BIG_VALUE_Y, 202, BIG_VALUE_H,
                             &lv_font_dinish_bold_112, C_TEXT, LV_TEXT_ALIGN_CENTER);
    make_label(speed_panel, "km/h", 257, 120, 50, 26,
               &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);

    lv_obj_t *gear_panel = make_box(screen, 338, 151, 188, 160, C_PANEL, 12);
    make_label(gear_panel, "GEAR", 12, 12, 164, 24,
               &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_CENTER);
    gear_value = make_label(gear_panel, "4", 12, BIG_VALUE_Y, 164, BIG_VALUE_H,
                            &lv_font_dinish_bold_112, C_ORANGE, LV_TEXT_ALIGN_CENTER);

    lv_obj_t *right_panel = make_box(screen, 534, 151, 258, 160, C_PANEL, 12);
    make_label(right_panel, "COOLANT", 16, 16, 110, 22,
               &lv_font_dinish_semibold_16, C_MUTED, LV_TEXT_ALIGN_LEFT);
    coolant_value = make_label(right_panel, "--", 102, 22, 104, 52,
                               &lv_font_dinish_semibold_40, C_TEXT, LV_TEXT_ALIGN_RIGHT);
    make_label(right_panel, "°C", 210, 39, 38, 24,
               &lv_font_dinish_semibold_16, C_TEXT, LV_TEXT_ALIGN_LEFT);
    make_separator(right_panel, 16, 78, 226, 1);
    make_label(right_panel, "RIDE TIME", 16, 94, 100, 22,
               &lv_font_dinish_semibold_16, C_MUTED, LV_TEXT_ALIGN_LEFT);
    ride_value = make_label(right_panel, "--", 94, 102, 148, 52,
                               &lv_font_dinish_semibold_40, C_TEXT, LV_TEXT_ALIGN_RIGHT);

    /* Bottom row */
    lv_obj_t *throttle_panel = make_box(screen, 8, 321, THROTTLE_PANEL_W, 82, C_PANEL, 12);
    make_label(throttle_panel, "THROTTLE", 20, 12, 180, 24,
               &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);
    throttle_value = make_label(throttle_panel, "---/255", THROTTLE_PANEL_W - 20 - 138, 8, 138, 36,
                                &lv_font_dinish_semibold_28, C_TEXT, LV_TEXT_ALIGN_RIGHT);
    make_box(throttle_panel, 20, 54, THROTTLE_BAR_W, 14, C_BAR_OFF, 5);
    throttle_bar = make_box(throttle_panel, 20, 54, 1, 14, C_ORANGE, 5);

    lv_obj_t *trip_panel = make_box(screen, TRIP_PANEL_X, 321, TRIP_PANEL_W, 82,
                                    C_PANEL, 12);
    make_label(trip_panel, "DISTANCE", 20, 12, 100, 24,
               &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);
    /* "km" (26 px wide) ends 20 px before the panel's right edge, matching
       the 20 px left margin of the title; the value is right-aligned 6 px
       before "km". */
    trip_value = make_label(trip_panel, "--", TRIP_PANEL_W - 20 - 26 - 6 - 178, 22,
                            178, 62,
                            &lv_font_dinish_semibold_40, C_TEXT, LV_TEXT_ALIGN_RIGHT);
    make_label(trip_panel, "km", TRIP_PANEL_W - 20 - 26, 37, 30, 26,
               &lv_font_dinish_semibold_20, C_TEXT, LV_TEXT_ALIGN_LEFT);

    /* Song title (iPhone AMS) in the gap between the bottom row (ends at
       y=403) and the footer (text from y=457): 26 px line centred at y=430.
       A fixed music icon (LVGL LV_SYMBOL_AUDIO, Montserrat 24, 24 px wide)
       sits at x=16; the title starts 8 px to its right and scrolls inside
       x=48..672 when too long. The remaining time ("-3:21", up to
       "-1:23:45" = 96 px) is right-aligned at x=784, 12 px after the title. Both fonts put the baseline 22 px below the
       label top, so the same y aligns them. Hidden when nothing is playing. */
    title_icon = make_label(screen, LV_SYMBOL_AUDIO, 16, 417, 24, 27,
                            &lv_font_montserrat_24, C_GREEN, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_hidden(title_icon, true);
    title_value = make_label(screen, "", 48, 417, 624, 26,
                             &lv_font_jp_title_24, C_GREEN, LV_TEXT_ALIGN_LEFT);
    lv_label_set_long_mode(title_value, LV_LABEL_LONG_SCROLL_CIRCULAR);
    title_remaining = make_label(screen, "", 684, 417, 100, 26,
                                 &lv_font_jp_title_24, C_GREEN, LV_TEXT_ALIGN_RIGHT);

    /* Footer: no separator line; labels sit at the bottom edge of the screen. */
    make_label(screen, "HUSQVARNA / 701", 16, FOOTER_Y, 280, FOOTER_LABEL_H,
               &lv_font_dinish_semibold_16, C_FOOTER_DIM, LV_TEXT_ALIGN_LEFT);
    make_label(screen, "RACING MODE", 590, FOOTER_Y, 194, FOOTER_LABEL_H,
               &lv_font_dinish_semibold_16, C_ORANGE, LV_TEXT_ALIGN_RIGHT);

    /* System version (PROJECT_VER), right-aligned just left of "RACING MODE". */
    lv_point_t racing_size;
    lv_text_get_size(&racing_size, "RACING MODE", &lv_font_dinish_semibold_16,
                     0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    const int version_right = 784 - racing_size.x - 16;
    const int version_w = 200;
    char version_text[40];
    snprintf(version_text, sizeof(version_text), "v%s",
             esp_app_get_description()->version);
    make_label(screen, version_text, version_right - version_w, FOOTER_Y,
               version_w, FOOTER_LABEL_H,
               &lv_font_dinish_semibold_16, C_MUTED, LV_TEXT_ALIGN_RIGHT);
}

static bool is_fresh(uint32_t now_ms, uint32_t last_rx_ms, uint32_t timeout_ms)
{
    return (uint32_t)(now_ms - last_rx_ms) <= timeout_ms;
}

static void apply_can_status(can_bus_state_t state)
{
    const char *text = "CAN OFFLINE";
    uint32_t color = 0x087B43;
    uint32_t text_color = C_TEXT;

    switch (state) {
    case CAN_BUS_LISTENING:
        text = "CAN LISTEN";
        color = C_GREEN;
        text_color = C_BG;
        break;
    case CAN_BUS_ERROR:
        text = "CAN ERROR";
        color = C_RED;
        break;
    case CAN_BUS_BUS_OFF:
        text = "CAN BUS OFF";
        color = C_RED;
        break;
    case CAN_BUS_STOPPED:
    default:
        break;
    }

    lv_label_set_text(can_status_label, text);
    lv_obj_set_style_bg_color(can_status_box, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_text_color(can_status_label,
                                lv_color_hex(text_color), LV_PART_MAIN);
}

/* Runs in the LVGL task (lv_timer), so LVGL is already locked. */
static void can_ui_update(lv_timer_t *timer)
{
    (void)timer;

    const int can_state = atomic_load(&pending_can_state);
    if (can_state != applied_can_state) {
        applied_can_state = can_state;
        apply_can_status((can_bus_state_t)can_state);
    }

    can_bus_snapshot_t data;
    if (!can_bus_get_snapshot(&data)) {
        return;
    }

    const uint32_t now_ms = esp_log_timestamp();
    const bool rpm_valid = data.seen_rpm_nonzero &&
        is_fresh(now_ms, data.last_rpm_nonzero_ms, RPM_HOLD_MS);
    const bool gear_valid = data.seen_129 &&
        is_fresh(now_ms, data.last_rx_129_ms, GEAR_TIMEOUT_MS);
    const bool coolant_valid = data.seen_coolant &&
        is_fresh(now_ms, data.last_coolant_ms, COOLANT_TIMEOUT_MS);
    const bool throttle_valid = data.seen_120 &&
        is_fresh(now_ms, data.last_rx_120_ms, THROTTLE_TIMEOUT_MS);

    char text[24];

    /* RPM: 0x120 D0-D1 only. */
    if (rpm_valid) {
        snprintf(text, sizeof(text), "%u RPM", (unsigned int)data.rpm_120);
    } else {
        snprintf(text, sizeof(text), "---- RPM");
    }
    lv_label_set_text(rpm_value, text);
    set_rpm_bar(rpm_valid, data.rpm_120);

    /* GEAR: 0x129 D0 upper nibble only. Valid values: 0 = N, 1..6.
       Any other value is shown as "-". */
    if (gear_valid && data.gear_129 <= 6) {
        if (data.gear_129 == 0) {
            lv_label_set_text(gear_value, "N");
        } else {
            snprintf(text, sizeof(text), "%u", (unsigned int)data.gear_129);
            lv_label_set_text(gear_value, text);
        }
    } else {
        lv_label_set_text(gear_value, "-");
    }

    /* COOLANT: 0x540 (D0 == 0x04) D2 raw value, no scaling. */
    if (coolant_valid) {
        snprintf(text, sizeof(text), "%u", (unsigned int)data.coolant_raw);
        lv_label_set_text(coolant_value, text);
    } else {
        lv_label_set_text(coolant_value, "--");
    }

    /* THROTTLE: 0x120 D2 raw value 0-255, no scaling. */
    if (throttle_valid) {
        snprintf(text, sizeof(text), "%u/255", (unsigned int)data.throttle_raw);
        lv_label_set_text(throttle_value, text);
        int32_t width = (int32_t)((data.throttle_raw * THROTTLE_BAR_W) /
                                  THROTTLE_RAW_MAX);
        lv_obj_set_width(throttle_bar, width < 1 ? 1 : width);
    } else {
        lv_label_set_text(throttle_value, "---/255");
        lv_obj_set_width(throttle_bar, 1);
    }

    /* DISTANCE: today's distance. "--" while the wheel speed scale is not
       calibrated, because nothing is being integrated. */
    trip_odometer_view_t trip;
    trip_odometer_get(&trip);
    if (trip.calibrated) {
        snprintf(text, sizeof(text), "%.1f", trip.km);
        lv_label_set_text(trip_value, text);
    } else {
        lv_label_set_text(trip_value, "--");
    }

    /* RIDE TIME: today's engine-running time as H:MM. */
    snprintf(text, sizeof(text), "%u:%02u",
             (unsigned int)(trip.ride_s / 3600U),
             (unsigned int)((trip.ride_s / 60U) % 60U));
    lv_label_set_text(ride_value, text);

    /* Speed: not defined in CAN_DATASHEET.md, so always shown as not
       acquired. */
    lv_label_set_text(speed_value, "--");
}

/* Runs in the LVGL task (lv_timer). Shows the system clock, which BLE CTS
   sets and which keeps running while the iPhone is disconnected. */
static void clock_ui_update(lv_timer_t *timer)
{
    (void)timer;
    static int shown_minute = -1;
    static uint32_t shown_title_seq;

    /* Song title from the iPhone (AMS); updated only when it changes. */
    char title[160];
    const uint32_t title_seq = ble_ams_get_title(title, sizeof(title));
    if (title_seq != shown_title_seq) {
        shown_title_seq = title_seq;
        lv_label_set_text(title_value, title);
        lv_obj_set_hidden(title_icon, title[0] == '\0');
    }

    /* Remaining time of the track, right end of the title row. */
    static int shown_remaining = -2;
    int remaining = -1;
    if (!ble_ams_get_remaining(&remaining)) {
        remaining = -1;
    }
    if (remaining != shown_remaining) {
        shown_remaining = remaining;
        char text[16] = "";
        if (remaining >= 3600) {
            snprintf(text, sizeof(text), "-%d:%02d:%02d", remaining / 3600,
                     (remaining / 60) % 60, remaining % 60);
        } else if (remaining >= 0) {
            snprintf(text, sizeof(text), "-%d:%02d", remaining / 60, remaining % 60);
        }
        lv_label_set_text(title_remaining, text);
    }

    if (!ble_time_is_synced()) {
        return;
    }

    const time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    const int minute_of_day = tm.tm_hour * 60 + tm.tm_min;
    if (minute_of_day == shown_minute) {
        return;
    }
    shown_minute = minute_of_day;

    char text[8];
    snprintf(text, sizeof(text), "%02d:%02d", tm.tm_hour, tm.tm_min);
    lv_label_set_text(clock_value, text);
}

/* Called from the CAN RX task. Must not block or touch LVGL. */
static void can_status_changed(can_bus_state_t state)
{
    atomic_store(&pending_can_state, (int)state);
}

void app_main(void)
{
    /* Reset reason first, so a crash before the UI is still reported. */
    sys_diag_start();

    const esp_lv_adapter_rotation_t rotation = ESP_LV_ADAPTER_ROTATE_0;
    const esp_lv_adapter_tear_avoid_mode_t tear_mode =
        ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT_RGB;
    const uint8_t frame_buffer_count =
        esp_lv_adapter_get_required_frame_buffer_count(tear_mode, rotation);

    esp_lcd_panel_handle_t panel_handle = NULL;
    esp_lcd_touch_handle_t touch_handle = NULL;

    ESP_ERROR_CHECK(waveshare_esp32_s3_rgb_lcd_init(
        frame_buffer_count, &panel_handle, &touch_handle));
    ESP_ERROR_CHECK(waveshare_rgb_lcd_backlight_on());

    esp_lv_adapter_config_t adapter_config = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter_config.task_stack_size = 12 * 1024;
    adapter_config.stack_in_psram = true;
    ESP_ERROR_CHECK(esp_lv_adapter_init(&adapter_config));

    esp_lv_adapter_display_config_t display_config =
        ESP_LV_ADAPTER_DISPLAY_RGB_DEFAULT_CONFIG(
            panel_handle, NULL, EXAMPLE_LCD_H_RES, EXAMPLE_LCD_V_RES, rotation);
    display_config.profile.use_psram = true;

    lv_display_t *display = esp_lv_adapter_register_display(&display_config);
    assert(display != NULL);

    if (touch_handle != NULL) {
        esp_lv_adapter_touch_config_t touch_config =
            ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(display, touch_handle);
        lv_indev_t *touch = esp_lv_adapter_register_touch(&touch_config);
        assert(touch != NULL);
    }

    ESP_ERROR_CHECK(esp_lv_adapter_start());

    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        create_dashboard();
        lv_timer_create(can_ui_update, 100, NULL);
        lv_timer_create(clock_ui_update, 1000, NULL);
        esp_lv_adapter_unlock();
    }

    ESP_LOGI(TAG, "Svartpilen dashboard UI started with live CAN data bindings");

    /* CAN starts in Listen Only mode. No frames are transmitted. */
    esp_err_t can_result = can_bus_start(can_status_changed);
    if (can_result != ESP_OK) {
        ESP_LOGE(TAG, "CAN initialization failed; dashboard remains active: %s",
                 esp_err_to_name(can_result));
    }

    /* BLE: read the date and time from the iPhone's Current Time Service. */
    esp_err_t ble_result = ble_time_start();
    if (ble_result != ESP_OK) {
        ESP_LOGE(TAG, "BLE time sync unavailable; clock stays at --:--: %s",
                 esp_err_to_name(ble_result));
    }

    /* DI0 push button -> next (short) / previous (long) track over BLE HID. */
    esp_err_t button_result = di_button_start();
    if (button_result != ESP_OK) {
        ESP_LOGE(TAG, "DI0 button unavailable: %s", esp_err_to_name(button_result));
    }

    /* Today's distance: restored from NVS, integrated from CAN wheel speed. */
    esp_err_t trip_result = trip_odometer_start();
    if (trip_result != ESP_OK) {
        ESP_LOGE(TAG, "Trip odometer unavailable: %s", esp_err_to_name(trip_result));
    }
}
