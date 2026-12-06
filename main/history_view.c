#include "history_view.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "ride_history.h"
#include "trip_odometer.h"

LV_FONT_DECLARE(lv_font_dinish_semibold_16);
LV_FONT_DECLARE(lv_font_dinish_semibold_20);
LV_FONT_DECLARE(lv_font_dinish_semibold_28);

#define C_BG       0x080E15
#define C_PANEL    0x15212D
#define C_TEXT     0xF4F6F8
#define C_MUTED    0xAAB5C1
#define C_LINE     0x40505F
#define C_ORANGE   0xF58212

#define ROWS       11          /* rows per page; page 0 row 0 = today */
#define ROW_Y0     84
#define ROW_H      32
#define COL_DATE_X 24
#define COL_DIST_R 440         /* right edge of the distance column */
#define COL_AVG_R  610         /* right edge of the average-speed column */
#define COL_TIME_R 760         /* right edge of the riding-time column */

typedef struct {
    lv_obj_t *date;
    lv_obj_t *dist;
    lv_obj_t *avg;
    lv_obj_t *time;
} row_t;

static lv_obj_t *s_screen;
static lv_obj_t *s_back;
static row_t s_rows[ROWS];
static lv_obj_t *s_month_label;
static lv_obj_t *s_page_label;
static int s_page;

static lv_obj_t *make_text(lv_obj_t *parent, const char *text, int x, int y,
                           int w, int h, const lv_font_t *font, uint32_t color,
                           lv_text_align_t align)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_pos(label, x, y);
    lv_obj_set_size(label, w, h);
    lv_obj_remove_flag(label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_text_font(label, font, LV_PART_MAIN);
    lv_obj_set_style_text_color(label, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_text_align(label, align, LV_PART_MAIN);
    return label;
}

static void set_text(lv_obj_t *label, const char *text)
{
    if (strcmp(lv_label_get_text(label), text) != 0) {
        lv_label_set_text(label, text);
    }
}

static void format_date(uint32_t date, char *out, size_t size)
{
    snprintf(out, size, "%04" PRIu32 "/%02" PRIu32 "/%02" PRIu32,
             date / 10000, (date / 100) % 100, date % 100);
}

static void format_km(uint32_t meters, char *out, size_t size)
{
    snprintf(out, size, "%" PRIu32 ".%" PRIu32 " km",
             meters / 1000, (meters % 1000) / 100);
}

static void format_time(uint32_t seconds, char *out, size_t size)
{
    snprintf(out, size, "%" PRIu32 ":%02" PRIu32, seconds / 3600, (seconds / 60) % 60);
}

/* Average speed while moving (wheel speed >= 3 km/h): stops and idling
   do not count. "--" below a minute of moving. */
static void format_avg(uint32_t meters, uint32_t seconds, char *out, size_t size)
{
    if (seconds < 60) {
        snprintf(out, size, "--");
        return;
    }
    const uint32_t kmh = (uint32_t)((meters * 3.6) / seconds + 0.5);
    snprintf(out, size, "%" PRIu32 " km/h", kmh);
}

static void refresh(void)
{
    trip_odometer_view_t today;
    trip_odometer_get(&today);

    const int stored = ride_history_count();
    const int total_rows = stored + 1; /* + today */
    const int pages = (total_rows + ROWS - 1) / ROWS;
    if (s_page >= pages) {
        s_page = pages - 1;
    }
    if (s_page < 0) {
        s_page = 0;
    }

    ride_day_t days[ROWS];
    const int first_row = s_page * ROWS;
    /* Row r of the list: 0 = today, r >= 1 = stored day r - 1. */
    const int first_day = first_row == 0 ? 0 : first_row - 1;
    const int want = first_row == 0 ? ROWS - 1 : ROWS;
    const int got = ride_history_get(first_day, days, want);

    char date_text[40];
    char dist_text[32];
    char time_text[24];
    char avg_text[24];
    int d = 0;
    for (int r = 0; r < ROWS; r++) {
        const bool is_today = first_row == 0 && r == 0;
        uint32_t color = C_TEXT;
        if (is_today) {
            if (today.date_known) {
                format_date(today.date, date_text, sizeof(date_text));
                strncat(date_text, "  TODAY", sizeof(date_text) - strlen(date_text) - 1);
            } else {
                snprintf(date_text, sizeof(date_text), "TODAY");
            }
            format_km((uint32_t)(today.km * 1000.0), dist_text, sizeof(dist_text));
            format_time(today.ride_s, time_text, sizeof(time_text));
            format_avg((uint32_t)(today.km * 1000.0), today.move_s, avg_text,
                       sizeof(avg_text));
            color = C_ORANGE;
        } else if (d < got) {
            format_date(days[d].date, date_text, sizeof(date_text));
            format_km(days[d].meters, dist_text, sizeof(dist_text));
            format_time(days[d].ride_s, time_text, sizeof(time_text));
            format_avg(days[d].meters, days[d].move_s, avg_text, sizeof(avg_text));
            d++;
        } else {
            date_text[0] = dist_text[0] = time_text[0] = avg_text[0] = '\0';
        }
        set_text(s_rows[r].date, date_text);
        set_text(s_rows[r].dist, dist_text);
        set_text(s_rows[r].avg, avg_text);
        set_text(s_rows[r].time, time_text);
        lv_obj_set_style_text_color(s_rows[r].date, lv_color_hex(color), LV_PART_MAIN);
    }

    /* This month: stored days + today. */
    char text[128];
    if (today.date_known) {
        uint32_t m = 0;
        uint32_t s = 0;
        uint32_t mv = 0;
        ride_history_month_total(today.date / 100, &m, &s, &mv);
        m += (uint32_t)(today.km * 1000.0);
        s += today.ride_s;
        mv += today.move_s;
        format_km(m, dist_text, sizeof(dist_text));
        format_time(s, time_text, sizeof(time_text));
        format_avg(m, mv, avg_text, sizeof(avg_text));
        snprintf(text, sizeof(text), "%04" PRIu32 "/%02" PRIu32 " TOTAL   %s   AVG %s   %s",
                 today.date / 10000, (today.date / 100) % 100, dist_text, avg_text,
                 time_text);
    } else {
        snprintf(text, sizeof(text), "MONTH TOTAL: WAITING FOR IPHONE TIME");
    }
    set_text(s_month_label, text);

    snprintf(text, sizeof(text), "%d / %d", s_page + 1, pages);
    set_text(s_page_label, text);
}

static void update_timer(lv_timer_t *timer)
{
    (void)timer;
    if (s_screen != NULL && lv_screen_active() == s_screen) {
        refresh();
    }
}

static void gesture_event(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_GESTURE) {
        return;
    }
    const lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_active());
    if (dir == LV_DIR_RIGHT && s_back != NULL) {
        lv_screen_load(s_back);
        return;
    }
    if (dir == LV_DIR_TOP) {          /* swipe up: older days */
        s_page++;
    } else if (dir == LV_DIR_BOTTOM && s_page > 0) {
        s_page--;
    } else {
        return;
    }
    refresh();
}

static void screen_loaded_event(lv_event_t *event)
{
    (void)event;
    s_page = 0;
    refresh();
}

lv_obj_t *history_view_create(lv_obj_t *back_screen)
{
    s_back = back_screen;
    lv_obj_t *screen = lv_obj_create(NULL);
    s_screen = screen;
    lv_obj_remove_style_all(screen);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(screen, lv_color_hex(C_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN);

    make_text(screen, "RIDE HISTORY", 16, 8, 300, 30,
              &lv_font_dinish_semibold_28, C_TEXT, LV_TEXT_ALIGN_LEFT);
    s_page_label = make_text(screen, "", 600, 14, 184, 22,
                             &lv_font_dinish_semibold_16, C_MUTED, LV_TEXT_ALIGN_RIGHT);

    /* Column headers and a rule. */
    make_text(screen, "DATE", COL_DATE_X, 50, 200, 22,
              &lv_font_dinish_semibold_16, C_MUTED, LV_TEXT_ALIGN_LEFT);
    make_text(screen, "DISTANCE", COL_DIST_R - 200, 50, 200, 22,
              &lv_font_dinish_semibold_16, C_MUTED, LV_TEXT_ALIGN_RIGHT);
    make_text(screen, "AVG SPEED", COL_AVG_R - 160, 50, 160, 22,
              &lv_font_dinish_semibold_16, C_MUTED, LV_TEXT_ALIGN_RIGHT);
    make_text(screen, "RIDE TIME", COL_TIME_R - 200, 50, 200, 22,
              &lv_font_dinish_semibold_16, C_MUTED, LV_TEXT_ALIGN_RIGHT);
    lv_obj_t *rule = lv_obj_create(screen);
    lv_obj_remove_style_all(rule);
    lv_obj_set_pos(rule, 16, 76);
    lv_obj_set_size(rule, 768, 2);
    lv_obj_set_style_bg_color(rule, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(rule, LV_OPA_COVER, LV_PART_MAIN);

    for (int r = 0; r < ROWS; r++) {
        const int y = ROW_Y0 + r * ROW_H;
        s_rows[r].date = make_text(screen, "", COL_DATE_X, y, 300, 26,
                                   &lv_font_dinish_semibold_20, C_TEXT, LV_TEXT_ALIGN_LEFT);
        s_rows[r].dist = make_text(screen, "", COL_DIST_R - 200, y, 200, 26,
                                   &lv_font_dinish_semibold_20, C_TEXT, LV_TEXT_ALIGN_RIGHT);
        s_rows[r].avg = make_text(screen, "", COL_AVG_R - 160, y, 160, 26,
                                  &lv_font_dinish_semibold_20, C_TEXT, LV_TEXT_ALIGN_RIGHT);
        s_rows[r].time = make_text(screen, "", COL_TIME_R - 140, y, 140, 26,
                                   &lv_font_dinish_semibold_20, C_TEXT, LV_TEXT_ALIGN_RIGHT);
    }

    /* Month total, footer. */
    lv_obj_t *footer = lv_obj_create(screen);
    lv_obj_remove_style_all(footer);
    lv_obj_set_pos(footer, 8, 440);
    lv_obj_set_size(footer, 784, 34);
    lv_obj_set_style_bg_color(footer, lv_color_hex(C_PANEL), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(footer, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(footer, 8, LV_PART_MAIN);
    s_month_label = make_text(footer, "", 16, 6, 752, 24,
                              &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);

    /* Gesture catcher over everything below the title. */
    lv_obj_t *catcher = lv_obj_create(screen);
    lv_obj_remove_style_all(catcher);
    lv_obj_set_pos(catcher, 0, 36);
    lv_obj_set_size(catcher, 800, 444);
    lv_obj_add_flag(catcher, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(catcher, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(catcher, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(catcher, gesture_event, LV_EVENT_GESTURE, NULL);

    lv_obj_add_event_cb(screen, screen_loaded_event, LV_EVENT_SCREEN_LOADED, NULL);
    lv_timer_create(update_timer, 1000, NULL);
    refresh();
    return screen;
}
