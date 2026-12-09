#include "boot_summary.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>

#include "ride_history.h"

LV_FONT_DECLARE(lv_font_dinish_bold_28);
LV_FONT_DECLARE(lv_font_dinish_bold_88);
LV_FONT_DECLARE(lv_font_dinish_semibold_14);
LV_FONT_DECLARE(lv_font_dinish_semibold_20);
LV_FONT_DECLARE(lv_font_dinish_semibold_40);
LV_FONT_DECLARE(lv_font_jp_weekday_16);

#define C_BG       0x080E15
#define C_PANEL    0x15212D
#define C_TEXT     0xF4F6F8
#define C_MUTED    0xAAB5C1
#define C_LINE     0x40505F
#define C_ORANGE   0xF58212
#define C_BAR_OFF  0x263441
#define C_SPEED    0x5BC0EB    /* SPEED panel, as on the history screen */
#define C_LEAN     0xA6D96A    /* LEAN panel, as on the history screen */
#define C_SUNDAY   0xFF5A5F
#define C_SATURDAY 0x4D8DFF

#define DEG "\xC2\xB0"         /* degree sign, as in history_view.c */

#define SHOW_TICKS 50          /* 50 x 100 ms = 5 s on screen */

#define PANEL_W 364
#define PANEL_H 138

static lv_obj_t *s_back;
static lv_obj_t *s_bar;
static lv_timer_t *s_timer;
static int s_ticks;
static bool s_done;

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
    /* Let taps reach the screen (dismiss), wherever they land. */
    lv_obj_add_flag(label, LV_OBJ_FLAG_EVENT_BUBBLE);
    return label;
}

static lv_obj_t *make_panel(lv_obj_t *parent, int x, int y)
{
    lv_obj_t *panel = lv_obj_create(parent);
    lv_obj_remove_style_all(panel);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(panel, x, y);
    lv_obj_set_size(panel, PANEL_W, PANEL_H);
    lv_obj_set_style_bg_color(panel, lv_color_hex(C_PANEL), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(panel, 10, LV_PART_MAIN);
    lv_obj_add_flag(panel, LV_OBJ_FLAG_EVENT_BUBBLE);
    return panel;
}

static void dismiss(void)
{
    if (s_done) {
        return;
    }
    s_done = true;
    if (s_timer != NULL) {
        lv_timer_delete(s_timer);
        s_timer = NULL;
    }
    if (s_back != NULL) {
        lv_screen_load(s_back);
    }
}

static void clicked_event(lv_event_t *e)
{
    (void)e;
    dismiss();
}

static void tick_timer(lv_timer_t *timer)
{
    (void)timer;
    s_ticks++;
    if (s_bar != NULL) {
        lv_bar_set_value(s_bar, s_ticks, LV_ANIM_OFF);
    }
    if (s_ticks >= SHOW_TICKS) {
        dismiss();
    }
}

/* Weekday of a yyyymmdd date, 0 = Sunday (Sakamoto's method, as in
   history_view.c); -1 for 0. */
static int weekday_of(uint32_t date)
{
    static const int offset[12] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    int y = (int)(date / 10000);
    const int m = (int)((date / 100) % 100);
    const int d = (int)(date % 100);
    if (date == 0 || m < 1 || m > 12) {
        return -1;
    }
    if (m < 3) {
        y--;
    }
    return (y + y / 4 - y / 100 + y / 400 + offset[m - 1] + d) % 7;
}

/* "(日)" for a yyyymmdd date; "" for 0. */
static const char *weekday_kanji(uint32_t date)
{
    static const char *const names[7] = {"(日)", "(月)", "(火)", "(水)",
                                         "(木)", "(金)", "(土)"};
    const int w = weekday_of(date);
    return w < 0 ? "" : names[w];
}

static uint32_t weekday_color(uint32_t date)
{
    const int w = weekday_of(date);
    if (w == 0) {
        return C_SUNDAY;
    }
    if (w == 6) {
        return C_SATURDAY;
    }
    return C_MUTED;
}

lv_obj_t *boot_summary_show(lv_obj_t *back_screen)
{
    ride_day_t day;
    if (ride_history_get(0, &day, 1) < 1) {
        return NULL;   /* no stored day yet: first boot */
    }
    s_back = back_screen;
    s_done = false;
    s_ticks = 0;

    lv_obj_t *screen = lv_obj_create(NULL);
    lv_obj_remove_style_all(screen);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(screen, lv_color_hex(C_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_add_event_cb(screen, clicked_event, LV_EVENT_CLICKED, NULL);

    char buf[48];

    /* Header: title, date and weekday, then a rule. */
    make_text(screen, "LAST RIDE", 28, 24, 300, 36,
              &lv_font_dinish_bold_28, C_TEXT, LV_TEXT_ALIGN_LEFT);
    snprintf(buf, sizeof(buf), "%04" PRIu32 "/%02" PRIu32 "/%02" PRIu32,
             day.date / 10000, (day.date / 100) % 100, day.date % 100);
    make_text(screen, buf, 472, 24, 300, 36,
              &lv_font_dinish_bold_28, C_TEXT, LV_TEXT_ALIGN_RIGHT);
    make_text(screen, weekday_kanji(day.date), 472, 62, 300, 20,
              &lv_font_jp_weekday_16, weekday_color(day.date),
              LV_TEXT_ALIGN_RIGHT);
    lv_obj_t *rule = lv_obj_create(screen);
    lv_obj_remove_style_all(rule);
    lv_obj_set_pos(rule, 28, 100);
    lv_obj_set_size(rule, 744, 1);
    lv_obj_set_style_bg_color(rule, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(rule, LV_OPA_COVER, LV_PART_MAIN);

    /* DISTANCE (top left). */
    lv_obj_t *panel = make_panel(screen, 28, 118);
    make_text(panel, "DISTANCE", 22, 14, 200, 26,
              &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);
    snprintf(buf, sizeof(buf), "%" PRIu32 ".%" PRIu32,
             day.meters / 1000, (day.meters % 1000) / 100);
    lv_obj_t *value = make_text(panel, buf, 22, 44, 240, 100,
                                &lv_font_dinish_bold_88, C_TEXT,
                                LV_TEXT_ALIGN_LEFT);
    lv_obj_set_width(value, LV_SIZE_CONTENT);
    lv_obj_update_layout(panel);
    lv_obj_t *unit = make_text(panel, "km", 0, 0, 60, 26,
                               &lv_font_dinish_semibold_20, C_MUTED,
                               LV_TEXT_ALIGN_LEFT);
    lv_obj_align_to(unit, value, LV_ALIGN_OUT_RIGHT_MID, 10, 22);

    /* RIDE TIME (top right). */
    panel = make_panel(screen, 408, 118);
    make_text(panel, "RIDE TIME", 22, 14, 200, 26,
              &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);
    const uint32_t hours = day.ride_s / 3600;
    const uint32_t minutes = (day.ride_s / 60) % 60;
    if (hours > 0) {
        snprintf(buf, sizeof(buf), "%" PRIu32 "h %" PRIu32 "m", hours,
                 minutes);
    } else {
        snprintf(buf, sizeof(buf), "%" PRIu32 "m", minutes);
    }
    make_text(panel, buf, 22, 44, 320, 100,
              &lv_font_dinish_bold_88, C_TEXT, LV_TEXT_ALIGN_LEFT);

    /* MAX SPEED (bottom left), with the >= 50 km/h average beside it. */
    panel = make_panel(screen, 28, 272);
    make_text(panel, "MAX SPEED", 22, 14, 200, 26,
              &lv_font_dinish_semibold_20, C_SPEED, LV_TEXT_ALIGN_LEFT);
    if (day.max_kmh > 0.0f) {
        snprintf(buf, sizeof(buf), "%d", (int)(day.max_kmh + 0.5f));
        value = make_text(panel, buf, 22, 44, 160, 100,
                          &lv_font_dinish_bold_88, C_TEXT,
                          LV_TEXT_ALIGN_LEFT);
        lv_obj_set_width(value, LV_SIZE_CONTENT);
        lv_obj_update_layout(panel);
        unit = make_text(panel, "km/h", 0, 0, 70, 26,
                         &lv_font_dinish_semibold_20, C_MUTED,
                         LV_TEXT_ALIGN_LEFT);
        lv_obj_align_to(unit, value, LV_ALIGN_OUT_RIGHT_MID, 10, 22);
        /* Average speed only while at >= 50 km/h; "--" under a minute
           of it (same rule as the history screen). */
        if (day.fast_s >= 60) {
            snprintf(buf, sizeof(buf), "AVG %" PRIu32,
                     (uint32_t)((day.fast_m * 3.6) / day.fast_s + 0.5));
        } else {
            snprintf(buf, sizeof(buf), "AVG --");
        }
        lv_obj_t *avg = make_text(panel, buf, 0, 0, 110, 26,
                                  &lv_font_dinish_semibold_20, C_MUTED,
                                  LV_TEXT_ALIGN_LEFT);
        lv_obj_align_to(avg, unit, LV_ALIGN_OUT_RIGHT_MID, 16, 0);
    } else {
        make_text(panel, "--", 22, 44, 160, 100,
                  &lv_font_dinish_bold_88, C_TEXT, LV_TEXT_ALIGN_LEFT);
    }

    /* MAX LEAN (bottom right), largest per side. */
    panel = make_panel(screen, 408, 272);
    make_text(panel, "MAX LEAN", 22, 14, 200, 26,
              &lv_font_dinish_semibold_20, C_LEAN, LV_TEXT_ALIGN_LEFT);
    if (day.peak_left > 0.0f) {
        snprintf(buf, sizeof(buf), "L %d" DEG, (int)(day.peak_left + 0.5f));
    } else {
        snprintf(buf, sizeof(buf), "L --");
    }
    make_text(panel, buf, 22, 58, 160, 48,
              &lv_font_dinish_semibold_40, C_TEXT, LV_TEXT_ALIGN_LEFT);
    if (day.peak_right > 0.0f) {
        snprintf(buf, sizeof(buf), "R %d" DEG, (int)(day.peak_right + 0.5f));
    } else {
        snprintf(buf, sizeof(buf), "R --");
    }
    make_text(panel, buf, 182, 58, 160, 48,
              &lv_font_dinish_semibold_40, C_TEXT, LV_TEXT_ALIGN_RIGHT);

    /* Countdown bar and hint. */
    s_bar = lv_bar_create(screen);
    lv_obj_set_pos(s_bar, 28, 428);
    lv_obj_set_size(s_bar, 744, 8);
    lv_bar_set_range(s_bar, 0, SHOW_TICKS);
    lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(C_BAR_OFF), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(s_bar, 4, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(C_ORANGE),
                              LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_bar, 4, LV_PART_INDICATOR);
    lv_obj_add_flag(s_bar, LV_OBJ_FLAG_EVENT_BUBBLE);
    make_text(screen, "TAP TO SKIP", 300, 448, 200, 18,
              &lv_font_dinish_semibold_14, C_MUTED, LV_TEXT_ALIGN_CENTER);

    lv_screen_load(screen);
    s_timer = lv_timer_create(tick_timer, 100, NULL);
    return screen;
}
