#include "lean_view.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"

/*
 * Lean-angle screen: a rear-view wireframe of the bike that rotates
 * about the rear tyre's contact patch, over a fixed ground line and a
 * +/-60 degree scale.
 *
 * The outline is drawn in "bike" coordinates: x to the right, y up, in
 * pixels at scale 1, with the origin at the contact patch. Each shape is
 * one lv_line whose points are recomputed when the angle changes.
 */

LV_FONT_DECLARE(lv_font_dinish_semibold_16);
LV_FONT_DECLARE(lv_font_dinish_semibold_20);
LV_FONT_DECLARE(lv_font_dinish_semibold_40);
LV_FONT_DECLARE(lv_font_dinish_bold_88);

#define C_BG       0x080E15
#define C_TEXT     0xF4F6F8
#define C_MUTED    0xAAB5C1
#define C_LINE     0x40505F
#define C_ORANGE   0xF58212
#define C_GREEN    0x16C75B
#define C_YELLOW   0xF2C313
#define C_RED      0xF04444
#define C_BAR_OFF  0x263441

/* RPM bar top left: same scale and colours as the main screen. */
#define RPM_BAR_MAX   10000U
#define RPM_SEGMENTS  18
#define RPM_BAR_X     16
#define RPM_BAR_Y     14
#define RPM_BAR_W     360
#define RPM_BAR_H     14
#define RPM_BAR_GAP   3

#define PIVOT_X    400        /* contact patch on screen */
#define PIVOT_Y    452
#define BIKE_SCALE 0.70f      /* mirror tops stay inside the scale ring */
#define SCALE_MAX_DEG 60
#define SCALE_R_IN    384     /* scale ticks: radius from the pivot */
#define SCALE_R_OUT   400
#define SCALE_R_MAJOR 408
#define SCALE_R_LABEL 432

#define TYRE_POINTS   32
#define MAX_POINTS    (TYRE_POINTS + 1)

typedef struct {
    float x;
    float y;
} pt_t;

typedef struct {
    pt_t src[MAX_POINTS];
    int count;
    uint32_t color;
    int width;
    lv_point_precise_t dst[MAX_POINTS];
    lv_obj_t *line;
} shape_t;

#define MAX_SHAPES 56
/* ~30 KB of point buffers: allocated in PSRAM to spare internal RAM. */
static shape_t *s_shapes;
static int s_shape_count;

/* Peak markers: a grey pointer on the scale at the left / right peak
   (two short lines; a second copy of the outline made redraws slow). */
#define C_PEAK     0x7A8794
#define PEAK_MIN_DEG 3.0f
static lv_obj_t *s_peak_line[2];             /* [0] left, [1] right */
static lv_point_precise_t s_peak_pts[2][2];
static float s_peak_deg[2] = {0.0f, 0.0f};
static lv_obj_t *s_peak_label[2];           /* big number */
static lv_obj_t *s_peak_caption[2];         /* "MAX L" / "MAX R" */
static lv_obj_t *s_peak_context[2];         /* speed and RPM at the peak */

static lv_obj_t *s_rpm_segments[RPM_SEGMENTS];
static int s_rpm_lit = -1;
static lv_obj_t *s_gear_value;
static int s_gear_shown = -2;   /* -1 = "-", 0 = N, 1..6 */
static lv_obj_t *s_speed_value;
static int s_speed_shown = -2;  /* -1 = "--" */
static lv_obj_t *s_status;
static lv_obj_t *s_pointer;
static lv_point_precise_t s_pointer_pts[2];
static float s_shown_deg = NAN;
static int s_shown_valid = -1;

static shape_t *add_shape(uint32_t color, int width)
{
    if (s_shapes == NULL || s_shape_count >= MAX_SHAPES) {
        return NULL;
    }
    shape_t *shape = &s_shapes[s_shape_count++];
    shape->count = 0;
    shape->color = color;
    shape->width = width;
    return shape;
}

static void add_point(shape_t *shape, float x, float y)
{
    if (shape != NULL && shape->count < MAX_POINTS) {
        shape->src[shape->count].x = x;
        shape->src[shape->count].y = y;
        shape->count++;
    }
}

/* Polyline from a point list; mirrored also adds the x-mirrored copy. */
static void add_poly_c(const pt_t *pts, int n, bool closed, bool mirrored,
                       uint32_t color, int width)
{
    for (int m = 0; m < (mirrored ? 2 : 1); m++) {
        shape_t *shape = add_shape(color, width);
        const float sx = m == 0 ? 1.0f : -1.0f;
        for (int i = 0; i < n; i++) {
            add_point(shape, sx * pts[i].x, pts[i].y);
        }
        if (closed && n > 0) {
            add_point(shape, sx * pts[0].x, pts[0].y);
        }
    }
}

#define ADD_POLY(pts, closed, mirrored) \
    add_poly_c((pts), (int)(sizeof(pts) / sizeof((pts)[0])), (closed), \
               (mirrored), C_TEXT, 2)

/* Closed superellipse (exponent 2 = ellipse, higher = squarer). */
static void add_oval(float cx, float cy, float rx, float ry, float exponent,
                     int n, bool mirrored)
{
    for (int m = 0; m < (mirrored ? 2 : 1); m++) {
        shape_t *shape = add_shape(C_TEXT, 2);
        const float sx = m == 0 ? 1.0f : -1.0f;
        for (int i = 0; i <= n; i++) {
            const float t = (float)i * 2.0f * (float)M_PI / (float)n;
            const float c = cosf(t);
            const float s = sinf(t);
            const float px = rx * copysignf(powf(fabsf(c), 2.0f / exponent), c);
            const float py = ry * copysignf(powf(fabsf(s), 2.0f / exponent), s);
            add_point(shape, sx * (cx + px), cy + py);
        }
    }
}

/* Slim rear view of the Svartpilen 701 (roughly 0.4 unit per mm): plain
   tyre, swingarm-mounted plate holder with indicators, narrow tail
   and seat, angular tank with flared side covers, nearly level
   bars with round mirrors and the round meter, and the short silencer
   low on the right. */
static void build_outline(void)
{
    s_shape_count = 0;
    if (s_shapes == NULL) {
        s_shapes = heap_caps_calloc(MAX_SHAPES, sizeof(shape_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_shapes == NULL) {
            return;
        }
    }

    /* Tyre. */
    add_oval(0, 130, 30, 130, 3.2f, TYRE_POINTS, false);

    /* Axle and swingarm ends. */
    static const pt_t axle[] = {{-46, 130}, {46, 130}};
    ADD_POLY(axle, false, false);
    static const pt_t swingarm[] = {{36, 122}, {44, 122}, {44, 140}, {36, 140}};
    ADD_POLY(swingarm, true, true);

    /* Silencer, low on the right. */
    add_oval(68, 104, 22, 22, 2.0f, 18, false);

    /* Footpegs and frame tubes from the tail down to the swingarm. */
    static const pt_t peg[] = {{50, 162}, {88, 162}};
    add_poly_c(peg, 2, false, true, C_TEXT, 4);
    static const pt_t frame[] = {{28, 318}, {48, 252}, {42, 168}};
    ADD_POLY(frame, false, true);

    /* Plate holder: stalk, plate, indicators. */
    static const pt_t plate_stalk[] = {{0, 298}, {0, 240}};
    ADD_POLY(plate_stalk, false, false);
    static const pt_t plate[] = {{-36, 192}, {36, 192}, {36, 238}, {-36, 238}};
    ADD_POLY(plate, true, false);
    static const pt_t indicator_stalk[] = {{36, 232}, {50, 232}};
    ADD_POLY(indicator_stalk, false, true);
    add_oval(56, 232, 7, 5, 2.0f, 10, true);

    /* Tail, tail light and seat. */
    static const pt_t tail[] = {{-20, 298}, {20, 298}, {28, 318}, {-28, 318}};
    ADD_POLY(tail, true, false);
    static const pt_t tail_light[] = {{-16, 304}, {16, 304}, {16, 311}, {-16, 311}};
    add_poly_c(tail_light, 4, true, false, C_MUTED, 2);
    static const pt_t seat[] = {
        {-28, 318}, {-27, 328}, {-20, 336}, {20, 336}, {27, 328}, {28, 318},
    };
    ADD_POLY(seat, false, false);

    /* Tank: narrow at the knees, angular shoulders, flat top with the
       filler cap; the side covers flare out below the shoulders. */
    static const pt_t tank[] = {
        {-30, 336}, {-40, 372}, {-56, 396}, {-50, 410}, {-34, 418},
        {34, 418}, {50, 410}, {56, 396}, {40, 372}, {30, 336},
    };
    ADD_POLY(tank, false, false);
    static const pt_t cap[] = {{-12, 418}, {-10, 422}, {10, 422}, {12, 418}};
    ADD_POLY(cap, false, false);
    static const pt_t side_cover[] = {{34, 350}, {70, 364}, {76, 384}, {54, 396}};
    ADD_POLY(side_cover, false, true);

    /* Top clamp and fork tops. */
    static const pt_t clamp[] = {{-42, 426}, {42, 426}};
    ADD_POLY(clamp, false, false);
    static const pt_t fork[] = {{34, 414}, {34, 426}};
    ADD_POLY(fork, false, true);

    /* Tall risers lifting a nearly level handlebar; grips, round
       mirrors. */
    static const pt_t riser[] = {{20, 426}, {20, 452}};
    ADD_POLY(riser, false, true);
    static const pt_t bar[] = {
        {-110, 459}, {-88, 457}, {-70, 455}, {-52, 454}, {-30, 452},
        {30, 452}, {52, 454}, {70, 455}, {88, 457}, {110, 459},
    };
    ADD_POLY(bar, false, false);
    static const pt_t grip[] = {{88, 457}, {110, 459}};
    add_poly_c(grip, 2, false, true, C_TEXT, 5);
    static const pt_t stalk[] = {{72, 455}, {88, 489}};
    ADD_POLY(stalk, false, true);
    add_oval(92, 498, 10, 10, 2.0f, 16, true);

    /* Round meter sitting on the bar clamp, its display ring inside. */
    add_oval(0, 470, 17, 17, 2.0f, 24, false);
    add_oval(0, 470, 11, 11, 2.0f, 20, false);
    s_shapes[s_shape_count - 1].color = C_MUTED;
}

/* Bike point -> screen, rotated by deg (positive = leaning right). */
static void project(float deg, float x, float y, lv_point_precise_t *out)
{
    const float r = deg * (float)M_PI / 180.0f;
    const float c = cosf(r);
    const float s = sinf(r);
    const float rx = x * c + y * s;
    const float ry = -x * s + y * c;
    out->x = (lv_value_precise_t)(PIVOT_X + rx * BIKE_SCALE);
    out->y = (lv_value_precise_t)(PIVOT_Y - ry * BIKE_SCALE);
}

static void apply_angle(float deg)
{
    for (int i = 0; i < s_shape_count; i++) {
        shape_t *shape = &s_shapes[i];
        for (int p = 0; p < shape->count; p++) {
            project(deg, shape->src[p].x, shape->src[p].y, &shape->dst[p]);
        }
        lv_line_set_points(shape->line, shape->dst, (uint32_t)shape->count);
    }
    const float r = deg * (float)M_PI / 180.0f;
    s_pointer_pts[0].x = (lv_value_precise_t)(PIVOT_X + sinf(r) * (SCALE_R_IN - 14));
    s_pointer_pts[0].y = (lv_value_precise_t)(PIVOT_Y - cosf(r) * (SCALE_R_IN - 14));
    s_pointer_pts[1].x = (lv_value_precise_t)(PIVOT_X + sinf(r) * SCALE_R_MAJOR);
    s_pointer_pts[1].y = (lv_value_precise_t)(PIVOT_Y - cosf(r) * SCALE_R_MAJOR);
    lv_line_set_points(s_pointer, s_pointer_pts, 2);
}

static lv_obj_t *make_line(lv_obj_t *parent, uint32_t color, int width);

static void create_peak_markers(lv_obj_t *screen)
{
    for (int side = 0; side < 2; side++) {
        s_peak_line[side] = make_line(screen, C_PEAK, 5);
        lv_obj_set_hidden(s_peak_line[side], true);
    }
}

static void apply_peak(int side, float magnitude)
{
    const bool show = magnitude >= PEAK_MIN_DEG;
    if (show) {
        const float r = (side == 0 ? -magnitude : magnitude) * (float)M_PI / 180.0f;
        s_peak_pts[side][0].x = (lv_value_precise_t)(PIVOT_X + sinf(r) * (SCALE_R_IN - 14));
        s_peak_pts[side][0].y = (lv_value_precise_t)(PIVOT_Y - cosf(r) * (SCALE_R_IN - 14));
        s_peak_pts[side][1].x = (lv_value_precise_t)(PIVOT_X + sinf(r) * SCALE_R_MAJOR);
        s_peak_pts[side][1].y = (lv_value_precise_t)(PIVOT_Y - cosf(r) * SCALE_R_MAJOR);
        lv_line_set_points(s_peak_line[side], s_peak_pts[side], 2);
    }
    lv_obj_set_hidden(s_peak_line[side], !show);
}

void lean_view_set_peak_context(float left_kmh, uint16_t left_rpm, int left_gear,
                                float right_kmh, uint16_t right_rpm, int right_gear)
{
    const float kmh[2] = {left_kmh, right_kmh};
    const uint16_t rpm[2] = {left_rpm, right_rpm};
    const int gear[2] = {left_gear, right_gear};
    for (int side = 0; side < 2; side++) {
        if (s_peak_context[side] == NULL) {
            continue;
        }
        char text[64] = "";
        if (s_peak_deg[side] > 0.0f) {   /* only with a shown peak */
            char speed[16];
            if (kmh[side] >= 0.0f) {
                snprintf(speed, sizeof(speed), "%d km/h", (int)lroundf(kmh[side]));
            } else {
                snprintf(speed, sizeof(speed), "-- km/h");
            }
            char engine[16];
            if (rpm[side] > 0) {
                snprintf(engine, sizeof(engine), "%u rpm", (unsigned int)rpm[side]);
            } else {
                snprintf(engine, sizeof(engine), "-- rpm");
            }
            char gear_text[24];
            if (gear[side] == 0) {
                snprintf(gear_text, sizeof(gear_text), "GEAR N");
            } else if (gear[side] > 0) {
                snprintf(gear_text, sizeof(gear_text), "GEAR %d", gear[side]);
            } else {
                snprintf(gear_text, sizeof(gear_text), "GEAR -");
            }
            snprintf(text, sizeof(text), "%s\n%s\n%s", speed, engine, gear_text);
        }
        if (strcmp(lv_label_get_text(s_peak_context[side]), text) != 0) {
            lv_label_set_text(s_peak_context[side], text);
        }
    }
}

void lean_view_set_peaks(float left_deg, float right_deg)
{
    const float peaks[2] = {left_deg, right_deg};
    for (int side = 0; side < 2; side++) {
        float magnitude = peaks[side] > SCALE_MAX_DEG ? SCALE_MAX_DEG : peaks[side];
        if (magnitude < PEAK_MIN_DEG) {
            magnitude = 0.0f;
        }
        if (fabsf(magnitude - s_peak_deg[side]) < 0.5f &&
            !(magnitude == 0.0f && s_peak_deg[side] != 0.0f)) {
            continue;
        }
        s_peak_deg[side] = magnitude;
        apply_peak(side, magnitude);
        if (s_peak_label[side] != NULL) {
            char text[16] = "";
            if (magnitude > 0.0f) {
                snprintf(text, sizeof(text), "%d°", (int)lroundf(magnitude));
            }
            lv_label_set_text(s_peak_label[side], text);
            lv_label_set_text(s_peak_caption[side],
                              magnitude > 0.0f ? (side == 0 ? "MAX L" : "MAX R") : "");
        }
    }
}

static lv_obj_t *make_line(lv_obj_t *parent, uint32_t color, int width)
{
    lv_obj_t *line = lv_line_create(parent);
    lv_obj_remove_flag(line, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_line_color(line, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_line_width(line, width, LV_PART_MAIN);
    lv_obj_set_style_line_rounded(line, true, LV_PART_MAIN);
    return line;
}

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

static void create_scale(lv_obj_t *screen)
{
    /* Ground line through the contact patch. */
    static lv_point_precise_t ground[2] = {{40, PIVOT_Y}, {760, PIVOT_Y}};
    lv_line_set_points(make_line(screen, C_LINE, 2), ground, 2);

    /* Ticks every 10 degrees, longer with a label every 30. */
    static lv_point_precise_t ticks[2 * SCALE_MAX_DEG / 10 + 1][2];
    int t = 0;
    for (int deg = -SCALE_MAX_DEG; deg <= SCALE_MAX_DEG; deg += 10, t++) {
        const float r = (float)deg * (float)M_PI / 180.0f;
        const bool major = deg % 30 == 0;
        const float r_out = major ? SCALE_R_MAJOR : SCALE_R_OUT;
        ticks[t][0].x = (lv_value_precise_t)(PIVOT_X + sinf(r) * SCALE_R_IN);
        ticks[t][0].y = (lv_value_precise_t)(PIVOT_Y - cosf(r) * SCALE_R_IN);
        ticks[t][1].x = (lv_value_precise_t)(PIVOT_X + sinf(r) * r_out);
        ticks[t][1].y = (lv_value_precise_t)(PIVOT_Y - cosf(r) * r_out);
        lv_line_set_points(make_line(screen, major ? C_MUTED : C_LINE, 2),
                           ticks[t], 2);
        if (major) {
            char text[8];
            snprintf(text, sizeof(text), "%d", deg < 0 ? -deg : deg);
            const int lx = (int)(PIVOT_X + sinf(r) * SCALE_R_LABEL);
            const int ly = (int)(PIVOT_Y - cosf(r) * SCALE_R_LABEL);
            make_text(screen, text, lx - 20, ly - 9, 40, 18,
                      &lv_font_dinish_semibold_16, C_MUTED, LV_TEXT_ALIGN_CENTER);
        }
    }
}

static void make_button(lv_obj_t *parent, int x, int y, int w, int h,
                        const char *text, lv_event_cb_t cb, intptr_t step)
{
    lv_obj_t *button = lv_obj_create(parent);
    lv_obj_remove_style_all(button);
    lv_obj_set_pos(button, x, y);
    lv_obj_set_size(button, w, h);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x15212D), LV_PART_MAIN);
    lv_obj_set_style_bg_color(button, lv_color_hex(C_ORANGE), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(button, 10, LV_PART_MAIN);
    lv_obj_set_style_border_color(button, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_set_style_border_width(button, 2, LV_PART_MAIN);
    lv_obj_add_flag(button, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(button, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(button, LV_OBJ_FLAG_GESTURE_BUBBLE);
    if (cb != NULL) {
        lv_obj_add_event_cb(button, cb, LV_EVENT_CLICKED, (void *)step);
    }
    lv_obj_t *label = make_text(button, text, 0, (h - 20) / 2 + 3, w, 20,
                                &lv_font_dinish_semibold_16, C_TEXT,
                                LV_TEXT_ALIGN_CENTER);
    (void)label;
}

static lv_obj_t *make_rect(lv_obj_t *parent, int x, int y, int w, int h,
                           uint32_t color, int radius)
{
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_pos(box, x, y);
    lv_obj_set_size(box, w, h);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(box, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(box, radius, LV_PART_MAIN);
    return box;
}

static int rpm_x(uint32_t rpm)
{
    return RPM_BAR_X + (int)((rpm * RPM_BAR_W) / RPM_BAR_MAX);
}

/* RPM bar with 0 / 4,000 / 8,000 / 10,000 marks, GEAR below it. */
static void create_rpm_bar(lv_obj_t *screen)
{
    for (int i = 0; i < RPM_SEGMENTS; i++) {
        const int x0 = RPM_BAR_X + (i * (RPM_BAR_W + RPM_BAR_GAP)) / RPM_SEGMENTS;
        const int x1 = RPM_BAR_X + ((i + 1) * (RPM_BAR_W + RPM_BAR_GAP)) / RPM_SEGMENTS -
                       RPM_BAR_GAP;
        s_rpm_segments[i] = make_rect(screen, x0, RPM_BAR_Y, x1 - x0, RPM_BAR_H,
                                      C_BAR_OFF, 3);
    }
    const uint32_t ticks[] = {0, 4000, 8000, RPM_BAR_MAX};
    for (int i = 0; i < 4; i++) {
        int x = rpm_x(ticks[i]) - 1;
        if (x < RPM_BAR_X) x = RPM_BAR_X;
        if (x > RPM_BAR_X + RPM_BAR_W - 2) x = RPM_BAR_X + RPM_BAR_W - 2;
        make_rect(screen, x, RPM_BAR_Y + RPM_BAR_H + 3, 2, 6, C_TEXT, 0);
    }
    /* Gear: big value with "GEAR" under it (88 px: digits y+3 .. y+66). */
    s_gear_value = make_text(screen, "-", RPM_BAR_X, 48, 120, 81,
                             &lv_font_dinish_bold_88, C_ORANGE, LV_TEXT_ALIGN_LEFT);
    make_text(screen, "GEAR", RPM_BAR_X, 124, 80, 24,
              &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);

    /* Speed under the buttons, right-aligned to their right edge, with
       "km/h" under it. */
    s_speed_value = make_text(screen, "--", 612, 60, 180, 81,
                              &lv_font_dinish_bold_88, C_TEXT, LV_TEXT_ALIGN_RIGHT);
    make_text(screen, "km/h", 692, 136, 100, 24,
              &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_RIGHT);
}

void lean_view_set_engine(bool rpm_valid, uint32_t rpm, bool gear_valid, int gear,
                          bool speed_valid, float kmh)
{
    if (s_gear_value == NULL) {
        return;
    }
    int lit = 0;
    if (rpm_valid) {
        if (rpm > RPM_BAR_MAX) rpm = RPM_BAR_MAX;
        lit = (int)((rpm * RPM_SEGMENTS + RPM_BAR_MAX / 2) / RPM_BAR_MAX);
    }
    if (lit != s_rpm_lit) {
        for (int i = 0; i < RPM_SEGMENTS; i++) {
            const bool on = i < lit;
            if (s_rpm_lit < 0 || (i < s_rpm_lit) != on) {
                const uint32_t c = !on ? C_BAR_OFF : i < 10 ? C_GREEN : i < 14 ? C_YELLOW : C_RED;
                lv_obj_set_style_bg_color(s_rpm_segments[i], lv_color_hex(c), LV_PART_MAIN);
            }
        }
        s_rpm_lit = lit;
    }

    const int shown = gear_valid && gear >= 0 && gear <= 6 ? gear : -1;
    if (shown != s_gear_shown) {
        s_gear_shown = shown;
        char text[8];
        if (shown < 0) {
            snprintf(text, sizeof(text), "-");
        } else if (shown == 0) {
            snprintf(text, sizeof(text), "N");
        } else {
            snprintf(text, sizeof(text), "%d", shown);
        }
        lv_label_set_text(s_gear_value, text);
        /* Neutral in green, like the main screen. */
        lv_obj_set_style_text_color(s_gear_value,
                                    lv_color_hex(shown == 0 ? C_GREEN : C_ORANGE),
                                    LV_PART_MAIN);
    }

    const int speed = speed_valid ? (int)lroundf(kmh < 0.0f ? 0.0f : kmh) : -1;
    if (speed != s_speed_shown) {
        s_speed_shown = speed;
        char text[12];
        if (speed < 0) {
            snprintf(text, sizeof(text), "--");
        } else {
            snprintf(text, sizeof(text), "%d", speed);
        }
        lv_label_set_text(s_speed_value, text);
    }
}

lv_obj_t *lean_view_create(lv_event_cb_t gesture_cb, lv_event_cb_t cal_cb)
{
    lv_obj_t *screen = lv_obj_create(NULL);
    lv_obj_remove_style_all(screen);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(screen, lv_color_hex(C_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN);

    create_scale(screen);

    create_peak_markers(screen);

    /* Peak lean numbers either side of the bike, level with the
       silencer; created before the outline so the bike draws over them. */
    /* Speed, RPM and gear at the peak, three lines above the caption. */
    s_peak_context[0] = make_text(screen, "", 30, 257, 210, 72,
                                  &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_RIGHT);
    s_peak_context[1] = make_text(screen, "", 560, 257, 210, 72,
                                  &lv_font_dinish_semibold_20, C_MUTED, LV_TEXT_ALIGN_LEFT);
    s_peak_caption[0] = make_text(screen, "", 30, 331, 210, 24,
                                  &lv_font_dinish_semibold_20, C_ORANGE, LV_TEXT_ALIGN_RIGHT);
    s_peak_label[0] = make_text(screen, "", 30, 355, 210, 81,
                                &lv_font_dinish_bold_88, C_MUTED, LV_TEXT_ALIGN_RIGHT);
    s_peak_caption[1] = make_text(screen, "", 560, 331, 210, 24,
                                  &lv_font_dinish_semibold_20, C_ORANGE, LV_TEXT_ALIGN_LEFT);
    s_peak_label[1] = make_text(screen, "", 560, 355, 210, 81,
                                &lv_font_dinish_bold_88, C_MUTED, LV_TEXT_ALIGN_LEFT);

    build_outline();
    for (int i = 0; i < s_shape_count; i++) {
        s_shapes[i].line = make_line(screen, s_shapes[i].color, s_shapes[i].width);
    }
    s_pointer = make_line(screen, C_ORANGE, 5);

    create_rpm_bar(screen);

    /* Status / calibration hint: one line under the ground line. */
    s_status = make_text(screen, "", 16, 456, 768, 22,
                         &lv_font_dinish_semibold_16, C_MUTED, LV_TEXT_ALIGN_LEFT);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_DOT);

    /* Gesture catcher below the header. */
    lv_obj_t *catcher = lv_obj_create(screen);
    lv_obj_remove_style_all(catcher);
    lv_obj_set_pos(catcher, 0, 36);
    lv_obj_set_size(catcher, 800, 444);
    lv_obj_add_flag(catcher, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(catcher, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(catcher, LV_OBJ_FLAG_GESTURE_BUBBLE);
    if (gesture_cb != NULL) {
        lv_obj_add_event_cb(catcher, gesture_cb, LV_EVENT_GESTURE, NULL);
    }

    /* IMU calibration buttons (above the catcher), top right. The user
       data is the step: 1 = upright, 2 = leaned right. */
    make_button(screen, 560, 8, 112, 40, "UPRIGHT", cal_cb, 1);
    make_button(screen, 680, 8, 112, 40, "LEAN R", cal_cb, 2);
    make_button(screen, 440, 8, 112, 40, "MAX RESET", cal_cb, 3);

    lean_view_set(false, 0.0f);
    return screen;
}

void lean_view_set(bool valid, float deg)
{
    if (s_pointer == NULL) {
        return;
    }
    if (!valid) {
        deg = 0.0f;
    }
    if (deg > SCALE_MAX_DEG) {
        deg = SCALE_MAX_DEG;
    } else if (deg < -SCALE_MAX_DEG) {
        deg = -SCALE_MAX_DEG;
    }
    /* Redraw only on a visible change (0.5 degree). */
    if ((int)valid == s_shown_valid && !isnan(s_shown_deg) &&
        fabsf(deg - s_shown_deg) < 0.5f) {
        return;
    }
    s_shown_valid = valid;
    s_shown_deg = deg;

    apply_angle(deg);
    lv_obj_set_hidden(s_pointer, !valid);
}

void lean_view_set_status(const char *text)
{
    if (s_status != NULL && strcmp(lv_label_get_text(s_status), text) != 0) {
        lv_label_set_text(s_status, text);
    }
}
