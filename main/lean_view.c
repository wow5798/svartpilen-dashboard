#include "lean_view.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>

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

#define C_BG       0x080E15
#define C_TEXT     0xF4F6F8
#define C_MUTED    0xAAB5C1
#define C_LINE     0x40505F
#define C_ORANGE   0xF58212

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

static lv_obj_t *s_value;
static lv_obj_t *s_side;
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

/* Slim rear view of the Svartpilen 701 (roughly 0.4 unit per mm): block
   tread tyre, swingarm-mounted plate holder with indicators, narrow tail
   and seat, angular tank with flared side covers, slightly raised wide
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

    /* Tyre and its tread blocks. */
    add_oval(0, 130, 30, 130, 3.2f, TYRE_POINTS, false);
    for (int y = 40; y < 230; y += 22) {
        const pt_t knob[] = {{30, (float)y}, {36, (float)(y + 6)}};
        add_poly_c(knob, 2, false, true, C_MUTED, 2);
    }

    /* Axle and swingarm ends. */
    static const pt_t axle[] = {{-46, 130}, {46, 130}};
    ADD_POLY(axle, false, false);
    static const pt_t swingarm[] = {{36, 122}, {44, 122}, {44, 140}, {36, 140}};
    ADD_POLY(swingarm, true, true);

    /* Silencer, low on the right. */
    add_oval(68, 104, 22, 16, 2.0f, 18, false);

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

    /* Risers and a slightly raised, wide handlebar; grips, round
       mirrors. */
    static const pt_t riser[] = {{20, 426}, {20, 438}};
    ADD_POLY(riser, false, true);
    static const pt_t bar[] = {
        {-152, 474}, {-124, 468}, {-96, 458}, {-52, 442}, {-30, 438},
        {30, 438}, {52, 442}, {96, 458}, {124, 468}, {152, 474},
    };
    ADD_POLY(bar, false, false);
    static const pt_t grip[] = {{124, 468}, {152, 474}};
    add_poly_c(grip, 2, false, true, C_TEXT, 5);
    static const pt_t stalk[] = {{100, 460}, {110, 494}};
    ADD_POLY(stalk, false, true);
    add_oval(114, 506, 13, 13, 2.0f, 16, true);

    /* Round meter sitting on the bar clamp, its display ring inside. */
    add_oval(0, 456, 17, 17, 2.0f, 24, false);
    add_oval(0, 456, 11, 11, 2.0f, 20, false);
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

lv_obj_t *lean_view_create(lv_event_cb_t gesture_cb)
{
    lv_obj_t *screen = lv_obj_create(NULL);
    lv_obj_remove_style_all(screen);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(screen, lv_color_hex(C_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN);

    make_text(screen, "LEAN ANGLE", 16, 8, 300, 26,
              &lv_font_dinish_semibold_20, C_TEXT, LV_TEXT_ALIGN_LEFT);

    create_scale(screen);

    build_outline();
    for (int i = 0; i < s_shape_count; i++) {
        s_shapes[i].line = make_line(screen, s_shapes[i].color, s_shapes[i].width);
    }
    s_pointer = make_line(screen, C_ORANGE, 5);

    /* Angle readout, left of the bike. */
    s_value = make_text(screen, "--°", 16, 150, 200, 48,
                        &lv_font_dinish_semibold_40, C_TEXT, LV_TEXT_ALIGN_LEFT);
    s_side = make_text(screen, "", 16, 200, 200, 24,
                       &lv_font_dinish_semibold_20, C_ORANGE, LV_TEXT_ALIGN_LEFT);
    s_status = make_text(screen, "", 16, 100, 260, 20,
                         &lv_font_dinish_semibold_16, C_MUTED, LV_TEXT_ALIGN_LEFT);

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

    lean_view_set(false, 0.0f);
    return screen;
}

void lean_view_set(bool valid, float deg)
{
    if (s_value == NULL) {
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

    if (valid) {
        char text[16];
        const int whole = (int)lroundf(fabsf(deg));
        snprintf(text, sizeof(text), "%d°", whole);
        lv_label_set_text(s_value, text);
        lv_label_set_text(s_side, whole == 0 ? "" : deg > 0 ? "RIGHT" : "LEFT");
        lv_label_set_text(s_status, "");
    } else {
        lv_label_set_text(s_value, "--°");
        lv_label_set_text(s_side, "");
        lv_label_set_text(s_status, "NO LEAN DATA YET");
    }
}

/* Raw mode: tilts the drawing by lean_raw at a provisional
   LEAN_RAW_DEG_PER_COUNT and shows the raw numbers instead of degrees.
   Meaning, sign and scale of the 0x12B fields are unconfirmed. */
#define LEAN_RAW_DEG_PER_COUNT 0.1f

void lean_view_set_raw(bool valid, int lean_raw, int tilt_raw)
{
    static int shown_lean = INT32_MIN;
    static int shown_tilt = INT32_MIN;
    static int shown_valid = -1;
    if (s_value == NULL) {
        return;
    }
    if ((int)valid == shown_valid && lean_raw == shown_lean &&
        tilt_raw == shown_tilt) {
        return;
    }
    shown_valid = valid;
    shown_lean = lean_raw;
    shown_tilt = tilt_raw;

    float deg = valid ? (float)lean_raw * LEAN_RAW_DEG_PER_COUNT : 0.0f;
    if (deg > SCALE_MAX_DEG) {
        deg = SCALE_MAX_DEG;
    } else if (deg < -SCALE_MAX_DEG) {
        deg = -SCALE_MAX_DEG;
    }
    if (isnan(s_shown_deg) || fabsf(deg - s_shown_deg) >= 0.5f ||
        (int)valid != s_shown_valid) {
        s_shown_deg = deg;
        s_shown_valid = valid;
        apply_angle(deg);
        lv_obj_set_hidden(s_pointer, !valid);
    }

    if (valid) {
        char text[40];
        snprintf(text, sizeof(text), "%d", lean_raw);
        lv_label_set_text(s_value, text);
        lv_label_set_text(s_side, "LEAN RAW");
        snprintf(text, sizeof(text), "TILT RAW %d  (x0.1 DEG?)", tilt_raw);
        lv_label_set_text(s_status, text);
    } else {
        lv_label_set_text(s_value, "--");
        lv_label_set_text(s_side, "LEAN RAW");
        lv_label_set_text(s_status, "NO 0x12B FRAMES");
    }
}
