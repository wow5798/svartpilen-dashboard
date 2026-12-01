#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "esp_err.h"
#include "esp_log.h"
#include "can_bus.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "lvgl.h"
#include "waveshare_rgb_lcd_port.h"

LV_FONT_DECLARE(lv_font_dinish_bold_88);
LV_FONT_DECLARE(lv_font_dinish_bold_96);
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
#define C_BAR_OFF     0x263441

#define LCD_W 800
#define LCD_H 480

static lv_obj_t *can_status_label;
static lv_obj_t *can_status_box;
static lv_obj_t *speed_value;
static lv_obj_t *gear_value;
static lv_obj_t *coolant_value;
static lv_obj_t *voltage_value;
static lv_obj_t *throttle_value;
static lv_obj_t *trip_value;
static lv_obj_t *throttle_bar;
static lv_obj_t *rpm_segments[18];
static lv_obj_t *rpm_value;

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

static void create_rpm_scale(lv_obj_t *screen)
{
    const int count = 18;
    const int x0 = 16;
    const int y = 94;
    const int gap = 3;
    const int segment_w = 41;
    const int segment_h = 14;
    const int active_count = 0;

    for (int i = 0; i < count; i++) {
        rpm_segments[i] = make_box(screen,
                                   x0 + i * (segment_w + gap), y,
                                   segment_w, segment_h,
                                   i < active_count ? rpm_color(i) : C_BAR_OFF,
                                   4);
    }

    const int tick_x[] = {18, 284, 550, 782};
    for (int i = 0; i < 4; i++) {
        make_box(screen, tick_x[i], 115, 2, 8, C_TEXT, 0);
    }

    make_label(screen, "0", 15, 124, 70, 20,
               &lv_font_dinish_semibold_14, C_MUTED, LV_TEXT_ALIGN_LEFT);
    make_label(screen, "4,000", 235, 124, 100, 20,
               &lv_font_dinish_semibold_14, C_MUTED, LV_TEXT_ALIGN_CENTER);
    make_label(screen, "8,000", 500, 124, 100, 20,
               &lv_font_dinish_semibold_14, C_MUTED, LV_TEXT_ALIGN_CENTER);
    make_label(screen, "MAX", 726, 124, 62, 20,
               &lv_font_dinish_semibold_14, C_MUTED, LV_TEXT_ALIGN_RIGHT);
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
    make_label(screen, "20:58", 584, 13, 78, 30,
               &lv_font_dinish_semibold_28, C_TEXT, LV_TEXT_ALIGN_RIGHT);
    can_status_box = make_box(screen, 680, 9, 104, 29, 0x087B43, 15);
    can_status_label = make_label(screen, "CAN OFFLINE", 684, 18, 96, 20,
                                  &lv_font_dinish_semibold_14, C_TEXT, LV_TEXT_ALIGN_CENTER);
    make_separator(screen, 16, 50, 768, 1);

    /* RPM strip */
    make_label(screen, "ENGINE RPM", 16, 60, 220, 26,
               &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);
    rpm_value = make_label(screen, "---- RPM", 600, 62, 184, 24,
                            &lv_font_dinish_semibold_16, C_ORANGE, LV_TEXT_ALIGN_RIGHT);
    create_rpm_scale(screen);

    /* Main row */
    lv_obj_t *speed_panel = make_box(screen, 8, 151, 322, 160, C_PANEL, 12);
    make_label(speed_panel, "SPEED", 20, 12, 150, 24,
               &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);
    speed_value = make_label(speed_panel, "--", 12, 52, 270, 124,
                             &lv_font_dinish_bold_96, C_TEXT, LV_TEXT_ALIGN_CENTER);
    make_label(speed_panel, "km/h", 222, 120, 84, 26,
               &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);

    lv_obj_t *gear_panel = make_box(screen, 338, 151, 188, 160, C_PANEL, 12);
    make_label(gear_panel, "GEAR", 12, 12, 164, 24,
               &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_CENTER);
    gear_value = make_label(gear_panel, "4", 12, 55, 164, 132,
                            &lv_font_dinish_bold_96, C_ORANGE, LV_TEXT_ALIGN_CENTER);

    lv_obj_t *right_panel = make_box(screen, 534, 151, 258, 160, C_PANEL, 12);
    make_label(right_panel, "COOLANT", 16, 16, 110, 22,
               &lv_font_dinish_semibold_16, C_MUTED, LV_TEXT_ALIGN_LEFT);
    coolant_value = make_label(right_panel, "--", 102, 22, 104, 52,
                               &lv_font_dinish_semibold_40, C_TEXT, LV_TEXT_ALIGN_RIGHT);
    make_label(right_panel, "°C", 210, 39, 38, 24,
               &lv_font_dinish_semibold_16, C_TEXT, LV_TEXT_ALIGN_LEFT);
    make_separator(right_panel, 16, 78, 226, 1);
    make_label(right_panel, "VOLTAGE", 16, 94, 100, 22,
               &lv_font_dinish_semibold_16, C_MUTED, LV_TEXT_ALIGN_LEFT);
    voltage_value = make_label(right_panel, "--", 94, 102, 116, 52,
                               &lv_font_dinish_semibold_40, C_TEXT, LV_TEXT_ALIGN_RIGHT);
    make_label(right_panel, "V", 218, 120, 24, 22,
               &lv_font_dinish_semibold_16, C_TEXT, LV_TEXT_ALIGN_LEFT);

    /* Bottom row */
    lv_obj_t *throttle_panel = make_box(screen, 8, 321, 398, 82, C_PANEL, 12);
    make_label(throttle_panel, "THROTTLE RAW", 20, 12, 180, 24,
               &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);
    throttle_value = make_label(throttle_panel, "---/255", 240, 8, 138, 36,
                                &lv_font_dinish_semibold_28, C_TEXT, LV_TEXT_ALIGN_RIGHT);
    make_box(throttle_panel, 20, 54, 358, 14, C_BAR_OFF, 5);
    throttle_bar = make_box(throttle_panel, 20, 54, 1, 14, C_ORANGE, 5);

    lv_obj_t *trip_panel = make_box(screen, 414, 321, 378, 82, C_PANEL, 12);
    make_label(trip_panel, "TRIP", 20, 12, 100, 24,
               &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);
    make_label(trip_panel, "DISTANCE", 20, 43, 112, 22,
               &lv_font_dinish_semibold_14, C_MUTED, LV_TEXT_ALIGN_LEFT);
    trip_value = make_label(trip_panel, "--", 122, 22, 178, 62,
                            &lv_font_dinish_semibold_40, C_TEXT, LV_TEXT_ALIGN_RIGHT);
    make_label(trip_panel, "km", 306, 37, 54, 26,
               &lv_font_dinish_semibold_20, C_TEXT, LV_TEXT_ALIGN_LEFT);

    /* Footer */
    make_separator(screen, 16, 418, 768, 1);
    make_label(screen, "HUSQVARNA / 701", 16, 430, 280, 26,
               &lv_font_dinish_semibold_16, C_MUTED, LV_TEXT_ALIGN_LEFT);
    make_label(screen, "RACING MODE", 590, 430, 194, 26,
               &lv_font_dinish_semibold_16, C_ORANGE, LV_TEXT_ALIGN_RIGHT);
}

static bool is_fresh(uint32_t now_ms, uint32_t last_rx_ms, uint32_t timeout_ms)
{
    return (uint32_t)(now_ms - last_rx_ms) <= timeout_ms;
}

static void can_ui_update(lv_timer_t *timer)
{
    (void)timer;

    can_bus_snapshot_t data;
    if (!can_bus_get_snapshot(&data)) {
        return;
    }

    const uint32_t now_ms = esp_log_timestamp();
    const bool rpm_540_valid = data.seen_540 &&
        is_fresh(now_ms, data.last_rx_540_ms, 500);
    const bool rpm_120_valid = data.seen_120 &&
        is_fresh(now_ms, data.last_rx_120_ms, 300);
    const bool coolant_valid = rpm_540_valid;
    const bool throttle_valid = data.seen_120 &&
        is_fresh(now_ms, data.last_rx_120_ms, 300);
    const bool gear_129_valid = data.seen_129 &&
        is_fresh(now_ms, data.last_rx_129_ms, 300);

    uint16_t rpm = 0;
    bool rpm_valid = false;
    if (rpm_540_valid) {
        rpm = data.rpm_540;
        rpm_valid = true;
    } else if (rpm_120_valid) {
        rpm = data.rpm_120;
        rpm_valid = true;
    }

    char text[24];
    if (rpm_valid) {
        snprintf(text, sizeof(text), "%u RPM", (unsigned int)rpm);
    } else {
        snprintf(text, sizeof(text), "---- RPM");
    }
    lv_label_set_text(rpm_value, text);

    /* The datasheet does not specify the RPM bar's full-scale value.
       Keep the numeric RPM authoritative and do not invent a bar scale. */
    for (int i = 0; i < 18; i++) {
        lv_obj_set_style_bg_color(rpm_segments[i], lv_color_hex(C_BAR_OFF), LV_PART_MAIN);
    }

    if (rpm_540_valid && data.gear_540 <= 6) {
        if (data.gear_540 == 0) {
            lv_label_set_text(gear_value, "N");
        } else {
            snprintf(text, sizeof(text), "%u", (unsigned int)data.gear_540);
            lv_label_set_text(gear_value, text);
        }
    } else if (gear_129_valid && data.gear_129 <= 6) {
        if (data.gear_129 == 0) {
            lv_label_set_text(gear_value, "N");
        } else {
            snprintf(text, sizeof(text), "%u", (unsigned int)data.gear_129);
            lv_label_set_text(gear_value, text);
        }
    } else {
        lv_label_set_text(gear_value, "-");
    }

    if (coolant_valid) {
        const float coolant_c = (float)data.coolant_raw / 10.0f;
        snprintf(text, sizeof(text), "%.1f", (double)coolant_c);
        lv_label_set_text(coolant_value, text);
    } else {
        lv_label_set_text(coolant_value, "--");
    }

    if (throttle_valid) {
        snprintf(text, sizeof(text), "%u/255", (unsigned int)data.throttle_raw);
        lv_label_set_text(throttle_value, text);
        const int bar_width = (int)((358U * data.throttle_raw) / 255U);
        lv_obj_set_width(throttle_bar, bar_width > 0 ? bar_width : 1);
    } else {
        lv_label_set_text(throttle_value, "---/255");
        lv_obj_set_width(throttle_bar, 1);
    }

    /* Speed, voltage and trip distance are not supplied by the documented CAN IDs. */
    lv_label_set_text(speed_value, "--");
    lv_label_set_text(voltage_value, "--");
    lv_label_set_text(trip_value, "--");
}

static void can_status_changed(can_bus_state_t state)
{
    if (can_status_label == NULL) {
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

    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        lv_label_set_text(can_status_label, text);
        lv_obj_set_style_bg_color(can_status_box,
                                  lv_color_hex(color), LV_PART_MAIN);
        lv_obj_set_style_text_color(can_status_label,
                                    lv_color_hex(text_color), LV_PART_MAIN);
        esp_lv_adapter_unlock();
    }
}

void app_main(void)
{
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
        esp_lv_adapter_unlock();
    }

    ESP_LOGI(TAG, "Svartpilen dashboard UI started with live CAN data bindings");

    /* CAN starts in Listen Only mode. No frames are transmitted. */
    esp_err_t can_result = can_bus_start(can_status_changed);
    if (can_result != ESP_OK) {
        ESP_LOGE(TAG, "CAN initialization failed; dashboard remains active: %s",
                 esp_err_to_name(can_result));
    }
}
