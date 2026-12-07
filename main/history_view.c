#include "history_view.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "ride_history.h"
#include "trip_odometer.h"

LV_FONT_DECLARE(lv_font_dinish_bold_28);
LV_FONT_DECLARE(lv_font_dinish_semibold_16);
LV_FONT_DECLARE(lv_font_dinish_semibold_20);
LV_FONT_DECLARE(lv_font_dinish_semibold_28);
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

    /* Average speed only while at >= 50 km/h; "--" under a minute of it. */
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
    } else {
        show_row(&s_month, "----/--", NULL, 0);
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

static void close_confirm(void)
{
    lv_obj_add_flag(s_confirm, LV_OBJ_FLAG_HIDDEN);
    s_delete_date = 0;
    s_delete_today = false;
}

/* Long press on a row: ask before deleting that day (today: clear its
   values). */
static void long_press_event(lv_event_t *event)
{
    (void)event;
    lv_point_t point;
    lv_indev_get_point(lv_indev_active(), &point);
    int r = -1;
    for (int i = 0; i < ROWS; i++) {
        const int y = row_y(i) - (ROW_H - 26) / 2;
        if (point.y >= y && point.y < y + ROW_H) {
            r = i;
            break;
        }
    }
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

static void screen_loaded_event(lv_event_t *event)
{
    (void)event;
    s_page = 0;
    close_confirm();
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
    create_confirm(screen);

    lv_obj_add_event_cb(screen, screen_loaded_event, LV_EVENT_SCREEN_LOADED, NULL);
    lv_timer_create(update_timer, 1000, NULL);
    refresh();
    return screen;
}
