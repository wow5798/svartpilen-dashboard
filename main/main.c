#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "ble_ams.h"
#include "ble_ancs.h"
#include "ble_time.h"
#include "boot_summary.h"
#include "ble_gopro.h"
#include "can_bus.h"
#include "di_button.h"
#include "fuel_gauge.h"
#include "fw_update.h"
#include "history_view.h"
#include "imu_lean.h"
#include "lean_view.h"
#include "sys_diag.h"
#include "ride_history.h"
#include "settings_view.h"
#include "sd_card.h"
#include "trip_odometer.h"
#include "esp_lv_adapter.h"
#include "lvgl.h"
#include "waveshare_rgb_lcd_port.h"

LV_FONT_DECLARE(lv_font_dinish_bold_88);
LV_FONT_DECLARE(lv_font_dinish_bold_96);
/* BIZ UDGothic Bold 24 px: ASCII, Latin-1, JIS X 0208 symbols/kana and
   level 1 + 2 kanji (song title). */
LV_FONT_DECLARE(lv_font_jp_title_28);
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
#define C_LINE        0x40505F
#define C_ORANGE      0xF58212
#define C_GREEN       0x16C75B
#define C_YELLOW      0xF2C313
#define C_RED         0xF04444
#define C_REC         0xC00A0A   /* GoPro recording badge: deeper red */
#define C_LINKED      0x0A7A32   /* GoPro connected badge: deeper green */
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
#define COOLANT_TIMEOUT_MS 2000U  /* 0x540 D0 == 0x02 */
#define THROTTLE_TIMEOUT_MS 300U  /* 0x120 D2 */

#define THROTTLE_RAW_MAX   255U
/* Bottom row: THROTTLE panel 458 px, TODAY DISTANCE panel 318 px, 8 px gap.
   Inner content keeps 20 px left/right margins. */
#define THROTTLE_PANEL_W   458

/* SPEED / GEAR values (lv_font_dinish_bold_112: line height 81, baseline 2
   from the bottom). Label top 57 puts the baseline at y=136 in the panel. */
#define DASH_SHIFT_Y       18     /* body below the header, see create_dashboard */
#define BIG_VALUE_H        81
#define BIG_VALUE_Y        (136 - (BIG_VALUE_H - 2))
#define TRIP_PANEL_X       (8 + THROTTLE_PANEL_W + 8)
#define TRIP_PANEL_W       318
#define THROTTLE_BAR_W     (THROTTLE_PANEL_W - 40)

/* Footer labels: height = font line height (15 px) so the text bottom sits
   8 px above the bottom of the 480 px screen, matching the header top margin. */

static lv_obj_t *clock_value;
static lv_obj_t *notice_value;
static lv_obj_t *notice_phone_icon;   /* smartphone outline: calls */
static lv_obj_t *notice_line_icon;    /* green square + bubble: LINE */
static lv_obj_t *notice_phone_parts[3];
static void create_notice_icons(lv_obj_t *screen, int y);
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

/* Screens: dashboard, ride history (swipe left), lean angle (swipe right). */
static lv_obj_t *dash_screen;
static lv_obj_t *history_screen;
static lv_obj_t *lean_screen;
static lv_obj_t *settings_screen;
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
    make_label(screen, "RPM", RPM_BAR_X + RPM_BAR_W - 80, 124, 80, 20,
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

/* Screenshot (swipe down on any screen) and firmware
   update notices, on the top layer so they are not in the picture. */
static lv_obj_t *notice_toast;
static uint32_t notice_toast_until_ms;
static lv_obj_t *update_overlay;
static lv_obj_t *update_label;
static lv_obj_t *pair_overlay;
static lv_obj_t *pair_code;

static void show_toast(const char *text)
{
    lv_label_set_text(notice_toast, text);
    lv_obj_set_hidden(notice_toast, false);
    notice_toast_until_ms = esp_log_timestamp() + 1500;
}

static void take_screenshot(void)
{
    if (!sd_card_mounted()) {
        show_toast("NO SD CARD");
        return;
    }
    const int w = EXAMPLE_LCD_H_RES;
    const int h = EXAMPLE_LCD_V_RES;
    const uint32_t stride = lv_draw_buf_width_to_stride(w, LV_COLOR_FORMAT_RGB565);
    const uint32_t size = stride * h;
    uint16_t *px = heap_caps_aligned_alloc(16, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (px == NULL) {
        show_toast("SCREENSHOT: NO MEMORY");
        return;
    }
    lv_draw_buf_t buf;
    if (lv_draw_buf_init(&buf, w, h, LV_COLOR_FORMAT_RGB565, stride, px, size) != LV_RESULT_OK ||
        lv_snapshot_take_to_draw_buf(lv_screen_active(), LV_COLOR_FORMAT_RGB565, &buf) !=
            LV_RESULT_OK ||
        !sd_card_save_screenshot(px, w, h)) {
        heap_caps_free(px);
        show_toast("SCREENSHOT FAILED");
        return;
    }
    show_toast("SAVING SCREENSHOT...");
}

static void create_notices(void)
{
    notice_toast = lv_label_create(lv_layer_top());
    lv_obj_set_style_text_font(notice_toast, &lv_font_dinish_semibold_20, LV_PART_MAIN);
    lv_obj_set_style_text_color(notice_toast, lv_color_hex(C_TEXT), LV_PART_MAIN);
    lv_obj_set_style_bg_color(notice_toast, lv_color_hex(0x15212D), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(notice_toast, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(notice_toast, lv_color_hex(C_ORANGE), LV_PART_MAIN);
    lv_obj_set_style_border_width(notice_toast, 2, LV_PART_MAIN);
    lv_obj_set_style_radius(notice_toast, 10, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(notice_toast, 20, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(notice_toast, 10, LV_PART_MAIN);
    lv_obj_align(notice_toast, LV_ALIGN_BOTTOM_MID, 0, -24);
    lv_obj_set_hidden(notice_toast, true);

    update_overlay = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(update_overlay);
    lv_obj_set_size(update_overlay, EXAMPLE_LCD_H_RES, EXAMPLE_LCD_V_RES);
    lv_obj_set_style_bg_color(update_overlay, lv_color_hex(0x080E15), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(update_overlay, LV_OPA_COVER, LV_PART_MAIN);
    update_label = lv_label_create(update_overlay);
    lv_obj_set_style_text_font(update_label, &lv_font_dinish_semibold_40, LV_PART_MAIN);
    lv_obj_set_style_text_color(update_label, lv_color_hex(C_ORANGE), LV_PART_MAIN);
    lv_obj_set_style_text_align(update_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_center(update_label);
    lv_obj_set_hidden(update_overlay, true);

    /* BLE pairing: the code to type on the iPhone. */
    pair_overlay = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(pair_overlay);
    lv_obj_set_size(pair_overlay, EXAMPLE_LCD_H_RES, EXAMPLE_LCD_V_RES);
    lv_obj_set_style_bg_color(pair_overlay, lv_color_hex(0x080E15), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(pair_overlay, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_t *title = lv_label_create(pair_overlay);
    lv_label_set_text(title, "BLUETOOTH PAIRING");
    lv_obj_set_style_text_font(title, &lv_font_dinish_semibold_28, LV_PART_MAIN);
    lv_obj_set_style_text_color(title, lv_color_hex(C_TEXT), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 90);
    pair_code = lv_label_create(pair_overlay);
    lv_obj_set_style_text_font(pair_code, &lv_font_dinish_bold_112, LV_PART_MAIN);
    lv_obj_set_style_text_color(pair_code, lv_color_hex(C_ORANGE), LV_PART_MAIN);
    lv_obj_align(pair_code, LV_ALIGN_CENTER, 0, 0);
    lv_obj_t *hint = lv_label_create(pair_overlay);
    lv_label_set_text(hint, "ENTER THIS CODE ON THE IPHONE");
    lv_obj_set_style_text_font(hint, &lv_font_dinish_semibold_20, LV_PART_MAIN);
    lv_obj_set_style_text_color(hint, lv_color_hex(C_MUTED), LV_PART_MAIN);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -90);
    lv_obj_set_hidden(pair_overlay, true);
}

/* Toast timeout, screenshot result, firmware update progress. */
static void toast_ui_update(lv_timer_t *timer)
{
    (void)timer;
    const int shot = sd_card_take_screenshot_result();
    if (shot > 0) {
        char text[40];
        snprintf(text, sizeof(text), "SAVED SS%05d.JPG", shot);
        show_toast(text);
    } else if (shot < 0) {
        show_toast("SCREENSHOT FAILED");
    }
    if (!lv_obj_has_flag(notice_toast, LV_OBJ_FLAG_HIDDEN) &&
        (int32_t)(esp_log_timestamp() - notice_toast_until_ms) >= 0) {
        lv_obj_set_hidden(notice_toast, true);
    }

    static int shown_passkey = -2;
    const int passkey = ble_time_pairing_passkey();
    if (passkey != shown_passkey) {
        shown_passkey = passkey;
        if (passkey >= 0) {
            char code[16];
            snprintf(code, sizeof(code), "%03d %03d", passkey / 1000, passkey % 1000);
            lv_label_set_text(pair_code, code);
            lv_obj_align(pair_code, LV_ALIGN_CENTER, 0, 0);
        }
        lv_obj_set_hidden(pair_overlay, passkey < 0);
    }

    static int shown_progress = -2;
    const int progress = fw_update_progress();
    if (progress != shown_progress) {
        shown_progress = progress;
        if (progress >= 0) {
            char text[64];
            snprintf(text, sizeof(text), "FIRMWARE UPDATE\n%d %%%s", progress,
                     progress >= 100 ? "\nRESTARTING" : "");
            lv_label_set_text(update_label, text);
            lv_obj_center(update_label);
        }
        lv_obj_set_hidden(update_overlay, progress < 0);
    }
}

/* Left swipe on the dashboard (below the header) opens the ride
   history screen, a right swipe the lean-angle screen, a swipe down
   saves a screenshot. Ignored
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
    if (history_screen != NULL && dir == LV_DIR_LEFT) {
        lv_screen_load(history_screen);
    } else if (lean_screen != NULL && dir == LV_DIR_RIGHT) {
        lv_screen_load(lean_screen);
    } else if (dir == LV_DIR_BOTTOM) {
        take_screenshot();
    }
}

/* True while the lean / settings screen is shown (set in the LVGL task,
   read by the DI0 button task). */
static atomic_bool lean_screen_active;
static atomic_bool settings_screen_active;

/* DI0 short press: on the settings (GoPro preset) screen it switches to
   the next preset and records with it (or connects), on the lean screen it resets the peak lean; elsewhere it
   sends "next track". */
static bool di0_short_press(void)
{
    if (atomic_load(&settings_screen_active)) {
        ble_gopro_next_preset();
        return true;
    }
    if (!atomic_load(&lean_screen_active)) {
        return false;
    }
    imu_lean_reset_peaks();
    return true;
}

/* DI1 press: next screen, in the swipe-left order DASH -> HISTORY ->
   SETTINGS -> LEAN -> DASH. Set in the button task, applied in the
   LVGL task (can_ui_update). */
static atomic_bool di1_next_screen;

static void di1_press(void)
{
    atomic_store(&di1_next_screen, true);
}

static void show_next_screen(void)
{
    lv_obj_t *const order[] = { dash_screen, history_screen, settings_screen,
                                lean_screen };
    const int count = (int)(sizeof(order) / sizeof(order[0]));
    lv_obj_t *const active = lv_screen_active();
    lv_obj_t *next = dash_screen;   /* from any other screen (boot summary) */
    for (int i = 0; i < count; i++) {
        if (order[i] != NULL && order[i] == active) {
            for (int k = 1; k < count; k++) {
                if (order[(i + k) % count] != NULL) {
                    next = order[(i + k) % count];
                    break;
                }
            }
            break;
        }
    }
    if (fuel_overlay != NULL) {
        lv_obj_set_hidden(fuel_overlay, true);
    }
    if (next != NULL && next != active) {
        lv_screen_load(next);
    }
}

/* Lean screen calibration buttons: user data = imu_cal_step_t. */
static void lean_cal_event(lv_event_t *event)
{
    const intptr_t action = (intptr_t)lv_event_get_user_data(event);
    if (action == 3) {
        imu_lean_reset_peaks();
    } else {
        imu_lean_calibrate((imu_cal_step_t)action);
    }
}

/* Left swipe on the lean-angle screen returns to the dashboard; a swipe
   down saves a screenshot. */
static void lean_gesture_event(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_GESTURE) {
        return;
    }
    const lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_active());
    if (dir == LV_DIR_LEFT && dash_screen != NULL) {
        lv_screen_load(dash_screen);
    } else if (dir == LV_DIR_BOTTOM) {
        take_screenshot();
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
       x=304..511 (y=15..33); the label and the value start 7 / 8 px
       beside them, their glyphs centred on the segment row. The touch
       target covers the whole cluster; see fuel_touch_event(). */
    make_label(screen, "FUEL", 252, 15, 50, 20,
               &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);
    for (int i = 0; i < FUEL_SEGMENT_COUNT; i++) {
        fuel_segments[i] = make_box(screen, 304 + i * 21, 15, 18, 18,
                                    C_BAR_OFF, 3);
    }
    fuel_value = make_label(screen, "--.-L", 519, 12, 64, 27,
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

    /* Song title (iPhone AMS) below the bottom row (ends at y=403): 30 px
       line at y=436. A fixed music icon (LV_SYMBOL_AUDIO, Montserrat 28,
       x=16..44, one px lower to share the baseline) with a 16 px gap; the
       title (BIZ UD Gothic 28) scrolls inside x=60..652 when too long; the
       remaining time ("-3:21", up to "-1:23:45") is right-aligned at x=784.
       Hidden when nothing is playing. */
    title_icon = make_label(screen, LV_SYMBOL_AUDIO, 16, 437, 28, 30,
                            &lv_font_montserrat_28, C_GREEN, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_hidden(title_icon, true);
    title_value = make_label(screen, "", 60, 436, 592, 30,
                             &lv_font_jp_title_28, C_TEXT, LV_TEXT_ALIGN_LEFT);
    lv_label_set_long_mode(title_value, LV_LABEL_LONG_SCROLL_CIRCULAR);
    title_remaining = make_label(screen, "", 664, 436, 120, 30,
                                 &lv_font_jp_title_28, C_GREEN, LV_TEXT_ALIGN_RIGHT);

    /* iPhone notice (ANCS) centred above the RPM bar (bar top y=94, the
       band below the header is otherwise empty): an incoming call while
       it rings, otherwise the latest LINE message, otherwise the last
       finished call. The JP font renders caller names and message text;
       long text scrolls. */
    notice_value = make_label(screen, "", 100, 59, 600, 30,
                              &lv_font_jp_title_28, C_TEXT, LV_TEXT_ALIGN_CENTER);
    lv_label_set_long_mode(notice_value, LV_LABEL_LONG_SCROLL_CIRCULAR);

    /* Everything between the header and the song title row moves down by
       DASH_SHIFT_Y, using the room the removed footer left: the gap under
       the header grows. Coordinates above are the pre-shift layout. */
    const uint32_t child_count = lv_obj_get_child_count(screen);
    for (uint32_t i = 0; i < child_count; i++) {
        lv_obj_t *child = lv_obj_get_child(screen, (int32_t)i);
        const int32_t y = lv_obj_get_style_y(child, LV_PART_MAIN);
        if (y >= 50 && y < 420) {
            lv_obj_set_y(child, y + DASH_SHIFT_Y);
        }
    }
    /* The call / LINE notice stays nearer the header than the body. */
    lv_obj_set_y(notice_value, 62);
    create_notice_icons(screen, 63);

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

static bool is_fresh(uint32_t now_ms, uint32_t last_rx_ms, uint32_t timeout_ms)
{
    return (uint32_t)(now_ms - last_rx_ms) <= timeout_ms;
}

/* Header badge: the GoPro while CAN is listening (normal), the CAN state
   otherwise (offline / error / bus off). GoPro: dim when not connected,
   white on green when connected, white on red while recording. */
static void apply_can_status(can_bus_state_t state)
{
    if (state == CAN_BUS_LISTENING) {
        const ble_gopro_state_t gopro = ble_gopro_state();
        /* 20 px caps (y+1..y+16) centred on the header line y=24. */
        lv_label_set_text(can_status_label, "GOPRO");
        lv_obj_set_style_text_font(can_status_label, &lv_font_dinish_semibold_20,
                                   LV_PART_MAIN);
        lv_obj_set_y(can_status_label, 15);
        lv_obj_set_style_bg_color(can_status_box,
                                  lv_color_hex(gopro == GOPRO_RECORDING   ? C_REC
                                               : gopro == GOPRO_CONNECTED ? C_LINKED
                                                                          : C_PANEL),
                                  LV_PART_MAIN);
        lv_obj_set_style_text_color(can_status_label,
                                    lv_color_hex(gopro >= GOPRO_CONNECTED ? C_TEXT : C_LINE),
                                    LV_PART_MAIN);
        return;
    }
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
    lv_obj_set_style_text_font(can_status_label, &lv_font_dinish_semibold_14,
                               LV_PART_MAIN);
    lv_obj_set_y(can_status_label, 17);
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

    if (atomic_exchange(&di1_next_screen, false)) {
        show_next_screen();
    }

    const int can_state = atomic_load(&pending_can_state);
    static int applied_gopro = -1;
    const int gopro = (int)ble_gopro_state();
    if (can_state != applied_can_state || gopro != applied_gopro) {
        applied_can_state = can_state;
        applied_gopro = gopro;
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

    /* Lean screen (only while shown): MPU-6050 lean angle. */
    atomic_store(&lean_screen_active,
                 lean_screen != NULL && lv_screen_active() == lean_screen);
    atomic_store(&settings_screen_active,
                 settings_screen != NULL && lv_screen_active() == settings_screen);
    if (atomic_load(&lean_screen_active)) {
        imu_lean_view_t imu;
        imu_lean_get(&imu);
        lean_view_set(imu.valid, imu.lean_deg);
        lean_view_set_peaks(imu.peak_left, imu.peak_right);
        /* Largest corners: copied and redrawn only when one has changed. */
        static uint32_t corner_seq[2];
        static imu_corner_t corner;   /* ~1 KB: not on the stack */
        for (int side = 0; side < 2; side++) {
            const uint32_t seq = imu_lean_get_corner(side, &corner, corner_seq[side]);
            if (seq != corner_seq[side]) {
                corner_seq[side] = seq;
                lean_view_set_corner(side, &corner);
            }
        }
        lean_view_set_status(imu.detected ? imu.message : "IMU NOT FOUND (MPU-6050 @0x68)");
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
    const bool neutral = gear_valid && data.gear_129 == 0;
    if (gear_valid && data.gear_129 <= 6) {
        if (neutral) {
            set_label_text(gear_value, "N");
        } else {
            snprintf(text, sizeof(text), "%u", (unsigned int)data.gear_129);
            set_label_text(gear_value, text);
        }
    } else {
        set_label_text(gear_value, "-");
    }
    /* Neutral in green, like the stock N lamp. */
    static int gear_neutral_shown = -1;
    if ((int)neutral != gear_neutral_shown) {
        gear_neutral_shown = (int)neutral;
        lv_obj_set_style_text_color(gear_value,
                                    lv_color_hex(neutral ? C_GREEN : C_ORANGE),
                                    LV_PART_MAIN);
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
    const bool speed_valid = trip_odometer_speed_kmh(&speed_kmh);
    if (speed_valid) {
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

    if (atomic_load(&lean_screen_active)) {
        lean_view_set_engine(rpm_valid, data.rpm_120, gear_valid, data.gear_129,
                             speed_valid, (float)speed_shown);
    }
}

#define NOTICE_ICON_SIZE 28
#define NOTICE_ICON_GAP  10
#define NOTICE_TEXT_MAX  (600 - NOTICE_ICON_SIZE - NOTICE_ICON_GAP)
#define C_LINE_GREEN     0x06C755

/* Plain box child (no scroll, no click) for the notice icons. */
static lv_obj_t *icon_part(lv_obj_t *parent, int x, int y, int w, int h, int radius)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_radius(obj, radius, LV_PART_MAIN);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    return obj;
}

/* Smartphone (outline, speaker slot, home bar) and LINE-style icon
   (white speech bubble on the LINE green), both 28 x 28, hidden. */
static void create_notice_icons(lv_obj_t *screen, int y)
{
    notice_phone_icon = icon_part(screen, 0, y, NOTICE_ICON_SIZE, NOTICE_ICON_SIZE, 0);
    lv_obj_t *body = icon_part(notice_phone_icon, 6, 0, 16, 28, 4);
    lv_obj_set_style_border_width(body, 2, LV_PART_MAIN);
    notice_phone_parts[0] = body;
    notice_phone_parts[1] = icon_part(notice_phone_icon, 11, 4, 6, 2, 1);
    notice_phone_parts[2] = icon_part(notice_phone_icon, 10, 22, 8, 2, 1);
    lv_obj_set_style_bg_opa(notice_phone_parts[1], LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(notice_phone_parts[2], LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_hidden(notice_phone_icon, true);

    notice_line_icon = icon_part(screen, 0, y, NOTICE_ICON_SIZE, NOTICE_ICON_SIZE, 7);
    lv_obj_set_style_bg_color(notice_line_icon, lv_color_hex(C_LINE_GREEN), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(notice_line_icon, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_t *bubble = icon_part(notice_line_icon, 4, 6, 20, 14, 7);
    lv_obj_t *tail = icon_part(notice_line_icon, 8, 18, 5, 5, 1);
    lv_obj_set_style_bg_color(bubble, lv_color_white(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(bubble, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(tail, lv_color_white(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(tail, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_hidden(notice_line_icon, true);
}

static void set_phone_icon_color(uint32_t color)
{
    lv_obj_set_style_border_color(notice_phone_parts[0], lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_bg_color(notice_phone_parts[1], lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_bg_color(notice_phone_parts[2], lv_color_hex(color), LV_PART_MAIN);
}

/* Notice above the RPM bar (ANCS): an incoming call wins while it rings;
   otherwise the latest LINE message shows until its notification is
   removed on the iPhone (read in LINE or cleared); otherwise a missed
   call ("着信") shows while its notification is on the iPhone.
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

        /* Icon (smartphone for calls, LINE for LINE) left of the text,
           icon + text centred as a group; long text scrolls. */
        lv_obj_set_hidden(notice_phone_icon, mode != 1 && mode != 3);
        lv_obj_set_hidden(notice_line_icon, mode != 2);
        if (mode == 0) {
            lv_obj_set_x(notice_value, 100);
            lv_obj_set_width(notice_value, 600);
        } else {
            if (mode != 2) {
                set_phone_icon_color(color);
            }
            lv_point_t size;
            lv_text_get_size(&size, text, &lv_font_jp_title_28, 0, 0,
                             LV_COORD_MAX, LV_TEXT_FLAG_NONE);
            int32_t text_w = size.x + 2;
            if (text_w > NOTICE_TEXT_MAX) {
                text_w = NOTICE_TEXT_MAX;
            }
            const int32_t x0 = 400 - (NOTICE_ICON_SIZE + NOTICE_ICON_GAP + text_w) / 2;
            lv_obj_set_x(mode == 2 ? notice_line_icon : notice_phone_icon, x0);
            lv_obj_set_x(notice_value, x0 + NOTICE_ICON_SIZE + NOTICE_ICON_GAP);
            lv_obj_set_width(notice_value, text_w);
        }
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

    /* Past days' distance / riding time (own NVS partition); before the
       trip odometer, which records each day as it closes. Started before
       the UI so the boot summary can read the last ride. */
    esp_err_t history_result = ride_history_start();
    if (history_result != ESP_OK) {
        ESP_LOGE(TAG, "Ride history unavailable: %s", esp_err_to_name(history_result));
    }

    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        create_dashboard();
        history_screen = history_view_create(dash_screen, take_screenshot);
        lean_screen = lean_view_create(lean_gesture_event, lean_cal_event);
        settings_screen = settings_view_create(history_screen, take_screenshot);
        history_view_set_forward(settings_screen);
        boot_summary_show(dash_screen);
        lv_timer_create(can_ui_update, 100, NULL);
        lv_timer_create(clock_ui_update, 1000, NULL);
        create_notices();
        lv_timer_create(toast_ui_update, 200, NULL);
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

    /* DI0 push button -> next (short) / previous (long) track over BLE HID;
       the short press is screen-dependent (see di0_short_press). */
    di_button_set_short_hook(di0_short_press);
    di_button_set_di1_hook(di1_press);
    esp_err_t button_result = di_button_start();
    if (button_result != ESP_OK) {
        ESP_LOGE(TAG, "DI0 button unavailable: %s", esp_err_to_name(button_result));
    }

    /* A firmware written from the SD card is kept once it has run a while. */
    fw_update_confirm_later();

    /* microSD: CSV copy of the ride history (RIDES.CSV), if a card is in. */
    esp_err_t sd_result = sd_card_start();
    if (sd_result != ESP_OK) {
        ESP_LOGE(TAG, "SD card task unavailable: %s", esp_err_to_name(sd_result));
    }

    /* Today's distance: restored from NVS, integrated from CAN wheel speed. */
    esp_err_t trip_result = trip_odometer_start();
    if (trip_result != ESP_OK) {
        ESP_LOGE(TAG, "Trip odometer unavailable: %s", esp_err_to_name(trip_result));
    }

    /* Lean angle: MPU-6050 on the external I2C connector (NVS ready). */
    esp_err_t imu_result = imu_lean_start();
    if (imu_result != ESP_OK) {
        ESP_LOGW(TAG, "IMU lean angle unavailable: %s", esp_err_to_name(imu_result));
    }

    /* Virtual fuel gauge: consumption model over CAN RPM/throttle,
       restored from NVS. */
    esp_err_t fuel_result = fuel_gauge_start();
    if (fuel_result != ESP_OK) {
        ESP_LOGE(TAG, "Fuel gauge unavailable: %s",
                 esp_err_to_name(fuel_result));
    }
}
