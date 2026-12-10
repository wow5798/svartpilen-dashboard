#include "settings_view.h"

#include <stdbool.h>
#include <stdint.h>

#include "ble_gopro.h"

LV_FONT_DECLARE(lv_font_dinish_bold_28);
LV_FONT_DECLARE(lv_font_dinish_semibold_14);
LV_FONT_DECLARE(lv_font_dinish_semibold_16);
LV_FONT_DECLARE(lv_font_dinish_semibold_20);
LV_FONT_DECLARE(lv_font_dinish_semibold_28);

#define C_BG     0x080E15
#define C_PANEL  0x15212D
#define C_TEXT   0xF4F6F8
#define C_MUTED  0xAAB5C1
#define C_LINE   0x40505F
#define C_ORANGE 0xF58212
#define C_YELLOW 0xF2C313
#define C_GREEN  0x16C75B
#define C_RED    0xF04444
#define C_REC    0xC00A0A   /* GoPro recording badge, as on the dashboard */
#define C_LINKED 0x0A7A32   /* GoPro connected badge: deeper green */

static lv_obj_t *s_back;
static void (*s_screenshot)(void);
static bool s_gestured;   /* this touch was a swipe: buttons ignore it */

static lv_obj_t *s_status;
static lv_obj_t *s_note;
static lv_obj_t *s_mode_btn[GOPRO_MODE_COUNT];
static lv_obj_t *s_mode_title[GOPRO_MODE_COUNT];
static lv_obj_t *s_confirm;
static lv_obj_t *s_forget;           /* green border while connected */

static const char *const MODE_TITLE[GOPRO_MODE_COUNT] = {
    "30 FPS - HDR",
    "60 FPS - HDR",
    "120 FPS - STD",
    "240 FPS - STD",
};
static const char *const MODE_SPEC[GOPRO_MODE_COUNT] = {
    "5.3K - 16:9 - SUPERVIEW - AUTOBOOST",
    "4K - 16:9 - SUPERVIEW / WIDE - AUTOBOOST",
    "4K - 16:9 - SUPERVIEW / WIDE - AUTOBOOST",
    "1080 - 16:9 - SUPERVIEW / WIDE - AUTOBOOST",
};

static lv_obj_t *make_text(lv_obj_t *parent, const char *text, int x, int y,
                           int w, int h, const lv_font_t *font,
                           uint32_t color, lv_text_align_t align)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_pos(label, x, y);
    lv_obj_set_size(label, w, h);
    lv_obj_set_style_text_font(label, font, LV_PART_MAIN);
    lv_obj_set_style_text_color(label, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_text_align(label, align, LV_PART_MAIN);
    return label;
}

/* ---- GoPro state / mode highlight ---- */

static void refresh_modes(void)
{
    const int sel = ble_gopro_mode();
    for (int i = 0; i < GOPRO_MODE_COUNT; i++) {
        const bool on = i == sel;
        lv_obj_set_style_border_color(s_mode_btn[i],
                                      lv_color_hex(on ? C_ORANGE : C_LINE),
                                      LV_PART_MAIN);
        lv_obj_set_style_border_width(s_mode_btn[i], on ? 2 : 1, LV_PART_MAIN);
        lv_obj_set_style_text_color(s_mode_title[i],
                                    lv_color_hex(on ? C_ORANGE : C_TEXT),
                                    LV_PART_MAIN);
    }
}

static void refresh(void)
{
    const ble_gopro_state_t st = ble_gopro_state();
    /* Same badge as the dashboard header: dim when not connected, white
       on green when connected, white on red while recording. */
    uint32_t bg = C_PANEL;
    uint32_t color = C_LINE;
    if (st == GOPRO_CONNECTED) {
        bg = C_LINKED;
        color = C_TEXT;
    } else if (st == GOPRO_RECORDING) {
        bg = C_REC;
        color = C_TEXT;
    }
    lv_obj_set_style_bg_color(s_status, lv_color_hex(bg), LV_PART_MAIN);
    lv_obj_set_style_text_color(s_status, lv_color_hex(color), LV_PART_MAIN);
    lv_label_set_text(s_note, st == GOPRO_RECORDING
                                  ? "RECORDING: A NEW MODE RESTARTS THE RECORDING"
                              : st == GOPRO_CONNECTED
                                  ? "STOPPED: A NEW MODE STARTS RECORDING"
                                  : "THE MODE APPLIES BEFORE RECORDING STARTS");
    /* FORGET GOPRO: green border while a camera is connected. */
    const bool linked = st == GOPRO_CONNECTED || st == GOPRO_RECORDING;
    lv_obj_set_style_border_color(s_forget, lv_color_hex(linked ? C_GREEN : C_LINE),
                                  LV_PART_MAIN);
    lv_obj_set_style_border_width(s_forget, linked ? 2 : 1, LV_PART_MAIN);
    refresh_modes();
}

static void update_timer(lv_timer_t *timer)
{
    (void)timer;
    refresh();
}

static void screen_loaded_event(lv_event_t *event)
{
    (void)event;
    refresh();
}

/* ---- forget-camera confirm ---- */

static void close_confirm(void)
{
    lv_obj_add_flag(s_confirm, LV_OBJ_FLAG_HIDDEN);
}

static void forget_click_event(lv_event_t *event)
{
    (void)event;
    if (s_gestured) {
        return;
    }
    close_confirm();
    ble_gopro_forget();
    refresh();
}

static void cancel_click_event(lv_event_t *event)
{
    (void)event;
    if (s_gestured) {
        return;
    }
    close_confirm();
}

static void make_confirm_button(lv_obj_t *parent, const char *text, int x,
                                uint32_t color, lv_event_cb_t cb)
{
    lv_obj_t *button = lv_obj_create(parent);
    lv_obj_remove_style_all(button);
    lv_obj_set_pos(button, x, 100);
    lv_obj_set_size(button, 180, 56);
    lv_obj_set_style_bg_color(button, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(button, 8, LV_PART_MAIN);
    lv_obj_remove_flag(button, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(button, cb, LV_EVENT_CLICKED, NULL);
    make_text(button, text, 0, 14, 180, 30, &lv_font_dinish_semibold_28,
              C_TEXT, LV_TEXT_ALIGN_CENTER);
}

/* Modal: a dim layer that swallows touches, with the question and two
   buttons (same shape as the history screen's confirm). */
static void create_confirm(lv_obj_t *screen)
{
    s_confirm = lv_obj_create(screen);
    lv_obj_remove_style_all(s_confirm);
    lv_obj_set_pos(s_confirm, 0, 0);
    lv_obj_set_size(s_confirm, 800, 480);
    lv_obj_set_style_bg_color(s_confirm, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_confirm, LV_OPA_60, LV_PART_MAIN);
    lv_obj_add_flag(s_confirm, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_confirm, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_confirm, LV_OBJ_FLAG_GESTURE_BUBBLE);

    lv_obj_t *box = lv_obj_create(s_confirm);
    lv_obj_remove_style_all(box);
    lv_obj_set_pos(box, 180, 150);
    lv_obj_set_size(box, 440, 190);
    lv_obj_set_style_bg_color(box, lv_color_hex(C_PANEL), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(box, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_set_style_border_width(box, 2, LV_PART_MAIN);
    lv_obj_set_style_radius(box, 12, LV_PART_MAIN);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);

    make_text(box, "FORGET THIS GOPRO?", 0, 26, 440, 34,
              &lv_font_dinish_semibold_28, C_TEXT, LV_TEXT_ALIGN_CENTER);
    make_text(box, "THE BOND IS DELETED TOO", 0, 64, 440, 20,
              &lv_font_dinish_semibold_14, C_MUTED, LV_TEXT_ALIGN_CENTER);
    make_confirm_button(box, "FORGET", 30, C_RED, forget_click_event);
    make_confirm_button(box, "CANCEL", 230, C_LINE, cancel_click_event);
    lv_obj_add_flag(s_confirm, LV_OBJ_FLAG_HIDDEN);
}

static void forget_button_event(lv_event_t *event)
{
    (void)event;
    if (s_gestured) {
        return;
    }
    lv_obj_remove_flag(s_confirm, LV_OBJ_FLAG_HIDDEN);
}

/* ---- buttons ---- */

static lv_obj_t *make_button(lv_obj_t *parent, int x, int y, int w, int h,
                             lv_event_cb_t cb, void *user_data)
{
    lv_obj_t *button = lv_obj_create(parent);
    lv_obj_remove_style_all(button);
    lv_obj_set_pos(button, x, y);
    lv_obj_set_size(button, w, h);
    lv_obj_set_style_bg_color(button, lv_color_hex(C_PANEL), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(button, 10, LV_PART_MAIN);
    lv_obj_set_style_border_color(button, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_set_style_border_width(button, 1, LV_PART_MAIN);
    lv_obj_remove_flag(button, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(button, cb, LV_EVENT_CLICKED, user_data);
    return button;
}

static void mode_click_event(lv_event_t *event)
{
    if (s_gestured) {
        return;
    }
    ble_gopro_set_mode((int)(intptr_t)lv_event_get_user_data(event));
    refresh();
}

/* ---- gestures ---- */

static void gesture_event(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_GESTURE) {
        return;
    }
    s_gestured = true;
    const lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_active());
    if (dir == LV_DIR_RIGHT && s_back != NULL) {
        lv_screen_load(s_back);
    } else if (dir == LV_DIR_BOTTOM && s_screenshot != NULL) {
        s_screenshot();
    }
}

static void pressed_event(lv_event_t *event)
{
    (void)event;
    s_gestured = false;
}

lv_obj_t *settings_view_create(lv_obj_t *back_screen, void (*screenshot)(void))
{
    s_back = back_screen;
    s_screenshot = screenshot;
    lv_obj_t *screen = lv_obj_create(NULL);
    lv_obj_remove_style_all(screen);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(screen, lv_color_hex(C_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_add_event_cb(screen, gesture_event, LV_EVENT_GESTURE, NULL);
    lv_obj_add_event_cb(screen, pressed_event, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(screen, screen_loaded_event, LV_EVENT_SCREEN_LOADED, NULL);

    make_text(screen, "SETTINGS", 28, 24, 300, 36, &lv_font_dinish_bold_28,
              C_TEXT, LV_TEXT_ALIGN_LEFT);
    /* GoPro badge, as on the dashboard (104 x 28, centred on the title's
       caps at y=36; 20 px caps start 1 px below the label top). */
    s_status = make_text(screen, "GOPRO", 668, 22, 104, 28,
                         &lv_font_dinish_semibold_20, C_LINE,
                         LV_TEXT_ALIGN_CENTER);
    lv_obj_set_style_bg_opa(s_status, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_status, lv_color_hex(C_PANEL), LV_PART_MAIN);
    lv_obj_set_style_radius(s_status, 14, LV_PART_MAIN);
    lv_obj_set_style_pad_top(s_status, 5, LV_PART_MAIN);

    /* GoPro camera: forget the remembered one. */
    make_text(screen, "GOPRO CAMERA", 28, 80, 300, 26,
              &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);
    lv_obj_t *forget = make_button(screen, 28, 112, 364, 76, forget_button_event, NULL);
    s_forget = forget;
    make_text(forget, "FORGET GOPRO", 20, 13, 324, 26,
              &lv_font_dinish_semibold_20, C_TEXT, LV_TEXT_ALIGN_LEFT);
    make_text(forget, "DELETE THE REMEMBERED CAMERA", 20, 45, 324, 20,
              &lv_font_dinish_semibold_14, C_MUTED, LV_TEXT_ALIGN_LEFT);
    make_text(screen,
              "DELETES THE CAMERA ADDRESS AND\n"
              "BOND. THE NEXT GOPRO FOUND\n"
              "PAIRS AS A NEW CAMERA.",
              416, 118, 356, 66, &lv_font_dinish_semibold_14, C_MUTED,
              LV_TEXT_ALIGN_LEFT);

    /* Recording mode: applied before each recording starts. */
    make_text(screen, "RECORDING MODE", 28, 216, 300, 26,
              &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);
    for (int i = 0; i < GOPRO_MODE_COUNT; i++) {
        const int x = 28 + (i % 2) * 380;
        const int y = 248 + (i / 2) * 104;
        s_mode_btn[i] = make_button(screen, x, y, 364, 92, mode_click_event,
                                    (void *)(intptr_t)i);
        s_mode_title[i] = make_text(s_mode_btn[i], MODE_TITLE[i], 20, 15, 324, 26,
                                    &lv_font_dinish_semibold_20, C_TEXT,
                                    LV_TEXT_ALIGN_LEFT);
        make_text(s_mode_btn[i], MODE_SPEC[i], 20, 52, 324, 20,
                  &lv_font_dinish_semibold_14, C_MUTED, LV_TEXT_ALIGN_LEFT);
    }
    s_note = make_text(screen, "", 28, 448, 744, 20,
                       &lv_font_dinish_semibold_14, C_MUTED,
                       LV_TEXT_ALIGN_LEFT);

    create_confirm(screen);
    lv_timer_create(update_timer, 500, NULL);
    refresh();
    return screen;
}
