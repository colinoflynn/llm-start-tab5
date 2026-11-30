/*
 * imu_level: the motion sensor (IMU) as three small tools.
 *   - a bubble level: lay the Tab5 on a table; the bubble floats to the
 *     higher side and the numbers say how many degrees it is off
 *   - shake detection: shake the tablet and the colour changes
 *   - auto-rotation: hold it upright, sideways or upside down and the text
 *     panel turns so it stays readable
 *
 * The sensor is read by common/tab5_imu (tab5_imu_read() gives the latest
 * values in screen axes); this file only turns numbers into pictures.
 * Everything runs in one lv_timer, 50 times a second.
 */
#include <math.h>
#include <string.h>
#include "esp_log.h"
#include "tab5.h"
#include "tab5_imu.h"

static const char *TAG = "imu_level";

#define DIAL 540            /* diameter of the level's circle, pixels */
#define BUBBLE 70           /* diameter of the bubble */
#define PANEL 440           /* the rotating text panel is a square this big */
#define FULL_SCALE_DEG 20.0f   /* bubble touches the rim at this tilt */

static const uint32_t COLOURS[] = { 0x00bfa5, 0xff6d00, 0xd500f9, 0x2979ff, 0xffd600, 0xff1744 };
#define NCOLOURS (int)(sizeof(COLOURS) / sizeof(COLOURS[0]))

static struct {
    lv_obj_t *dial, *bubble, *panel;
    lv_obj_t *angles, *level_msg, *shake_msg, *orient_msg, *status;
    lv_timer_t *timer;
    bool imu_on;
    float fx, fy;                   /* smoothed tilt (sin of the angle) */
    int colour;
    int shakes;
    int64_t peak_t[3];              /* times of the last three strong jolts */
    int64_t last_peak, last_shake;
    int orient;                     /* 0 upright, 1 right edge up, 2 upside down, 3 left edge up */
    int cand, cand_n;               /* orientation candidate and how long it has been seen */
} s;

static const char *const ORIENT_NAMES[] = {
    "upright", "right edge up", "upside down", "left edge up",
};

static void set_colour(int i)
{
    lv_obj_set_style_bg_color(s.bubble, lv_color_hex(COLOURS[i]), 0);
    lv_obj_set_style_border_color(s.dial, lv_color_hex(COLOURS[i]), 0);
    lv_obj_set_style_border_color(s.panel, lv_color_hex(COLOURS[i]), 0);
}

/* A shake = three strong jolts (more than 1.8 g in total) within 0.8 s. */
static void check_shake(const tab5_imu_sample_t *v)
{
    float g = sqrtf(v->ax * v->ax + v->ay * v->ay + v->az * v->az);
    int64_t now = v->t_us;
    if (g > 1.8f && now - s.last_peak > 60000) {      /* one jolt counts once */
        s.last_peak = now;
        s.peak_t[0] = s.peak_t[1];
        s.peak_t[1] = s.peak_t[2];
        s.peak_t[2] = now;
        if (s.peak_t[0] && now - s.peak_t[0] < 800000 && now - s.last_shake > 1000000) {
            s.last_shake = now;
            s.shakes++;
            s.colour = (s.colour + 1) % NCOLOURS;
            set_colour(s.colour);
            lv_label_set_text_fmt(s.shake_msg, "Shakes: %d  (shake again for a new colour)", s.shakes);
            ESP_LOGI(TAG, "shake %d", s.shakes);
        }
    }
}

/* Which way is up? Only decide when the tablet is held fairly upright (not
 * flat on the table) and the same answer has been seen for 0.3 s. */
static void check_orientation(const tab5_imu_sample_t *v)
{
    /* At rest the sensor feels gravity as an "upward" push: held upright in
     * portrait, that push points to the top edge, which is -y on screen. */
    float up_x = v->ax, up_y = v->ay;
    if (fabsf(v->az) > 0.75f || up_x * up_x + up_y * up_y < 0.25f) {
        s.cand_n = 0;
        return;    /* lying (nearly) flat: keep the current orientation */
    }
    int c;
    if (fabsf(up_y) > fabsf(up_x)) {
        c = up_y < 0 ? 0 : 2;
    } else {
        c = up_x > 0 ? 1 : 3;      /* right edge (+x) or left edge pointing up */
    }
    if (c == s.orient) {
        s.cand_n = 0;
        return;
    }
    if (c != s.cand) {
        s.cand = c;
        s.cand_n = 0;
    }
    if (++s.cand_n >= 15) {        /* 15 x 20 ms */
        s.orient = c;
        s.cand_n = 0;
        /* turn the panel so its text reads upright for the person holding it
         * (LVGL angles are in 0.1 degree steps, clockwise) */
        lv_obj_set_style_transform_rotation(s.panel, 900 * c, 0);
        lv_label_set_text_fmt(s.orient_msg, "Text turned for: %s", ORIENT_NAMES[c]);
        ESP_LOGI(TAG, "orientation %s", ORIENT_NAMES[c]);
    }
}

static void tick(lv_timer_t *t)
{
    tab5_imu_sample_t v;
    if (!tab5_imu_read(&v)) {
        lv_label_set_text(s.status, "Waiting for the motion sensor...");
        return;
    }
    /* Smooth the bubble a little so it glides instead of jittering. */
    s.fx += 0.25f * (v.tilt_x - s.fx);
    s.fy += 0.25f * (v.tilt_y - s.fy);
    float deg_x = asinf(s.fx) * 57.2958f, deg_y = asinf(s.fy) * 57.2958f;

    /* The bubble rises to the HIGH side, the opposite of where a ball would roll. */
    float r = (DIAL - BUBBLE) / 2.0f;
    float bx = -deg_x / FULL_SCALE_DEG, by = -deg_y / FULL_SCALE_DEG;
    float len = sqrtf(bx * bx + by * by);
    if (len > 1) {
        bx /= len;
        by /= len;
    }
    lv_obj_align(s.bubble, LV_ALIGN_CENTER, (int)(bx * r), (int)(by * r));

    lv_label_set_text_fmt(s.angles, "Left-right  %+5.1f\xc2\xb0\nTop-bottom  %+5.1f\xc2\xb0",
                          (double)deg_x, (double)deg_y);
    bool flat = fabsf(v.az) > 0.5f;
    if (!flat) {
        lv_label_set_text(s.level_msg, "Lay me flat for the level");
    } else if (fabsf(deg_x) < 1.0f && fabsf(deg_y) < 1.0f) {
        lv_label_set_text(s.level_msg, LV_SYMBOL_OK " Level!");
    } else {
        /* name the high side (where the bubble is): that side has to come down */
        lv_label_set_text_fmt(s.level_msg, "Lower the %s%s%s side",
                              fabsf(deg_y) >= 1.0f ? (deg_y < 0 ? "bottom" : "top") : "",
                              fabsf(deg_y) >= 1.0f && fabsf(deg_x) >= 1.0f ? "-" : "",
                              fabsf(deg_x) >= 1.0f ? (deg_x < 0 ? "right" : "left") : "");
    }
    check_shake(&v);
    check_orientation(&v);
    lv_label_set_text_fmt(s.status, "a = %+.2f %+.2f %+.2f g    rotation %+4.0f %+4.0f %+4.0f \xc2\xb0/s",
                          (double)v.ax, (double)v.ay, (double)v.az, (double)v.gx, (double)v.gy, (double)v.gz);
}

static lv_obj_t *ring(lv_obj_t *parent, int d, int width, uint32_t colour)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, d, d);
    lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(o, width, 0);
    lv_obj_set_style_border_color(o, lv_color_hex(colour), 0);
    lv_obj_center(o);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    return o;
}

static lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_label_set_text(l, text);
    return l;
}

static void level_start(lv_obj_t *screen)
{
    memset(&s, 0, sizeof(s));
    s.imu_on = tab5_imu_start(100) == ESP_OK;
    lv_obj_update_layout(screen);
    int h = lv_obj_get_height(screen);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    /* The level: a circle with rings every 5 degrees and a cross in the middle. */
    s.dial = lv_obj_create(screen);
    lv_obj_remove_style_all(s.dial);
    lv_obj_set_size(s.dial, DIAL, DIAL);
    lv_obj_set_style_radius(s.dial, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s.dial, lv_color_hex(0x10241f), 0);
    lv_obj_set_style_bg_opa(s.dial, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s.dial, 6, 0);
    lv_obj_align(s.dial, LV_ALIGN_TOP_MID, 0, 24);
    lv_obj_remove_flag(s.dial, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    for (int deg = 5; deg < FULL_SCALE_DEG; deg += 5) {
        ring(s.dial, BUBBLE + (int)((DIAL - BUBBLE) * deg / FULL_SCALE_DEG), 2, 0x37474f);
    }
    ring(s.dial, BUBBLE + 8, 3, 0x90a4ae);             /* "level" target */
    lv_obj_t *hl = lv_obj_create(s.dial), *vl = lv_obj_create(s.dial);
    lv_obj_remove_style_all(hl);
    lv_obj_remove_style_all(vl);
    lv_obj_set_size(hl, DIAL - 40, 2);
    lv_obj_set_size(vl, 2, DIAL - 40);
    lv_obj_set_style_bg_opa(hl, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_opa(vl, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(hl, lv_color_hex(0x37474f), 0);
    lv_obj_set_style_bg_color(vl, lv_color_hex(0x37474f), 0);
    lv_obj_center(hl);
    lv_obj_center(vl);

    s.bubble = lv_obj_create(s.dial);
    lv_obj_remove_style_all(s.bubble);
    lv_obj_set_size(s.bubble, BUBBLE, BUBBLE);
    lv_obj_set_style_radius(s.bubble, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s.bubble, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s.bubble, 3, 0);
    lv_obj_set_style_border_color(s.bubble, lv_color_white(), 0);
    lv_obj_center(s.bubble);

    /* The text panel: a square, so it fits the same space at any rotation. */
    s.panel = lv_obj_create(screen);
    lv_obj_set_size(s.panel, PANEL, PANEL);
    lv_obj_align(s.panel, LV_ALIGN_TOP_MID, 0, 24 + DIAL + 24);
    lv_obj_set_style_border_width(s.panel, 4, 0);
    lv_obj_set_style_radius(s.panel, 24, 0);
    lv_obj_set_style_transform_pivot_x(s.panel, PANEL / 2, 0);
    lv_obj_set_style_transform_pivot_y(s.panel, PANEL / 2, 0);
    lv_obj_remove_flag(s.panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(s.panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s.panel, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    s.angles = label(s.panel, &lv_font_montserrat_40, "");
    lv_obj_set_style_text_align(s.angles, LV_TEXT_ALIGN_CENTER, 0);
    s.level_msg = label(s.panel, &lv_font_montserrat_28, "");
    s.shake_msg = label(s.panel, &lv_font_montserrat_20, "Shake me to change the colour");
    s.orient_msg = label(s.panel, &lv_font_montserrat_20, "Text turned for: upright");
    lv_obj_set_width(s.shake_msg, PANEL - 40);
    lv_obj_set_width(s.level_msg, PANEL - 40);
    lv_obj_set_style_text_align(s.level_msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s.level_msg, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_align(s.shake_msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s.shake_msg, LV_LABEL_LONG_MODE_WRAP);

    s.status = label(screen, &lv_font_montserrat_16, "");
    lv_obj_set_style_text_color(s.status, lv_color_hex(0x90a4ae), 0);
    lv_obj_align(s.status, LV_ALIGN_TOP_MID, 0, h - 40 > 24 + DIAL + 24 + PANEL + 10 ? h - 40 : 24 + DIAL + 24 + PANEL + 10);

    set_colour(0);
    if (!s.imu_on) {
        lv_label_set_text(s.status, "Motion sensor could not be started (see the log)");
    }
    s.timer = lv_timer_create(tick, 20, NULL);
}

static void level_stop(void)
{
    tab5_lock(-1);
    if (s.timer) {
        lv_timer_delete(s.timer);
        s.timer = NULL;
    }
    tab5_unlock();
    if (s.imu_on) {
        tab5_imu_stop();
        s.imu_on = false;
    }
}

TAB5_DEMO(imu_level,
          .title = "Level & Motion",
          .description = "Bubble level, shake to change colour, turns with the tablet.",
          .icon = LV_SYMBOL_GPS,
          .order = 30,
          .group = "Start here",
          .start = level_start,
          .stop = level_stop);
