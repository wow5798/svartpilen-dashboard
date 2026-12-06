#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_app_desc.h"
#include "esp_err.h"
#include "esp_log.h"
#include "ble_ams.h"
#include "ble_ancs.h"
#include "ble_time.h"
#include "can_bus.h"
#include "can_unknown.h"
#include "di_button.h"
#include "fuel_gauge.h"
#include "lean_view.h"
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
#define LEAN_TIMEOUT_MS    500U   /* 0x12B lean/tilt (raw test) */
#define GEAR_TIMEOUT_MS    300U   /* 0x129 */
#define COOLANT_TIMEOUT_MS 2000U  /* 0x540 D0 == 0x02 */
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
static lv_obj_t *notice_value;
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
static lv_obj_t *ride_date;
static lv_obj_t *trip_date;
static lv_obj_t *throttle_bar;
static lv_obj_t *rpm_segments[RPM_SEGMENT_COUNT];

/* Virtual fuel gauge (header cluster + refuel overlay). */
#define FUEL_SEGMENT_COUNT 10
#define FUEL_HOLD_MS       1500U  /* press-and-hold that opens the overlay */
static lv_obj_t *fuel_segments[FUEL_SEGMENT_COUNT];
static lv_obj_t *fuel_value;
static int fuel_lit_count = -1;
static int fuel_color_class = -1;
static int fuel_tenths = -1;
static lv_obj_t *fuel_overlay;
static lv_obj_t *fuel_est_value;
static lv_obj_t *fuel_added_value;
static float fuel_added_shown;
static uint32_t fuel_press_ms;

/* Screens and the unknown-bytes screen (swipe left / right). */
static lv_obj_t *dash_screen;
static lv_obj_t *unknown_screen;
static lv_obj_t *lean_screen;
/* One label per field at a fixed x offset, so the columns align
   exactly despite the proportional font. */
#define UNKNOWN_FIELDS 7
static lv_obj_t *unknown_cells[CAN_UNKNOWN_TRACKED_COUNT][UNKNOWN_FIELDS];
static const int UNKNOWN_COL_OFF[UNKNOWN_FIELDS] = {
    0, 44, 82, 126, 170, 214, 262,
};
static lv_obj_t *unknown_fps_label;
static lv_obj_t *unknown_other_label;
static char unknown_row_cache[CAN_UNKNOWN_TRACKED_COUNT][128];
static int unknown_row_flash[CAN_UNKNOWN_TRACKED_COUNT];
static char unknown_fps_cache[48];
static char unknown_other_cache[512];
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

/* Fuel segments: green above half a tank, yellow above a quarter, red
   below. Recolored only when the lit count or the colour class changes. */
static void set_fuel_display(const fuel_gauge_view_t *fuel)
{
    int lit = 0;
    int color_class = 0;
    uint32_t lit_color = C_GREEN;
    if (fuel->valid && fuel->capacity_l > 0.0f) {
        const float frac = fuel->remaining_l / fuel->capacity_l;
        lit = (int)(frac * FUEL_SEGMENT_COUNT + 0.5f);
        if (lit < 0) {
            lit = 0;
        }
        if (lit > FUEL_SEGMENT_COUNT) {
            lit = FUEL_SEGMENT_COUNT;
        }
        color_class = frac > 0.5f ? 0 : (frac > 0.25f ? 1 : 2);
        lit_color = color_class == 0 ? C_GREEN
                                     : (color_class == 1 ? C_YELLOW : C_RED);
    }
    if (lit != fuel_lit_count || color_class != fuel_color_class) {
        for (int i = 0; i < FUEL_SEGMENT_COUNT; i++) {
            lv_obj_set_style_bg_color(
                fuel_segments[i],
                lv_color_hex(i < lit ? lit_color : C_BAR_OFF), LV_PART_MAIN);
        }
        fuel_lit_count = lit;
        fuel_color_class = color_class;
    }

    const int tenths =
        fuel->valid ? (int)(fuel->remaining_l * 10.0f + 0.5f) : -1;
    if (tenths != fuel_tenths) {
        char text[16];
        if (tenths >= 0) {
            snprintf(text, sizeof(text), "%d.%dL", tenths / 10, tenths % 10);
        } else {
            snprintf(text, sizeof(text), "--.-L");
        }
        lv_label_set_text(fuel_value, text);
        lv_obj_set_style_text_color(
            fuel_value,
            lv_color_hex(fuel->valid && fuel->low ? C_RED : C_TEXT),
            LV_PART_MAIN);
        fuel_tenths = tenths;
    }
}

static void fuel_overlay_refresh(void)
{
    fuel_gauge_view_t fuel;
    fuel_gauge_get(&fuel);
    char text[16];
    snprintf(text, sizeof(text), "%.1f L", (double)fuel.consumed_l);
    lv_label_set_text(fuel_est_value, text);
    snprintf(text, sizeof(text), "%.1f L", (double)fuel_added_shown);
    lv_label_set_text(fuel_added_value, text);
}

enum {
    FUEL_BTN_MINUS = 1,
    FUEL_BTN_PLUS,
    FUEL_BTN_SET,
    FUEL_BTN_CANCEL,
};

static void fuel_overlay_event(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_CLICKED) {
        return;
    }
    switch ((intptr_t)lv_event_get_user_data(event)) {
    case FUEL_BTN_MINUS:
        fuel_added_shown -= 0.1f;
        if (fuel_added_shown < 0.0f) {
            fuel_added_shown = 0.0f;
        }
        fuel_overlay_refresh();
        break;
    case FUEL_BTN_PLUS:
        fuel_added_shown += 0.1f;
        if (fuel_added_shown > 15.0f) {
            fuel_added_shown = 15.0f;
        }
        fuel_overlay_refresh();
        break;
    case FUEL_BTN_SET:
        fuel_gauge_reset_full(fuel_added_shown);
        lv_obj_set_hidden(fuel_overlay, true);
        break;
    case FUEL_BTN_CANCEL:
    default:
        lv_obj_set_hidden(fuel_overlay, true);
        break;
    }
}

static void make_overlay_button(lv_obj_t *parent, int x, int y, int w, int h,
                                uint32_t bg, const char *text,
                                const lv_font_t *font, uint32_t fg,
                                intptr_t which)
{
    lv_obj_t *btn = make_box(parent, x, y, w, h, bg, 8);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(btn, fuel_overlay_event, LV_EVENT_CLICKED,
                        (void *)which);
    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, font, LV_PART_MAIN);
    lv_obj_set_style_text_color(label, lv_color_hex(fg), LV_PART_MAIN);
    lv_obj_center(label);
}

/* Created last in create_dashboard() so it sits above every panel. */
static void create_fuel_overlay(lv_obj_t *screen)
{
    fuel_overlay = make_box(screen, 190, 92, 420, 296, C_PANEL, 12);
    make_label(fuel_overlay, "REFUEL", 20, 14, 200, 36,
               &lv_font_dinish_semibold_28, C_TEXT, LV_TEXT_ALIGN_LEFT);
    make_label(fuel_overlay, "EST USED", 20, 64, 120, 22,
               &lv_font_dinish_semibold_16, C_MUTED, LV_TEXT_ALIGN_LEFT);
    fuel_est_value = make_label(fuel_overlay, "0.0 L", 250, 58, 150, 30,
                                &lv_font_dinish_semibold_28, C_TEXT,
                                LV_TEXT_ALIGN_RIGHT);
    make_label(fuel_overlay, "ADDED AT PUMP", 20, 106, 220, 22,
               &lv_font_dinish_semibold_16, C_MUTED, LV_TEXT_ALIGN_LEFT);
    fuel_added_value = make_label(fuel_overlay, "0.0 L", 110, 130, 200, 52,
                                  &lv_font_dinish_semibold_40, C_TEXT,
                                  LV_TEXT_ALIGN_CENTER);
    make_overlay_button(fuel_overlay, 20, 134, 64, 48, C_PANEL_ALT, "-",
                        &lv_font_dinish_semibold_28, C_TEXT, FUEL_BTN_MINUS);
    make_overlay_button(fuel_overlay, 336, 134, 64, 48, C_PANEL_ALT, "+",
                        &lv_font_dinish_semibold_28, C_TEXT, FUEL_BTN_PLUS);
    make_label(fuel_overlay, "SET FULL also learns from ADDED", 20, 196,
               380, 20, &lv_font_dinish_semibold_14, C_MUTED,
               LV_TEXT_ALIGN_CENTER);
    make_overlay_button(fuel_overlay, 20, 228, 184, 52, C_GREEN, "SET FULL",
                        &lv_font_dinish_semibold_20, C_BG, FUEL_BTN_SET);
    make_overlay_button(fuel_overlay, 216, 228, 184, 52, C_PANEL_ALT,
                        "CANCEL", &lv_font_dinish_semibold_20, C_TEXT,
                        FUEL_BTN_CANCEL);
    lv_obj_set_hidden(fuel_overlay, true);
}

/* A plain tap does nothing; only a hold of FUEL_HOLD_MS or longer opens
   the refuel overlay, so it cannot trigger by accident while riding. */
static void fuel_touch_event(lv_event_t *event)
{
    const lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_PRESSED) {
        fuel_press_ms = esp_log_timestamp();
    } else if (code == LV_EVENT_RELEASED &&
               (uint32_t)(esp_log_timestamp() - fuel_press_ms) >=
                   FUEL_HOLD_MS) {
        fuel_gauge_view_t fuel;
        fuel_gauge_get(&fuel);
        fuel_added_shown =
            (float)((int)(fuel.consumed_l * 10.0f + 0.5f)) / 10.0f;
        fuel_overlay_refresh();
        lv_obj_move_foreground(fuel_overlay);
        lv_obj_set_hidden(fuel_overlay, false);
    }
}

/* Left swipe on the dashboard (below the header) opens the
   unknown-bytes screen, a right swipe the lean-angle screen. Ignored
   while the refuel overlay is open. */
static void dash_gesture_event(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_GESTURE) {
        return;
    }
    if (!lv_obj_has_flag(fuel_overlay, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }
    const lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_active());
    if (unknown_screen != NULL && dir == LV_DIR_LEFT) {
        lv_screen_load(unknown_screen);
    } else if (lean_screen != NULL && dir == LV_DIR_RIGHT) {
        lv_screen_load(lean_screen);
    }
}

/* Left swipe on the lean-angle screen returns to the dashboard. */
static void lean_gesture_event(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_GESTURE) {
        return;
    }
    if (lv_indev_get_gesture_dir(lv_indev_active()) == LV_DIR_LEFT &&
        dash_screen != NULL) {
        lv_screen_load(dash_screen);
    }
}

static void create_dashboard(void)
{
    lv_obj_t *screen = lv_obj_create(NULL);
    dash_screen = screen;
    lv_obj_remove_style_all(screen);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(screen, lv_color_hex(C_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_scrollbar_mode(screen, LV_SCROLLBAR_MODE_OFF);

    /* Header: every item's glyphs / box are centred on y=24 (28 px font:
       caps at y+2..y+22; 20 px: y+1..y+16; 14 px: y+2..y+11). */
    make_label(screen, "SVARTPILEN", 16, 12, 190, 30,
               &lv_font_dinish_semibold_28, C_TEXT, LV_TEXT_ALIGN_LEFT);
    make_label(screen, "701", 180, 12, 70, 30,
               &lv_font_dinish_semibold_28, C_ORANGE, LV_TEXT_ALIGN_LEFT);
    /* Clock: "--:--" until the first BLE CTS sync from the iPhone. */
    clock_value = make_label(screen, "--:--", 584, 12, 78, 30,
               &lv_font_dinish_semibold_28, C_TEXT, LV_TEXT_ALIGN_RIGHT);
    can_status_box = make_box(screen, 680, 10, 104, 28, 0x087B43, 14);
    can_status_label = make_label(screen, "CAN OFFLINE", 684, 17, 96, 20,
                                  &lv_font_dinish_semibold_14, C_TEXT, LV_TEXT_ALIGN_CENTER);

    /* FUEL (virtual gauge): fills the header gap between the "701" logo
       (ends at x=250) and the clock (starts at x=584). Segments span
       x=304..511 (y=15..33); the label and the value start 7 / 10 px
       beside them, their glyphs centred on the segment row. The touch
       target covers the whole cluster; see fuel_touch_event(). */
    make_label(screen, "FUEL", 252, 15, 50, 20,
               &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);
    for (int i = 0; i < FUEL_SEGMENT_COUNT; i++) {
        fuel_segments[i] = make_box(screen, 304 + i * 21, 15, 18, 18,
                                    C_BAR_OFF, 3);
    }
    fuel_value = make_label(screen, "--.-L", 521, 12, 55, 27,
                            &lv_font_dinish_semibold_28, C_TEXT,
                            LV_TEXT_ALIGN_LEFT);
    lv_obj_t *fuel_touch = lv_obj_create(screen);
    lv_obj_remove_style_all(fuel_touch);
    lv_obj_set_pos(fuel_touch, 246, 2);
    lv_obj_set_size(fuel_touch, 330, 44);
    lv_obj_add_flag(fuel_touch, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(fuel_touch, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(fuel_touch, fuel_touch_event, LV_EVENT_ALL, NULL);

    /* RPM strip */
    make_label(screen, "ENGINE RPM", 16, 60, 220, 26,
               &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);
    /* 20 px, baseline y=86 (8 px above the bar). */
    rpm_value = make_label(screen, "---- RPM", 600, 70, 184, 20,
                            &lv_font_dinish_semibold_20, C_ORANGE, LV_TEXT_ALIGN_RIGHT);
    create_rpm_scale(screen);

    /* Main row */
    lv_obj_t *speed_panel = make_box(screen, 8, 151, 362, 160, C_PANEL, 12);
    make_label(speed_panel, "SPEED", 20, 12, 150, 24,
               &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);
    /* "km/h" (45 px wide) ends 20 px before the panel's right edge (x=342),
       matching the 20 px left margin of the title. The 112 px value
       (baseline y=136, same as "km/h") is centred on the panel (x=181), so
       the widest 3 digits (172 px) span x=95..267, 30 px before "km/h". */
    speed_value = make_label(speed_panel, "--", 20, BIG_VALUE_Y, 322, BIG_VALUE_H,
                             &lv_font_dinish_bold_112, C_TEXT, LV_TEXT_ALIGN_CENTER);
    make_label(speed_panel, "km/h", 297, 120, 50, 26,
               &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);

    lv_obj_t *gear_panel = make_box(screen, 378, 151, 188, 160, C_PANEL, 12);
    make_label(gear_panel, "GEAR", 12, 12, 164, 24,
               &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_CENTER);
    gear_value = make_label(gear_panel, "4", 12, BIG_VALUE_Y, 164, BIG_VALUE_H,
                            &lv_font_dinish_bold_112, C_ORANGE, LV_TEXT_ALIGN_CENTER);

    lv_obj_t *right_panel = make_box(screen, 574, 151, 218, 160, C_PANEL, 12);
    make_label(right_panel, "COOLANT", 16, 16, 110, 22,
               &lv_font_dinish_semibold_16, C_MUTED, LV_TEXT_ALIGN_LEFT);
    /* Right-aligned 12 px before "°C" (x=170). */
    coolant_value = make_label(right_panel, "--", 54, 22, 104, 52,
                               &lv_font_dinish_semibold_40, C_TEXT, LV_TEXT_ALIGN_RIGHT);
    make_label(right_panel, "°C", 170, 39, 38, 24,
               &lv_font_dinish_semibold_16, C_TEXT, LV_TEXT_ALIGN_LEFT);
    make_separator(right_panel, 16, 78, 186, 1);
    make_label(right_panel, "RIDE TIME", 16, 94, 100, 22,
               &lv_font_dinish_semibold_16, C_MUTED, LV_TEXT_ALIGN_LEFT);
    ride_value = make_label(right_panel, "--", 54, 102, 148, 52,
                               &lv_font_dinish_semibold_40, C_TEXT, LV_TEXT_ALIGN_RIGHT);
    /* Date (M/D) under the RIDE TIME name: the day the counters belong
       to. Filled by clock_ui_update while the iPhone time is synced. */
    ride_date = make_label(right_panel, "", 16, 116, 90, 30,
                           &lv_font_dinish_semibold_28, C_TEXT, LV_TEXT_ALIGN_LEFT);

    /* Bottom row */
    lv_obj_t *throttle_panel = make_box(screen, 8, 321, THROTTLE_PANEL_W, 82, C_PANEL, 12);
    make_label(throttle_panel, "THROTTLE", 20, 12, 180, 24,
               &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);
    /* Same 20 px font as the RPM value; baseline y=48, 6 px above the bar. */
    throttle_value = make_label(throttle_panel, "---/255", THROTTLE_PANEL_W - 20 - 138, 32, 138, 20,
                                &lv_font_dinish_semibold_20, C_TEXT, LV_TEXT_ALIGN_RIGHT);
    make_box(throttle_panel, 20, 54, THROTTLE_BAR_W, 14, C_BAR_OFF, 5);
    throttle_bar = make_box(throttle_panel, 20, 54, 1, 14, C_ORANGE, 5);

    lv_obj_t *trip_panel = make_box(screen, TRIP_PANEL_X, 321, TRIP_PANEL_W, 82,
                                    C_PANEL, 12);
    make_label(trip_panel, "DISTANCE", 20, 12, 100, 24,
               &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);
    /* Date (M/D) under the DISTANCE name, same as under RIDE TIME. */
    trip_date = make_label(trip_panel, "", 20, 36, 90, 30,
                           &lv_font_dinish_semibold_28, C_TEXT, LV_TEXT_ALIGN_LEFT);
    /* "km" (26 px wide) ends 20 px before the panel's right edge, matching
       the 20 px left margin of the title; the value is right-aligned 12 px
       before "km". */
    trip_value = make_label(trip_panel, "--", TRIP_PANEL_W - 20 - 26 - 12 - 178, 22,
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

    /* iPhone notice (ANCS) centred above the RPM bar (bar top y=94, the
       band below the header is otherwise empty): an incoming call while
       it rings, otherwise the latest LINE message, otherwise the last
       finished call. The JP font renders caller names and message text;
       long text scrolls. */
    notice_value = make_label(screen, "", 100, 58, 600, 27,
                              &lv_font_jp_title_24, C_TEXT, LV_TEXT_ALIGN_CENTER);
    lv_label_set_long_mode(notice_value, LV_LABEL_LONG_SCROLL_CIRCULAR);

    /* Gesture catcher: covers everything below the header (the header
       keeps the fuel cluster's own touch target). Created before the
       overlay so the overlay stays on top. */
    lv_obj_t *catcher = lv_obj_create(screen);
    lv_obj_remove_style_all(catcher);
    lv_obj_set_pos(catcher, 0, 48);
    lv_obj_set_size(catcher, 800, 432);
    lv_obj_add_flag(catcher, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(catcher, LV_OBJ_FLAG_SCROLLABLE);
    /* Children bubble gestures to the parent by default; keep the
       swipe on the catcher so its callback receives it. */
    lv_obj_remove_flag(catcher, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(catcher, dash_gesture_event, LV_EVENT_GESTURE, NULL);

    /* Refuel overlay last, so it renders above all panels. */
    create_fuel_overlay(screen);

    lv_screen_load(screen);
}

static void unknown_reset_event(lv_event_t *event)
{
    if (lv_event_get_code(event) == LV_EVENT_CLICKED) {
        can_unknown_reset();
    }
}

/* Right swipe returns to the dashboard. */
static void unknown_gesture_event(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_GESTURE) {
        return;
    }
    if (lv_indev_get_gesture_dir(lv_indev_active()) == LV_DIR_RIGHT &&
        dash_screen != NULL) {
        lv_screen_load(dash_screen);
    }
}

static void create_unknown_screen(void)
{
    lv_obj_t *screen = lv_obj_create(NULL);
    unknown_screen = screen;
    lv_obj_remove_style_all(screen);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(screen, lv_color_hex(C_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_scrollbar_mode(screen, LV_SCROLLBAR_MODE_OFF);

    make_label(screen, "UNKNOWN BYTES", 16, 8, 300, 26,
               &lv_font_dinish_semibold_20, C_TEXT, LV_TEXT_ALIGN_LEFT);
    unknown_fps_label = make_label(screen, "", 400, 12, 262, 20,
                                   &lv_font_dinish_semibold_16, C_MUTED,
                                   LV_TEXT_ALIGN_RIGHT);
    lv_obj_t *reset_btn = make_box(screen, 678, 6, 106, 28, C_PANEL_ALT, 8);
    lv_obj_add_flag(reset_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(reset_btn, unknown_reset_event, LV_EVENT_CLICKED,
                        NULL);
    lv_obj_t *reset_label = lv_label_create(reset_btn);
    lv_label_set_text(reset_label, "RESET");
    lv_obj_set_style_text_font(reset_label, &lv_font_dinish_semibold_16,
                               LV_PART_MAIN);
    lv_obj_set_style_text_color(reset_label, lv_color_hex(C_TEXT),
                                LV_PART_MAIN);
    lv_obj_center(reset_label);

    /* Two columns of 21 rows, one label per field at fixed offsets:
       the headers and the values line up exactly. */
    static const char *const headers[UNKNOWN_FIELDS] = {
        "ID", "D", "CUR", "MIN", "MAX", "RNG", "CHG",
    };
    static const int widths[UNKNOWN_FIELDS] = {
        40, 34, 40, 40, 40, 40, 120,
    };
    for (int col = 0; col < 2; col++) {
        for (int f = 0; f < UNKNOWN_FIELDS; f++) {
            make_label(screen, headers[f],
                       16 + col * 392 + UNKNOWN_COL_OFF[f], 35, widths[f],
                       19, &lv_font_dinish_semibold_16, C_MUTED,
                       LV_TEXT_ALIGN_LEFT);
        }
    }
    for (int i = 0; i < CAN_UNKNOWN_TRACKED_COUNT; i++) {
        const int col = i / 21;
        const int row = i % 21;
        for (int f = 0; f < UNKNOWN_FIELDS; f++) {
            unknown_cells[i][f] =
                make_label(screen, "", 16 + col * 392 + UNKNOWN_COL_OFF[f],
                           54 + row * 19, widths[f], 19,
                           &lv_font_dinish_semibold_16, C_TEXT,
                           LV_TEXT_ALIGN_LEFT);
        }
    }
    /* One line below the grid; scrolls when the ID list is longer. */
    unknown_other_label = make_label(screen, "", 16, 456, 768, 20,
                                     &lv_font_dinish_semibold_16, C_MUTED,
                                     LV_TEXT_ALIGN_LEFT);
    lv_label_set_long_mode(unknown_other_label,
                           LV_LABEL_LONG_SCROLL_CIRCULAR);

    /* Gesture catcher below the header (RESET stays clickable): a right
       swipe returns to the dashboard. */
    lv_obj_t *catcher = lv_obj_create(screen);
    lv_obj_remove_style_all(catcher);
    lv_obj_set_pos(catcher, 0, 36);
    lv_obj_set_size(catcher, 800, 444);
    lv_obj_add_flag(catcher, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(catcher, LV_OBJ_FLAG_SCROLLABLE);
    /* Children bubble gestures to the parent by default; keep the
       swipe on the catcher so its callback receives it. */
    lv_obj_remove_flag(catcher, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(catcher, unknown_gesture_event, LV_EVENT_GESTURE,
                        NULL);
}

/* Runs in the LVGL task. Refreshes the unknown-bytes screen at 5 Hz,
   and only while it is the active screen. A row flashes orange for
   1.5 s after its byte changes, so changes can be spotted at a stop
   without staring at the screen while riding. */
static void unknown_ui_update(lv_timer_t *timer)
{
    (void)timer;
    if (unknown_screen == NULL || lv_screen_active() != unknown_screen) {
        return;
    }

    can_unknown_view_t view;
    can_unknown_get(&view);
    const uint32_t now_ms = esp_log_timestamp();

    char fps_text[48];
    snprintf(fps_text, sizeof(fps_text), "%u FPS  TOTAL %u",
             (unsigned int)view.frames_per_sec,
             (unsigned int)view.total_frames);
    if (strcmp(fps_text, unknown_fps_cache) != 0) {
        strcpy(unknown_fps_cache, fps_text);
        lv_label_set_text(unknown_fps_label, fps_text);
    }

    for (int i = 0; i < CAN_UNKNOWN_TRACKED_COUNT; i++) {
        const can_unknown_byte_t *byte = &view.bytes[i];
        char fields[UNKNOWN_FIELDS][16];
        char row[128];
        snprintf(fields[0], sizeof(fields[0]), "%03X",
                 (unsigned int)byte->id);
        snprintf(fields[1], sizeof(fields[1]), "D%u",
                 (unsigned int)byte->index);
        if (byte->seen) {
            snprintf(fields[2], sizeof(fields[2]), "%02X",
                     (unsigned int)byte->cur);
            snprintf(fields[3], sizeof(fields[3]), "%02X",
                     (unsigned int)byte->min);
            snprintf(fields[4], sizeof(fields[4]), "%02X",
                     (unsigned int)byte->max);
            snprintf(fields[5], sizeof(fields[5]), "%02X",
                     (unsigned int)(byte->max - byte->min));
            snprintf(fields[6], sizeof(fields[6]), "%u",
                     (unsigned int)byte->changes);
        } else {
            for (int f = 2; f < UNKNOWN_FIELDS - 1; f++) {
                strcpy(fields[f], "--");
            }
            strcpy(fields[6], "0");
        }
        /* One combined cache string per row; the labels are only
           rewritten when any field changed. */
        snprintf(row, sizeof(row), "%s %s %s %s %s %s %s", fields[0],
                 fields[1], fields[2], fields[3], fields[4], fields[5],
                 fields[6]);
        if (strcmp(row, unknown_row_cache[i]) != 0) {
            strcpy(unknown_row_cache[i], row);
            for (int f = 0; f < UNKNOWN_FIELDS; f++) {
                lv_label_set_text(unknown_cells[i][f], fields[f]);
            }
        }
        const bool flash = byte->seen && byte->changes > 0 &&
                           (uint32_t)(now_ms - byte->last_change_ms) <=
                               1500U;
        const int want = flash ? 1 : 0;
        if (want != unknown_row_flash[i]) {
            unknown_row_flash[i] = want;
            for (int f = 0; f < UNKNOWN_FIELDS; f++) {
                lv_obj_set_style_text_color(
                    unknown_cells[i][f],
                    lv_color_hex(flash ? C_ORANGE : C_TEXT), LV_PART_MAIN);
            }
        }
    }

    char other[512];
    int pos = snprintf(other, sizeof(other), "OTHER IDS: ");
    if (view.other_count == 0) {
        pos += snprintf(other + pos, sizeof(other) - (size_t)pos, "-");
    }
    for (int i = 0; i < view.other_count && pos > 0 &&
                    (size_t)pos < sizeof(other); i++) {
        pos += snprintf(other + pos, sizeof(other) - (size_t)pos,
                        "%03X(%u) ", (unsigned int)view.other_ids[i].id,
                        (unsigned int)view.other_ids[i].count);
    }
    if (strcmp(other, unknown_other_cache) != 0) {
        strcpy(unknown_other_cache, other);
        lv_label_set_text(unknown_other_label, other);
    }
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

/* Label/bar setters that skip unchanged values: lv_label_set_text and
   lv_obj_set_width invalidate even when nothing changes, and redrawing the
   big values every 100 ms adds PSRAM load that can shift the RGB image. */
static void set_label_text(lv_obj_t *label, const char *text)
{
    if (strcmp(lv_label_get_text(label), text) != 0) {
        lv_label_set_text(label, text);
    }
}

static void set_throttle_bar_width(int32_t width)
{
    static int32_t shown_width = -1;
    if (width != shown_width) {
        shown_width = width;
        lv_obj_set_width(throttle_bar, width);
    }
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

    /* Lean screen (only while shown): raw 0x12B lean/tilt, unconfirmed. */
    if (lean_screen != NULL && lv_screen_active() == lean_screen) {
        const bool lean_fresh = data.seen_12b &&
            is_fresh(now_ms, data.last_rx_12b_ms, LEAN_TIMEOUT_MS);
        lean_view_set_raw(lean_fresh, data.lean_raw, data.tilt_raw);
    }

    char text[24];

    /* RPM: 0x120 D0-D1 only. */
    if (rpm_valid) {
        snprintf(text, sizeof(text), "%u RPM", (unsigned int)data.rpm_120);
    } else {
        snprintf(text, sizeof(text), "---- RPM");
    }
    set_label_text(rpm_value, text);
    set_rpm_bar(rpm_valid, data.rpm_120);

    /* GEAR: 0x129 D0 upper nibble only. Valid values: 0 = N, 1..6.
       Any other value is shown as "-". */
    if (gear_valid && data.gear_129 <= 6) {
        if (data.gear_129 == 0) {
            set_label_text(gear_value, "N");
        } else {
            snprintf(text, sizeof(text), "%u", (unsigned int)data.gear_129);
            set_label_text(gear_value, text);
        }
    } else {
        set_label_text(gear_value, "-");
    }

    /* COOLANT: 0x540 (D0 == 0x02) D6-D7 in 0.1 degC, shown rounded. */
    if (coolant_valid) {
        snprintf(text, sizeof(text), "%u",
                 (unsigned int)((data.coolant_raw + 5U) / 10U));
        set_label_text(coolant_value, text);
    } else {
        set_label_text(coolant_value, "--");
    }

    /* THROTTLE: 0x120 D2 raw value 0-255, no scaling. */
    if (throttle_valid) {
        snprintf(text, sizeof(text), "%u/255", (unsigned int)data.throttle_raw);
        set_label_text(throttle_value, text);
        int32_t width = (int32_t)((data.throttle_raw * THROTTLE_BAR_W) /
                                  THROTTLE_RAW_MAX);
        set_throttle_bar_width(width < 1 ? 1 : width);
    } else {
        set_label_text(throttle_value, "---/255");
        set_throttle_bar_width(1);
    }

    /* DISTANCE: today's distance. "--" while the wheel speed scale is not
       calibrated, because nothing is being integrated. */
    trip_odometer_view_t trip;
    trip_odometer_get(&trip);
    if (trip.calibrated) {
        snprintf(text, sizeof(text), "%.1f", trip.km);
        set_label_text(trip_value, text);
    } else {
        set_label_text(trip_value, "--");
    }

    /* RIDE TIME: today's engine-running time as H:MM. */
    snprintf(text, sizeof(text), "%u:%02u",
             (unsigned int)(trip.ride_s / 3600U),
             (unsigned int)((trip.ride_s / 60U) % 60U));
    set_label_text(ride_value, text);

    /* FUEL: virtual gauge in the header. "--.-L" while the module is
       not running. */
    fuel_gauge_view_t fuel;
    fuel_gauge_get(&fuel);
    set_fuel_display(&fuel);

    /* SPEED: 0x12B wheel speed (trip_odometer), smoothed because the raw
       value jitters by about +/-20 % with engine pulses. "--" without fresh
       0x12B frames. */
    static double speed_shown = 0.0;
    double speed_kmh = 0.0;
    if (trip_odometer_speed_kmh(&speed_kmh)) {
        speed_shown += (speed_kmh - speed_shown) * 0.3;
        if (speed_kmh == 0.0 && speed_shown < 0.5) {
            speed_shown = 0.0;
        }
        snprintf(text, sizeof(text), "%u", (unsigned int)(speed_shown + 0.5));
        set_label_text(speed_value, text);
    } else {
        speed_shown = 0.0;
        set_label_text(speed_value, "--");
    }
}

/* Notice above the RPM bar (ANCS): an incoming call wins while it rings;
   otherwise the latest LINE message shows until its notification is
   removed on the iPhone (read in LINE or cleared); otherwise the last
   finished call stays ("着信") until a newer notice takes
   the slot.
   Runs in the LVGL task, called from clock_ui_update. */
static void notice_ui_update(void)
{
    static int shown_mode = -1;       /* 0 none, 1 call, 2 LINE, 3 last call */
    static char shown_text[224];

    char text[sizeof(shown_text)];
    int mode = 0;
    char name[80];
    char alt[80];
    if (ble_ancs_call_active(name, sizeof(name))) {
        if (name[0] != '\0') {
            snprintf(text, sizeof(text), "着信中: %s", name);
        } else {
            snprintf(text, sizeof(text), "着信中");
        }
        mode = 1;
    } else {
        char line[192];
        const uint32_t seq = ble_ancs_get_line(line, sizeof(line), NULL);
        if (seq != 0 && line[0] != '\0') {
            snprintf(text, sizeof(text), "%s", line);
            mode = 2;
        } else if (ble_ancs_get_last_call(name, sizeof(name),
                                          alt, sizeof(alt)) != 0) {
            if (name[0] != '\0') {
                snprintf(text, sizeof(text), "着信: %s", name);
            } else if (alt[0] != '\0') {
                snprintf(text, sizeof(text), "着信あり: %s", alt);
            } else {
                snprintf(text, sizeof(text), "着信");
            }
            mode = 3;
        } else {
            text[0] = '\0';
        }
    }
    if (mode != shown_mode || strcmp(text, shown_text) != 0) {
        shown_mode = mode;
        snprintf(shown_text, sizeof(shown_text), "%s", text);
        lv_label_set_text(notice_value, text);
        const uint32_t color = mode == 1 ? C_YELLOW : mode == 2 ? C_GREEN
                               : mode == 3 ? C_RED : C_TEXT;
        lv_obj_set_style_text_color(notice_value, lv_color_hex(color),
                                    LV_PART_MAIN);
    }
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

    /* Notice above the RPM bar: incoming call / LINE message (ANCS). */
    notice_ui_update();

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

    /* Date under RIDE TIME / DISTANCE (the day those counters belong
       to), shown only while the iPhone time (BLE CTS) is synced. */
    static char shown_date[8] = "";
    char date_text[8] = "";
    if (ble_time_is_synced()) {
        const time_t now_d = time(NULL);
        struct tm tm_d;
        localtime_r(&now_d, &tm_d);
        /* uint8_t casts bound the output ("255/255" fits 8 bytes) for
           -Wformat-truncation; real values are 1..12 and 1..31. */
        snprintf(date_text, sizeof(date_text), "%u/%u",
                 (unsigned int)(uint8_t)(tm_d.tm_mon + 1),
                 (unsigned int)(uint8_t)tm_d.tm_mday);
    }
    if (strcmp(date_text, shown_date) != 0) {
        snprintf(shown_date, sizeof(shown_date), "%s", date_text);
        lv_label_set_text(ride_date, date_text);
        lv_label_set_text(trip_date, date_text);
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
        create_unknown_screen();
        lean_screen = lean_view_create(lean_gesture_event);
        lv_timer_create(can_ui_update, 100, NULL);
        lv_timer_create(clock_ui_update, 1000, NULL);
        lv_timer_create(unknown_ui_update, 200, NULL);
        esp_lv_adapter_unlock();
    }

    ESP_LOGI(TAG, "Svartpilen dashboard UI started with live CAN data bindings");

    /* Unknown-byte tracker: registers the CAN frame observer, so it
       starts before CAN to see every frame. */
    esp_err_t unknown_result = can_unknown_start();
    if (unknown_result != ESP_OK) {
        ESP_LOGE(TAG, "Unknown-byte tracker unavailable: %s",
                 esp_err_to_name(unknown_result));
    }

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

    /* Virtual fuel gauge: consumption model over CAN RPM/throttle,
       restored from NVS. */
    esp_err_t fuel_result = fuel_gauge_start();
    if (fuel_result != ESP_OK) {
        ESP_LOGE(TAG, "Fuel gauge unavailable: %s",
                 esp_err_to_name(fuel_result));
    }
}
