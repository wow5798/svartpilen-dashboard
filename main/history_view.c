#include "history_view.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "ride_history.h"
#include "trip_odometer.h"

LV_FONT_DECLARE(lv_font_dinish_bold_28);
LV_FONT_DECLARE(lv_font_dinish_bold_88);
LV_FONT_DECLARE(lv_font_dinish_semibold_16);
LV_FONT_DECLARE(lv_font_dinish_semibold_20);
LV_FONT_DECLARE(lv_font_dinish_semibold_28);
LV_FONT_DECLARE(lv_font_dinish_semibold_40);
LV_FONT_DECLARE(lv_font_jp_weekday_16);

#define C_BG       0x080E15
#define C_PANEL    0x15212D
#define C_TEXT     0xF4F6F8
#define C_MUTED    0xAAB5C1
#define C_LINE     0x40505F
#define C_ORANGE   0xF58212
#define C_RED      0xE5484D
#define C_SUNDAY   0xFF5A5F    /* weekday "(日)" */
#define C_SATURDAY 0x4D8DFF    /* weekday "(土)" */
#define C_SPEED    0x5BC0EB    /* SPEED columns */
#define C_LEAN     0xA6D96A    /* LEAN columns */

#define ROWS       9           /* rows per page; page 0 row 0 = today */
#define ROW_Y0     88
#define ROW_H      40
#define MONTH_Y    446         /* month total row, in the footer panel */
#define COL_DATE_X 20
#define COL_DATE_W 130
#define WDAY_GAP   4           /* between the date and its weekday */
#define TEXT_SIZE  32

#define DEG "\xC2\xB0"

/* Value columns after the date, right aligned. */
enum { COL_DIST, COL_AVG, COL_TOP, COL_LEAN_L, COL_LEAN_R, COL_PEAK_L, COL_PEAK_R,
       COL_TIME, COLS };

static const struct {
    const char *title;
    int right;   /* right edge */
    int width;
    uint32_t color;  /* group colour; 0 = the row's colour */
} COLUMN[COLS] = {
    [COL_DIST]   = {"DISTANCE", 240, 100, 0},
    [COL_AVG]    = {"AVG", 320, 80, C_SPEED},
    [COL_TOP]    = {"MAX", 405, 80, C_SPEED},
    [COL_LEAN_L] = {"L", 485, 60, C_LEAN},     /* under "AVG" */
    [COL_LEAN_R] = {"R", 550, 60, C_LEAN},
    [COL_PEAK_L] = {"L", 615, 60, C_LEAN},     /* under "MAX" */
    [COL_PEAK_R] = {"R", 680, 60, C_LEAN},
    [COL_TIME]   = {"RIDE TIME", 775, 100, 0},
};

typedef struct {
    lv_obj_t *date;
    lv_obj_t *wday;   /* weekday kanji after the date */
    lv_obj_t *cell[COLS];
} row_t;

static lv_obj_t *s_screen;
static lv_obj_t *s_back;
static lv_obj_t *s_forward;   /* left swipe target (settings), or NULL */
static void (*s_screenshot)(void);
static row_t s_rows[ROWS];
static row_t s_month;
static lv_obj_t *s_page_label;
static int s_page;

/* Long-press delete: the date of each shown row (0 = empty), and the
   confirmation dialog. */
static uint32_t s_row_date[ROWS];
static bool s_row_today[ROWS];
static lv_obj_t *s_confirm;
static lv_obj_t *s_confirm_text;
static uint32_t s_delete_date;
static bool s_delete_today;

/* Tap on a row: detail of that day (or the month), as shown. */
static ride_day_t s_row_day[ROWS];
static bool s_row_has_day[ROWS];
static ride_day_t s_month_day;
static bool s_month_has_day;
static bool s_gestured;        /* this touch was a swipe: no tap */
static lv_obj_t *s_detail;
static lv_obj_t *s_detail_date;
static lv_obj_t *s_detail_wday;

/* Detail cards: the record value and three facts at that moment. */
enum { CARD_SPEED, CARD_LEAN_L, CARD_LEAN_R, CARDS };
#define CARD_FACTS 3
static lv_obj_t *s_card_value[CARDS];
static lv_obj_t *s_card_fact[CARDS][CARD_FACTS];

/* Tracks of the day in the detail (none for the month), and the track
   view: one short line per step, coloured by the lean there. */
static ride_tracks_t s_detail_tracks;
static float s_detail_peak[2];
static ride_moment_t s_detail_peak_at[2];   /* rpm etc. at each peak */
static uint32_t s_detail_day;
#define TRACK_SEGS (RIDE_TRACK_POINTS - 1)
#define TRACK_X    24          /* drawing area in the track box */
#define TRACK_Y    64
#define TRACK_W    704
#define TRACK_H    316
/* Peak figures: a column at the track box's right edge (LEFT) or left
   edge (RIGHT); the line is drawn beside it, so they never overlap. The
   lean in DINish bold 88, speed and RPM below it in semibold 40. */
#define PEAK_LABEL_W 230       /* "12000 rpm" in DINish semibold 40 */
#define PEAK_LEAN_H  84        /* bold 88: line height 81 */
#define PEAK_INFO_H  80        /* two lines (line height 38) + spacing */
#define PEAK_LABEL_H (PEAK_LEAN_H + PEAK_INFO_H)
#define PEAK_GAP     16
#define LINE_W       (TRACK_W - PEAK_LABEL_W - PEAK_GAP)
static lv_obj_t *s_track;
static lv_obj_t *s_track_title;
static lv_obj_t *s_track_note;
static lv_obj_t *s_track_seg[TRACK_SEGS];
static lv_point_precise_t s_track_pts[TRACK_SEGS][2];
static lv_obj_t *s_track_start;
static lv_obj_t *s_track_peak;
static lv_obj_t *s_track_peak_label;   /* speed and RPM */
static lv_obj_t *s_track_peak_lean;    /* lean, large */
static lv_obj_t *s_track_start_label;
static lv_obj_t *s_track_scale;
static lv_obj_t *s_track_scale_label;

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

/* Group headings: the group names (DINish Bold 28) at y = 14, just below
   the level of the RIDE HISTORY title. LEAN's AVG / MAX (DINish 16) sit on the column
   header row (y = 50, with SPEED's AVG / MAX), centred between their L and
   R headers: "L AVG R  L MAX R". */
#define GROUP_Y      14
#define SUBGROUP_Y   50

/* A heading centred over columns first..last: from the left end of the
   first column's (right-aligned) header text to the last column's right
   edge. */
static void make_group_heading(lv_obj_t *parent, const char *text, int first, int last,
                               const lv_font_t *font, int y, uint32_t color)
{
    lv_point_t size;
    lv_text_get_size(&size, COLUMN[first].title, &lv_font_dinish_semibold_16, 0, 0,
                     LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    const int left = COLUMN[first].right - size.x;
    const int center = (left + COLUMN[last].right) / 2;
    make_text(parent, text, center - 60, y, 120, lv_font_get_line_height(font) + 2, font,
              color, LV_TEXT_ALIGN_CENTER);
}

/* Top of row r. */
static int row_y(int r)
{
    return ROW_Y0 + r * ROW_H;
}

static void make_row(lv_obj_t *parent, row_t *row, int y, uint32_t color)
{
    row->date = make_text(parent, "", COL_DATE_X, y, COL_DATE_W, 26,
                          &lv_font_dinish_semibold_20, color, LV_TEXT_ALIGN_LEFT);
    /* Weekday "(月)", smaller than the date: x follows the date text (see
       show_row); y + 2 puts its baseline on the date's (DINish 20: 16 px
       from the top, BIZ UDGothic 16: 14 px). */
    row->wday = make_text(parent, "", COL_DATE_X, y + 2, 40, 20,
                          &lv_font_jp_weekday_16, color, LV_TEXT_ALIGN_LEFT);
    for (int c = 0; c < COLS; c++) {
        row->cell[c] = make_text(parent, "", COLUMN[c].right - COLUMN[c].width, y,
                                 COLUMN[c].width, 26, &lv_font_dinish_semibold_20,
                                 COLUMN[c].color != 0 ? COLUMN[c].color : color,
                                 LV_TEXT_ALIGN_RIGHT);
    }
}

static void set_text(lv_obj_t *label, const char *text)
{
    if (strcmp(lv_label_get_text(label), text) != 0) {
        lv_label_set_text(label, text);
    }
}

/* Weekday of a yyyymmdd date, 0 = Sunday (Sakamoto's method); -1 for 0. */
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

/* "(月)" for a yyyymmdd date; "" for 0. */
static const char *weekday_kanji(uint32_t date)
{
    static const char *const names[7] = {"(日)", "(月)", "(火)", "(水)", "(木)", "(金)",
                                         "(土)"};
    const int w = weekday_of(date);
    return w < 0 ? "" : names[w];
}

static void format_date(uint32_t date, char *out, size_t size)
{
    snprintf(out, size, "%04" PRIu32 "/%02" PRIu32 "/%02" PRIu32,
             date / 10000, (date / 100) % 100, date % 100);
}

static void format_lean_avg(float deg_s, uint32_t s, char out[TEXT_SIZE])
{
    if (s >= 10) {
        snprintf(out, TEXT_SIZE, "%d" DEG, (int)(deg_s / s + 0.5f));
    } else {
        snprintf(out, TEXT_SIZE, "--");
    }
}

/* The value columns of a day (or a month total). */
static void format_cells(const ride_day_t *day, char cells[COLS][TEXT_SIZE])
{
    snprintf(cells[COL_DIST], TEXT_SIZE, "%" PRIu32 ".%" PRIu32 " km",
             day->meters / 1000, (day->meters % 1000) / 100);

    /* Average speed only while at >= 60 km/h; "--" under a minute of it. */
    if (day->fast_s >= 60) {
        snprintf(cells[COL_AVG], TEXT_SIZE, "%" PRIu32,
                 (uint32_t)((day->fast_m * 3.6) / day->fast_s + 0.5));
    } else {
        snprintf(cells[COL_AVG], TEXT_SIZE, "--");
    }

    if (day->max_kmh > 0.0f) {
        snprintf(cells[COL_TOP], TEXT_SIZE, "%d", (int)(day->max_kmh + 0.5f));
    } else {
        snprintf(cells[COL_TOP], TEXT_SIZE, "--");
    }

    /* Average lean per side while leaned 5 deg or more to it (at >= 10
       km/h); "--" with less than 10 s of such leaning. */
    format_lean_avg(day->lean_l_deg_s, day->lean_l_s, cells[COL_LEAN_L]);
    format_lean_avg(day->lean_r_deg_s, day->lean_r_s, cells[COL_LEAN_R]);

    /* Largest left / right lean; "--" when none was recorded. */
    if (day->peak_left > 0.0f || day->peak_right > 0.0f) {
        snprintf(cells[COL_PEAK_L], TEXT_SIZE, "%d" DEG, (int)(day->peak_left + 0.5f));
        snprintf(cells[COL_PEAK_R], TEXT_SIZE, "%d" DEG, (int)(day->peak_right + 0.5f));
    } else {
        snprintf(cells[COL_PEAK_L], TEXT_SIZE, "--");
        snprintf(cells[COL_PEAK_R], TEXT_SIZE, "--");
    }

    /* Riding time as 1h 5m, or 5m under an hour. */
    const uint32_t hours = day->ride_s / 3600;
    const uint32_t minutes = (day->ride_s / 60) % 60;
    if (hours > 0) {
        snprintf(cells[COL_TIME], TEXT_SIZE, "%" PRIu32 "h %" PRIu32 "m", hours, minutes);
    } else {
        snprintf(cells[COL_TIME], TEXT_SIZE, "%" PRIu32 "m", minutes);
    }
}

static void show_row(row_t *row, const char *date_text, const ride_day_t *day,
                     uint32_t weekday_date)
{
    if (strcmp(lv_label_get_text(row->date), date_text) != 0) {
        lv_point_t size;
        lv_text_get_size(&size, date_text, &lv_font_dinish_semibold_20, 0, 0,
                         LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        lv_obj_set_x(row->wday, COL_DATE_X + size.x + WDAY_GAP);
    }
    set_text(row->wday, weekday_kanji(weekday_date));
    char cells[COLS][TEXT_SIZE];
    if (day != NULL) {
        format_cells(day, cells);
    } else {
        memset(cells, 0, sizeof(cells));
    }
    set_text(row->date, date_text);
    for (int c = 0; c < COLS; c++) {
        set_text(row->cell[c], cells[c]);
    }
}

static void today_as_day(const trip_odometer_view_t *today, ride_day_t *out)
{
    *out = (ride_day_t){
        .date = today->date,
        .meters = (uint32_t)(today->km * 1000.0),
        .ride_s = today->ride_s,
        .move_s = today->move_s,
        .lean_l_deg_s = today->lean_l_deg_s,
        .lean_l_s = today->lean_l_s,
        .lean_r_deg_s = today->lean_r_deg_s,
        .lean_r_s = today->lean_r_s,
        .peak_left = today->peak_left,
        .peak_right = today->peak_right,
        .fast_m = today->fast_m,
        .fast_s = today->fast_s,
        .max_kmh = today->max_kmh,
        .at_max_kmh = today->at_max_kmh,
        .at_peak_left = today->at_peak_left,
        .at_peak_right = today->at_peak_right,
    };
}

static void refresh(void)
{
    trip_odometer_view_t today;
    trip_odometer_get(&today);
    ride_day_t today_day;
    today_as_day(&today, &today_day);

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
    int d = 0;
    for (int r = 0; r < ROWS; r++) {
        const bool is_today = first_row == 0 && r == 0;
        const ride_day_t *day = NULL;
        date_text[0] = '\0';
        s_row_date[r] = 0;
        s_row_today[r] = is_today;
        s_row_has_day[r] = false;
        if (is_today) {
            if (today.date_known) {
                format_date(today.date, date_text, sizeof(date_text));
            } else {
                snprintf(date_text, sizeof(date_text), "----/--/--");
            }
            day = &today_day;
        } else if (d < got) {
            format_date(days[d].date, date_text, sizeof(date_text));
            s_row_date[r] = days[d].date;
            day = &days[d++];
        }
        const uint32_t row_date = is_today ? (today.date_known ? today.date : 0)
                                           : s_row_date[r];
        show_row(&s_rows[r], date_text, day, row_date);
        if (day != NULL) {
            s_row_day[r] = *day;
            s_row_day[r].date = row_date;
            s_row_has_day[r] = true;
        }
        const uint32_t date_color = is_today ? C_ORANGE : C_TEXT;
        const int weekday = weekday_of(row_date);
        lv_obj_set_style_text_color(s_rows[r].date, lv_color_hex(date_color), LV_PART_MAIN);
        lv_obj_set_style_text_color(s_rows[r].wday,
                                    lv_color_hex(weekday == 0 ? C_SUNDAY :
                                                 weekday == 6 ? C_SATURDAY : date_color),
                                    LV_PART_MAIN);
    }

    /* This month: stored days + today, in the same columns. */
    if (today.date_known) {
        ride_day_t month;
        ride_history_month_total(today.date / 100, &month);
        ride_history_accumulate(&month, &today_day);
        snprintf(date_text, sizeof(date_text), "%04" PRIu32 "/%02" PRIu32,
                 today.date / 10000, (today.date / 100) % 100);
        show_row(&s_month, date_text, &month, 0);
        s_month_day = month;
        s_month_has_day = true;
    } else {
        show_row(&s_month, "----/--", NULL, 0);
        s_month_has_day = false;
    }

    char text[32];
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
    s_gestured = true;
    const lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_active());
    if (dir == LV_DIR_RIGHT && s_back != NULL) {
        lv_screen_load(s_back);
        return;
    }
    if (dir == LV_DIR_LEFT && s_forward != NULL) {
        lv_screen_load(s_forward);
        return;
    }
    if (dir == LV_DIR_TOP) {
        /* Older days; after the last page, back to today. */
        const int pages = (ride_history_count() + 1 + ROWS - 1) / ROWS;
        s_page = s_page + 1 >= pages ? 0 : s_page + 1;
        refresh();
    } else if (dir == LV_DIR_BOTTOM && s_screenshot != NULL) {
        s_screenshot();
    }
}

static void close_confirm(void)
{
    lv_obj_add_flag(s_confirm, LV_OBJ_FLAG_HIDDEN);
    s_delete_date = 0;
    s_delete_today = false;
}

#define ROW_MONTH -2

/* Row under the touch point: 0..ROWS-1, ROW_MONTH, or -1. */
static int row_at_touch(void)
{
    lv_point_t point;
    lv_indev_get_point(lv_indev_active(), &point);
    for (int i = 0; i < ROWS; i++) {
        const int y = row_y(i) - (ROW_H - 26) / 2;
        if (point.y >= y && point.y < y + ROW_H) {
            return i;
        }
    }
    if (point.y >= 440) {   /* month footer panel */
        return ROW_MONTH;
    }
    return -1;
}

/* Long press on a row: ask before deleting that day (today: clear its
   values). */
static void long_press_event(lv_event_t *event)
{
    (void)event;
    const int r = row_at_touch();
    if (r < 0 || (!s_row_today[r] && s_row_date[r] == 0)) {
        return;
    }
    s_delete_today = s_row_today[r];
    s_delete_date = s_row_date[r];
    char text[64];
    if (s_delete_today) {
        snprintf(text, sizeof(text), "CLEAR TODAY'S RECORD?");
    } else {
        char date_text[16];
        format_date(s_delete_date, date_text, sizeof(date_text));
        snprintf(text, sizeof(text), "DELETE %s?", date_text);
    }
    lv_label_set_text(s_confirm_text, text);
    lv_obj_remove_flag(s_confirm, LV_OBJ_FLAG_HIDDEN);
}

static void delete_click_event(lv_event_t *event)
{
    (void)event;
    if (s_delete_today) {
        trip_odometer_clear_today();
    } else if (s_delete_date != 0) {
        ride_history_delete(s_delete_date);
    }
    close_confirm();
    refresh();
}

static void cancel_click_event(lv_event_t *event)
{
    (void)event;
    close_confirm();
}

static lv_obj_t *make_button(lv_obj_t *parent, const char *text, int x, uint32_t color,
                             lv_event_cb_t cb)
{
    lv_obj_t *button = lv_obj_create(parent);
    lv_obj_remove_style_all(button);
    lv_obj_set_pos(button, x, 96);
    lv_obj_set_size(button, 180, 56);
    lv_obj_set_style_bg_color(button, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(button, 8, LV_PART_MAIN);
    lv_obj_remove_flag(button, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(button, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *label = make_text(button, text, 0, 14, 180, 30,
                                &lv_font_dinish_semibold_28, C_TEXT, LV_TEXT_ALIGN_CENTER);
    (void)label;
    return button;
}

/* Modal: a dim layer that swallows touches, with the question and two
   buttons. */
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
    lv_obj_set_size(box, 440, 180);
    lv_obj_set_style_bg_color(box, lv_color_hex(C_PANEL), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(box, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_set_style_border_width(box, 2, LV_PART_MAIN);
    lv_obj_set_style_radius(box, 12, LV_PART_MAIN);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);

    s_confirm_text = make_text(box, "", 0, 30, 440, 34, &lv_font_dinish_semibold_28,
                               C_TEXT, LV_TEXT_ALIGN_CENTER);
    make_button(box, "DELETE", 30, C_RED, delete_click_event);
    make_button(box, "CANCEL", 230, C_LINE, cancel_click_event);
    lv_obj_add_flag(s_confirm, LV_OBJ_FLAG_HIDDEN);
}

/* ---- Detail of a day: the bike at the top speed and at each largest
   lean. ---- */

static void format_gear(const ride_moment_t *m, char *out, size_t size)
{
    if (!m->valid || m->gear < 0) {
        snprintf(out, size, "--");
    } else if (m->gear == 0) {
        snprintf(out, size, "N");
    } else {
        snprintf(out, size, "%d", m->gear);
    }
}

static void format_rpm(const ride_moment_t *m, char *out, size_t size)
{
    if (m->valid && m->rpm > 0) {
        snprintf(out, size, "%u rpm", (unsigned int)m->rpm);
    } else {
        snprintf(out, size, "-- rpm");
    }
}

static void fill_card(int card, bool has_value, const char *value,
                      const ride_moment_t *m)
{
    lv_label_set_text(s_card_value[card], has_value ? value : "--");
    char text[3][24];
    if (!has_value) {
        snprintf(text[0], sizeof(text[0]), "--");
        snprintf(text[1], sizeof(text[1]), "-- rpm");
        snprintf(text[2], sizeof(text[2]), "--");
    } else {
        format_gear(m, text[0], sizeof(text[0]));
        format_rpm(m, text[1], sizeof(text[1]));
        if (card == CARD_SPEED) {
            /* Lean at the top speed. */
            if (!m->valid || isnan(m->lean)) {
                snprintf(text[2], sizeof(text[2]), "--");
            } else {
                const int deg = (int)lroundf(fabsf(m->lean));
                snprintf(text[2], sizeof(text[2]), "%s%d" DEG,
                         deg == 0 ? "" : m->lean > 0.0f ? "R " : "L ", deg);
            }
        } else if (m->valid && m->kmh >= 0.0f) {
            snprintf(text[2], sizeof(text[2]), "%d km/h", (int)lroundf(m->kmh));
        } else {
            snprintf(text[2], sizeof(text[2]), "-- km/h");
        }
    }
    for (int i = 0; i < CARD_FACTS; i++) {
        lv_label_set_text(s_card_fact[card][i], text[i]);
    }
}

static void show_detail(const ride_day_t *day, bool month)
{
    s_detail_day = month ? 0 : day->date;
    s_detail_peak[0] = day->peak_left;
    s_detail_peak[1] = day->peak_right;
    s_detail_peak_at[0] = day->at_peak_left;
    s_detail_peak_at[1] = day->at_peak_right;
    char text[32];
    if (month) {
        /* Month totals carry yyyymm. */
        snprintf(text, sizeof(text), "%04" PRIu32 "/%02" PRIu32 "  MONTH",
                 day->date / 100, day->date % 100);
        lv_label_set_text(s_detail_wday, "");
    } else if (day->date == 0) {
        snprintf(text, sizeof(text), "----/--/--");
        lv_label_set_text(s_detail_wday, "");
    } else {
        format_date(day->date, text, sizeof(text));
        lv_label_set_text(s_detail_wday, weekday_kanji(day->date));
        const int weekday = weekday_of(day->date);
        lv_obj_set_style_text_color(s_detail_wday,
                                    lv_color_hex(weekday == 0 ? C_SUNDAY :
                                                 weekday == 6 ? C_SATURDAY : C_TEXT),
                                    LV_PART_MAIN);
    }
    lv_label_set_text(s_detail_date, text);
    lv_obj_update_layout(s_detail_date);
    lv_obj_set_x(s_detail_wday, lv_obj_get_x(s_detail_date) +
                                lv_obj_get_width(s_detail_date) + 8);

    char value[16];
    snprintf(value, sizeof(value), "%d", (int)lroundf(day->max_kmh));
    fill_card(CARD_SPEED, day->max_kmh > 0.0f, value, &day->at_max_kmh);
    snprintf(value, sizeof(value), "%d" DEG, (int)lroundf(day->peak_left));
    fill_card(CARD_LEAN_L, day->peak_left > 0.0f, value, &day->at_peak_left);
    snprintf(value, sizeof(value), "%d" DEG, (int)lroundf(day->peak_right));
    fill_card(CARD_LEAN_R, day->peak_right > 0.0f, value, &day->at_peak_right);

    lv_obj_remove_flag(s_detail, LV_OBJ_FLAG_HIDDEN);
}

static void close_detail(void)
{
    if (s_detail != NULL) {
        lv_obj_add_flag(s_detail, LV_OBJ_FLAG_HIDDEN);
    }
}

static void detail_click_event(lv_event_t *event)
{
    (void)event;
    if (!s_gestured) {   /* a swipe (screenshot) keeps it open */
        close_detail();
    }
}

/* Swipe down on the detail / track view: screenshot of it. */
static void overlay_gesture_event(lv_event_t *event)
{
    (void)event;
    s_gestured = true;
    if (lv_indev_get_gesture_dir(lv_indev_active()) == LV_DIR_BOTTOM &&
        s_screenshot != NULL) {
        s_screenshot();
    }
}

static void pressed_event(lv_event_t *event)
{
    (void)event;
    s_gestured = false;
}

/* Tap on a row (not a swipe, not a long press): its detail. */
static void tap_event(lv_event_t *event)
{
    (void)event;
    if (s_gestured) {
        return;
    }
    const int r = row_at_touch();
    memset(&s_detail_tracks, 0, sizeof(s_detail_tracks));
    if (r == ROW_MONTH && s_month_has_day) {
        show_detail(&s_month_day, true);   /* tracks are per day */
    } else if (r >= 0 && s_row_has_day[r]) {
        if (s_row_today[r]) {
            trip_odometer_get_tracks(&s_detail_tracks);
        } else {
            ride_history_get_tracks(s_row_date[r], &s_detail_tracks);
        }
        show_detail(&s_row_day[r], false);
    }
}

/* ---- Track view ---- */

static uint32_t lean_color(int deg)
{
    deg = deg < 0 ? -deg : deg;
    return deg >= 40 ? 0xF04444 : deg >= 30 ? C_ORANGE : deg >= 20 ? 0xF2C313
         : deg >= 10 ? 0x16C75B : 0x7A8794;
}

static void place_dot(lv_obj_t *dot, float x, float y)
{
    const int32_t size = lv_obj_get_width(dot);
    lv_obj_set_pos(dot, (int32_t)lroundf(x) - size / 2, (int32_t)lroundf(y) - size / 2);
}

/* Dead-reckons the points (metres, start heading up) and draws them
   scaled into the area. */
static void show_track(int side)
{
    const ride_track_t *t = side == 0 ? &s_detail_tracks.left : &s_detail_tracks.right;
    char text[48];
    snprintf(text, sizeof(text), "MAX LEAN %s  %d" DEG, side == 0 ? "L" : "R",
             (int)lroundf(s_detail_peak[side]));
    lv_label_set_text(s_track_title, text);

    static float px[RIDE_TRACK_POINTS];
    static float py[RIDE_TRACK_POINTS];
    float min_x = 0, max_x = 0, min_y = 0, max_y = 0;
    float path_m = 0.0f;
    if (t->valid) {
        float heading = 0.0f;   /* deg, + = left */
        px[0] = py[0] = 0.0f;
        for (int i = 1; i < RIDE_TRACK_POINTS; i++) {
            const float step_deg = (int8_t)(uint8_t)(t->heading[i] - t->heading[i - 1]) *
                                   (360.0f / 256.0f);
            const float mid = (heading + step_deg / 2.0f) * (float)M_PI / 180.0f;
            heading += step_deg;
            const float dist = t->kmh[i - 1] / 3.6f / RIDE_TRACK_HZ;
            path_m += dist;
            /* Up = +y; a left turn (+) rotates counter-clockwise. */
            px[i] = px[i - 1] - sinf(mid) * dist;
            py[i] = py[i - 1] + cosf(mid) * dist;
            min_x = fminf(min_x, px[i]);
            max_x = fmaxf(max_x, px[i]);
            min_y = fminf(min_y, py[i]);
            max_y = fmaxf(max_y, py[i]);
        }
    }
    const bool drawable = t->valid && path_m >= 5.0f;
    if (!drawable) {
        lv_label_set_text(s_track_note, t->valid ? "NO MOVEMENT RECORDED"
                          : s_detail_day == 0 ? "TRACKS ARE KEPT PER DAY"
                          : "NO TRACK FOR THIS DAY");
    } else {
        snprintf(text, sizeof(text), "%.0f m, %d s", path_m,
                 RIDE_TRACK_POINTS / RIDE_TRACK_HZ);
        lv_label_set_text(s_track_note, text);
    }
    lv_obj_set_hidden(s_track_start, !drawable);
    lv_obj_set_hidden(s_track_start_label, !drawable);
    lv_obj_set_hidden(s_track_peak, !drawable);
    lv_obj_set_hidden(s_track_peak_label, !drawable);
    lv_obj_set_hidden(s_track_peak_lean, !drawable);
    lv_obj_set_hidden(s_track_scale, !drawable);
    lv_obj_set_hidden(s_track_scale_label, !drawable);
    for (int i = 0; i < TRACK_SEGS; i++) {
        lv_obj_set_hidden(s_track_seg[i], !drawable);
    }
    if (drawable) {
        const float w = fmaxf(max_x - min_x, 1.0f);
        const float h = fmaxf(max_y - min_y, 1.0f);
        /* The line's area: the track box minus the figures' column. */
        const float line_x = side == 0 ? TRACK_X : TRACK_X + PEAK_LABEL_W + PEAK_GAP;
        float scale = fminf((LINE_W - 40) / w, (TRACK_H - 40) / h);
        scale = fminf(scale, 20.0f);   /* px per metre */
        const float cx = line_x + LINE_W / 2.0f - (min_x + max_x) / 2.0f * scale;
        const float cy = TRACK_Y + TRACK_H / 2.0f + (min_y + max_y) / 2.0f * scale;
        for (int i = 0; i < RIDE_TRACK_POINTS; i++) {
            px[i] = cx + px[i] * scale;
            py[i] = cy - py[i] * scale;
        }
        for (int i = 0; i < TRACK_SEGS; i++) {
            s_track_pts[i][0].x = px[i];
            s_track_pts[i][0].y = py[i];
            s_track_pts[i][1].x = px[i + 1];
            s_track_pts[i][1].y = py[i + 1];
            lv_line_set_points(s_track_seg[i], s_track_pts[i], 2);
            lv_obj_set_style_line_color(s_track_seg[i],
                                        lv_color_hex(lean_color(t->lean[i + 1])),
                                        LV_PART_MAIN);
        }
        place_dot(s_track_start, px[0], py[0]);
        lv_obj_set_pos(s_track_start_label, (int32_t)px[0] + 10, (int32_t)py[0] - 8);
        const int pk = t->peak_index < RIDE_TRACK_POINTS ? t->peak_index : 0;
        place_dot(s_track_peak, px[pk], py[pk]);
        /* Lean, speed and RPM at the peak, one per line, large. */
        char rpm[16];
        format_rpm(&s_detail_peak_at[side], rpm, sizeof(rpm));
        snprintf(text, sizeof(text), "%d" DEG, (int)lroundf(s_detail_peak[side]));
        lv_label_set_text(s_track_peak_lean, text);
        snprintf(text, sizeof(text), "%d km/h\n%s", t->kmh[pk], rpm);
        lv_label_set_text(s_track_peak_label, text);
        /* LEFT: right edge, right-aligned; RIGHT: left edge, left-aligned.
           Vertically level with the peak, inside the box. */
        int32_t label_y = (int32_t)py[pk] - PEAK_LABEL_H / 2;
        if (label_y < TRACK_Y) {
            label_y = TRACK_Y;
        }
        if (label_y > TRACK_Y + TRACK_H - PEAK_LABEL_H) {
            label_y = TRACK_Y + TRACK_H - PEAK_LABEL_H;
        }
        const int32_t label_x = side == 0 ? TRACK_X + TRACK_W - PEAK_LABEL_W : TRACK_X;
        const lv_text_align_t align = side == 0 ? LV_TEXT_ALIGN_RIGHT : LV_TEXT_ALIGN_LEFT;
        lv_obj_set_pos(s_track_peak_lean, label_x, label_y);
        lv_obj_set_pos(s_track_peak_label, label_x, label_y + PEAK_LEAN_H);
        lv_obj_set_style_text_align(s_track_peak_lean, align, LV_PART_MAIN);
        lv_obj_set_style_text_align(s_track_peak_label, align, LV_PART_MAIN);

        /* Scale bar: a round length of 60..150 px. */
        static const int lengths[] = {2, 5, 10, 20, 50, 100, 200, 500, 1000};
        int metres = lengths[0];
        for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
            metres = lengths[i];
            if (metres * scale >= 60.0f) {
                break;
            }
        }
        const int bar = (int)lroundf(metres * scale);
        lv_obj_set_width(s_track_scale, bar);
        lv_obj_set_x(s_track_scale, TRACK_X + TRACK_W - bar);
        snprintf(text, sizeof(text), "%d m", metres);
        lv_label_set_text(s_track_scale_label, text);
    }
    lv_obj_remove_flag(s_track, LV_OBJ_FLAG_HIDDEN);
}

static void track_close_event(lv_event_t *event)
{
    (void)event;
    if (!s_gestured) {
        lv_obj_add_flag(s_track, LV_OBJ_FLAG_HIDDEN);
    }
}

static void card_click_event(lv_event_t *event)
{
    if (s_gestured) {
        return;
    }
    show_track((int)(intptr_t)lv_event_get_user_data(event));
}

static lv_obj_t *make_dot(lv_obj_t *parent, int size, uint32_t color)
{
    lv_obj_t *dot = lv_obj_create(parent);
    lv_obj_remove_style_all(dot);
    lv_obj_set_size(dot, size, size);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(dot, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_remove_flag(dot, LV_OBJ_FLAG_CLICKABLE);
    return dot;
}

static void create_track_view(lv_obj_t *screen)
{
    s_track = lv_obj_create(screen);
    lv_obj_remove_style_all(s_track);
    lv_obj_set_pos(s_track, 0, 0);
    lv_obj_set_size(s_track, 800, 480);
    lv_obj_set_style_bg_color(s_track, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_track, LV_OPA_60, LV_PART_MAIN);
    lv_obj_add_flag(s_track, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_track, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_track, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(s_track, track_close_event, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(s_track, overlay_gesture_event, LV_EVENT_GESTURE, NULL);
    lv_obj_add_event_cb(s_track, pressed_event, LV_EVENT_PRESSED, NULL);

    lv_obj_t *box = lv_obj_create(s_track);
    lv_obj_remove_style_all(box);
    lv_obj_set_pos(box, 24, 20);
    lv_obj_set_size(box, 752, 440);
    lv_obj_set_style_bg_color(box, lv_color_hex(C_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(box, lv_color_hex(C_LEAN), LV_PART_MAIN);
    lv_obj_set_style_border_width(box, 2, LV_PART_MAIN);
    lv_obj_set_style_radius(box, 12, LV_PART_MAIN);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE);

    s_track_title = make_text(box, "", 24, 16, 400, 34, &lv_font_dinish_bold_28, C_LEAN,
                              LV_TEXT_ALIGN_LEFT);
    s_track_note = make_text(box, "", 400, 22, 328, 22, &lv_font_dinish_semibold_16,
                             C_MUTED, LV_TEXT_ALIGN_RIGHT);

    for (int i = 0; i < TRACK_SEGS; i++) {
        lv_obj_t *line = lv_line_create(box);
        lv_obj_remove_flag(line, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_line_width(line, 5, LV_PART_MAIN);
        lv_obj_set_style_line_rounded(line, true, LV_PART_MAIN);
        s_track_seg[i] = line;
    }
    s_track_start = make_dot(box, 12, C_TEXT);
    s_track_start_label = make_text(box, "START", 0, 0, 80, 20, &lv_font_dinish_semibold_16,
                                    C_TEXT, LV_TEXT_ALIGN_LEFT);
    s_track_peak = make_dot(box, 16, C_TEXT);
    lv_obj_set_style_border_color(s_track_peak, lv_color_hex(C_BG), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_track_peak, 3, LV_PART_MAIN);
    s_track_peak_lean = make_text(box, "", 0, 0, PEAK_LABEL_W, PEAK_LEAN_H,
                                  &lv_font_dinish_bold_88, C_TEXT,
                                  LV_TEXT_ALIGN_LEFT);
    s_track_peak_label = make_text(box, "", 0, 0, PEAK_LABEL_W, PEAK_INFO_H,
                                   &lv_font_dinish_semibold_40, C_TEXT,
                                   LV_TEXT_ALIGN_LEFT);

    /* Legend (lean colours) and scale bar along the bottom. */
    static const struct { const char *text; int deg; } legend[] = {
        {"<10" DEG, 0}, {"10" DEG, 10}, {"20" DEG, 20}, {"30" DEG, 30}, {"40" DEG "+", 40},
    };
    for (int i = 0; i < 5; i++) {
        const int x = 24 + i * 84;
        lv_obj_t *swatch = make_dot(box, 14, lean_color(legend[i].deg));
        lv_obj_set_style_radius(swatch, 3, LV_PART_MAIN);
        lv_obj_set_pos(swatch, x, 398);
        make_text(box, legend[i].text, x + 20, 394, 60, 22, &lv_font_dinish_semibold_16,
                  C_MUTED, LV_TEXT_ALIGN_LEFT);
    }
    s_track_scale = make_dot(box, 4, C_TEXT);
    lv_obj_set_style_radius(s_track_scale, 0, LV_PART_MAIN);
    lv_obj_set_y(s_track_scale, 404);
    s_track_scale_label = make_text(box, "", TRACK_X + TRACK_W - 230, 380, 230, 20,
                                    &lv_font_dinish_semibold_16, C_TEXT, LV_TEXT_ALIGN_RIGHT);
    lv_obj_add_flag(s_track, LV_OBJ_FLAG_HIDDEN);
}

static void make_card(lv_obj_t *parent, int card, int x, const char *title,
                      uint32_t color, const char *unit, const char *const facts[CARD_FACTS])
{
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_pos(box, x, 72);
    lv_obj_set_size(box, 224, 330);
    lv_obj_set_style_bg_color(box, lv_color_hex(C_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(box, 10, LV_PART_MAIN);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    if (card == CARD_SPEED) {
        lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE);   /* taps close */
    } else {
        /* Lean cards open their track. */
        lv_obj_add_flag(box, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_color(box, lv_color_hex(C_PANEL), LV_STATE_PRESSED);
        lv_obj_add_event_cb(box, card_click_event, LV_EVENT_CLICKED,
                            (void *)(intptr_t)(card == CARD_LEAN_L ? 0 : 1));
        lv_obj_add_event_cb(box, pressed_event, LV_EVENT_PRESSED, NULL);
    }

    make_text(box, title, 0, 14, 224, 26, &lv_font_dinish_bold_28, color,
              LV_TEXT_ALIGN_CENTER);
    s_card_value[card] = make_text(box, "--", 0, 46, 224, 81, &lv_font_dinish_bold_88,
                                   C_TEXT, LV_TEXT_ALIGN_CENTER);
    make_text(box, unit, 0, 128, 224, 24, &lv_font_dinish_semibold_20, C_MUTED,
              LV_TEXT_ALIGN_CENTER);

    lv_obj_t *rule = lv_obj_create(box);
    lv_obj_remove_style_all(rule);
    lv_obj_set_pos(rule, 16, 164);
    lv_obj_set_size(rule, 192, 2);
    lv_obj_set_style_bg_color(rule, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(rule, LV_OPA_COVER, LV_PART_MAIN);

    for (int i = 0; i < CARD_FACTS; i++) {
        const int y = 180 + i * 46;
        make_text(box, facts[i], 18, y + 8, 90, 22, &lv_font_dinish_semibold_16, C_MUTED,
                  LV_TEXT_ALIGN_LEFT);
        s_card_fact[card][i] = make_text(box, "--", 80, y, 126, 34,
                                         &lv_font_dinish_semibold_28, C_TEXT,
                                         LV_TEXT_ALIGN_RIGHT);
    }
}

/* Modal like the delete dialog; a tap anywhere closes it. */
static void create_detail(lv_obj_t *screen)
{
    s_detail = lv_obj_create(screen);
    lv_obj_remove_style_all(s_detail);
    lv_obj_set_pos(s_detail, 0, 0);
    lv_obj_set_size(s_detail, 800, 480);
    lv_obj_set_style_bg_color(s_detail, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_detail, LV_OPA_60, LV_PART_MAIN);
    lv_obj_add_flag(s_detail, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_detail, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_detail, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(s_detail, detail_click_event, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(s_detail, overlay_gesture_event, LV_EVENT_GESTURE, NULL);
    lv_obj_add_event_cb(s_detail, pressed_event, LV_EVENT_PRESSED, NULL);

    lv_obj_t *box = lv_obj_create(s_detail);
    lv_obj_remove_style_all(box);
    lv_obj_set_pos(box, 24, 20);
    lv_obj_set_size(box, 752, 440);
    lv_obj_set_style_bg_color(box, lv_color_hex(C_PANEL), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(box, 12, LV_PART_MAIN);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE);   /* taps reach s_detail */

    s_detail_date = make_text(box, "", 24, 18, 300, 34, &lv_font_dinish_semibold_28,
                              C_TEXT, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_width(s_detail_date, LV_SIZE_CONTENT);
    /* Weekday baseline on the date's (DINish 28 / BIZ UDGothic 16). */
    s_detail_wday = make_text(box, "", 180, 28, 40, 20, &lv_font_jp_weekday_16, C_TEXT,
                              LV_TEXT_ALIGN_LEFT);

    static const char *const speed_facts[CARD_FACTS] = {"GEAR", "RPM", "LEAN"};
    static const char *const lean_facts[CARD_FACTS] = {"GEAR", "RPM", "SPEED"};
    make_card(box, CARD_SPEED, 16, "MAX SPEED", C_SPEED, "km/h", speed_facts);
    make_card(box, CARD_LEAN_L, 264, "MAX LEAN L", C_LEAN, "", lean_facts);
    make_card(box, CARD_LEAN_R, 512, "MAX LEAN R", C_LEAN, "", lean_facts);
    lv_obj_add_flag(s_detail, LV_OBJ_FLAG_HIDDEN);
}

static void screen_loaded_event(lv_event_t *event)
{
    (void)event;
    s_page = 0;
    close_detail();
    lv_obj_add_flag(s_track, LV_OBJ_FLAG_HIDDEN);
    close_confirm();
    refresh();
}

void history_view_set_forward(lv_obj_t *screen)
{
    s_forward = screen;
}

lv_obj_t *history_view_create(lv_obj_t *back_screen, void (*screenshot)(void))
{
    s_back = back_screen;
    s_screenshot = screenshot;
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
    make_text(screen, "DATE", COL_DATE_X, 50, COL_DATE_W, 22,
              &lv_font_dinish_semibold_16, C_MUTED, LV_TEXT_ALIGN_LEFT);
    for (int c = 0; c < COLS; c++) {
        make_text(screen, COLUMN[c].title, COLUMN[c].right - COLUMN[c].width, 50,
                  COLUMN[c].width, 22, &lv_font_dinish_semibold_16,
                  /* SPEED's AVG / MAX in white, like LEAN's AVG / MAX */
                  (c == COL_AVG || c == COL_TOP) ? C_TEXT
                  : COLUMN[c].color != 0 ? COLUMN[c].color : C_MUTED,
                  LV_TEXT_ALIGN_RIGHT);
    }
    /* Group headings, centred over their columns' header text. */
    make_group_heading(screen, "SPEED", COL_AVG, COL_TOP, &lv_font_dinish_bold_28,
                       GROUP_Y, C_SPEED);
    /* LEAN: "AVG  LEAN  MAX" on one line, L / R column headers below. */
    make_group_heading(screen, "LEAN", COL_LEAN_L, COL_PEAK_R, &lv_font_dinish_bold_28,
                       GROUP_Y, C_LEAN);
    make_group_heading(screen, "AVG", COL_LEAN_L, COL_LEAN_R, &lv_font_dinish_semibold_16,
                       SUBGROUP_Y, C_TEXT);
    make_group_heading(screen, "MAX", COL_PEAK_L, COL_PEAK_R, &lv_font_dinish_semibold_16,
                       SUBGROUP_Y, C_TEXT);
    lv_obj_t *rule = lv_obj_create(screen);
    lv_obj_remove_style_all(rule);
    lv_obj_set_pos(rule, 16, 72);
    lv_obj_set_size(rule, 768, 2);
    lv_obj_set_style_bg_color(rule, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(rule, LV_OPA_COVER, LV_PART_MAIN);

    for (int r = 0; r < ROWS; r++) {
        make_row(screen, &s_rows[r], row_y(r), C_TEXT);
    }

    /* Month total: a panel with a row in the same columns. */
    lv_obj_t *footer = lv_obj_create(screen);
    lv_obj_remove_style_all(footer);
    lv_obj_set_pos(footer, 8, 440);
    lv_obj_set_size(footer, 784, 34);
    lv_obj_set_style_bg_color(footer, lv_color_hex(C_PANEL), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(footer, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(footer, 8, LV_PART_MAIN);
    make_row(screen, &s_month, MONTH_Y, C_MUTED);

    /* Gesture catcher over everything below the title. */
    lv_obj_t *catcher = lv_obj_create(screen);
    lv_obj_remove_style_all(catcher);
    lv_obj_set_pos(catcher, 0, 36);
    lv_obj_set_size(catcher, 800, 444);
    lv_obj_add_flag(catcher, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(catcher, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(catcher, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(catcher, gesture_event, LV_EVENT_GESTURE, NULL);
    lv_obj_add_event_cb(catcher, long_press_event, LV_EVENT_LONG_PRESSED, NULL);
    lv_obj_add_event_cb(catcher, pressed_event, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(catcher, tap_event, LV_EVENT_SHORT_CLICKED, NULL);
    create_detail(screen);
    create_track_view(screen);
    create_confirm(screen);

    lv_obj_add_event_cb(screen, screen_loaded_event, LV_EVENT_SCREEN_LOADED, NULL);
    lv_timer_create(update_timer, 1000, NULL);
    refresh();
    return screen;
}
