/*
 * hello_touch: the smallest "it reacts to me" demo.
 *   - three buttons that count presses and pick the pen colour
 *   - a slider that sets the screen brightness
 *   - a drawing area that follows every finger at once (multi-touch)
 *
 * Shows the demo lifecycle: start() builds the UI, stop() undoes what start()
 * made that the framework does not clean up itself (timer, pixel buffer,
 * brightness).
 */
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "tab5.h"

static const char *TAG = "hello_touch";

#define CANVAS_W 680
#define CANVAS_H 760

/* Everything start() creates lives in this struct, so stop() can find it and
 * a second start() begins from a clean slate. */
static struct {
    lv_obj_t *count_label;
    lv_obj_t *bright_label;
    lv_obj_t *finger_label;
    lv_obj_t *canvas;
    uint16_t *pixels;            /* canvas memory (RGB565), in PSRAM */
    lv_timer_t *timer;
    int presses;
    int saved_brightness;
    uint16_t pen;                /* RGB565 colour of finger 0 */
    struct { bool down; int16_t x, y; } last[TAB5_TOUCH_MAX];
} s;

static uint16_t rgb565(uint32_t hex)
{
    return lv_color_to_u16(lv_color_hex(hex));
}

static const uint32_t PEN_COLOURS[] = { 0xff5252, 0x69f0ae, 0x40c4ff };
static const uint32_t FINGER_COLOURS[] = { 0, 0xffd740, 0xe040fb, 0xffffff, 0xff9100 };

static void stamp(int cx, int cy, int r, uint16_t c)
{
    for (int y = cy - r; y <= cy + r; y++) {
        if (y < 0 || y >= CANVAS_H) {
            continue;
        }
        for (int x = cx - r; x <= cx + r; x++) {
            if (x >= 0 && x < CANVAS_W && (x - cx) * (x - cx) + (y - cy) * (y - cy) <= r * r) {
                s.pixels[y * CANVAS_W + x] = c;
            }
        }
    }
}

/* Runs inside LVGL every 15 ms: read all fingers and paint them. */
static void draw_timer(lv_timer_t *t)
{
    tab5_touch_point_t pts[TAB5_TOUCH_MAX];
    int n = tab5_touch_read(pts, TAB5_TOUCH_MAX);

    lv_area_t a;
    lv_obj_get_coords(s.canvas, &a);
    bool seen[TAB5_TOUCH_MAX] = { 0 };
    bool changed = false;

    for (int i = 0; i < n; i++) {
        int id = pts[i].id % TAB5_TOUCH_MAX;
        int x = pts[i].x - a.x1, y = pts[i].y - a.y1;
        if (x < 0 || y < 0 || x >= CANVAS_W || y >= CANVAS_H) {
            continue;
        }
        uint16_t c = id == 0 ? s.pen : rgb565(FINGER_COLOURS[id]);
        /* Join to the previous position so fast strokes have no gaps. */
        int x0 = s.last[id].down ? s.last[id].x : x, y0 = s.last[id].down ? s.last[id].y : y;
        int steps = abs(x - x0) > abs(y - y0) ? abs(x - x0) : abs(y - y0);
        steps = steps / 3 + 1;
        for (int k = 1; k <= steps; k++) {
            stamp(x0 + (x - x0) * k / steps, y0 + (y - y0) * k / steps, 9, c);
        }
        s.last[id].down = true;
        s.last[id].x = x;
        s.last[id].y = y;
        seen[id] = true;
        changed = true;
    }
    for (int id = 0; id < TAB5_TOUCH_MAX; id++) {
        if (!seen[id]) {
            s.last[id].down = false;
        }
    }
    if (changed) {
        lv_obj_invalidate(s.canvas);
    }
    lv_label_set_text_fmt(s.finger_label, "Fingers on the drawing area: %d", n);
}

static void colour_clicked(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    s.pen = rgb565(PEN_COLOURS[i]);
    s.presses++;
    lv_label_set_text_fmt(s.count_label, "Buttons pressed: %d", s.presses);
}

static void clear_clicked(lv_event_t *e)
{
    memset(s.pixels, 0, CANVAS_W * CANVAS_H * 2);
    lv_obj_invalidate(s.canvas);
}

static void slider_changed(lv_event_t *e)
{
    int v = lv_slider_get_value(lv_event_get_target(e));
    tab5_backlight_set(v);
    lv_label_set_text_fmt(s.bright_label, "Brightness: %d %%", v);
}

static lv_obj_t *make_button(lv_obj_t *parent, const char *text, uint32_t colour, lv_event_cb_t cb, void *arg)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, 150, 80);
    lv_obj_set_style_bg_color(b, lv_color_hex(colour), 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, arg);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(l, lv_color_black(), 0);
    lv_obj_center(l);
    return b;
}

static void hello_start(lv_obj_t *screen)
{
    memset(&s, 0, sizeof(s));
    s.saved_brightness = tab5_backlight_get();
    s.pen = rgb565(PEN_COLOURS[0]);

    lv_obj_t *title = lv_label_create(screen);
    lv_label_set_text(title, "Hello, touch!");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_40, 0);
    lv_obj_set_pos(title, 20, 16);

    s.count_label = lv_label_create(screen);
    lv_label_set_text(s.count_label, "Buttons pressed: 0");
    lv_obj_set_pos(s.count_label, 20, 72);

    /* Row of buttons: they also choose the colour of the first finger. */
    static const char *names[] = { "Red", "Green", "Blue" };
    for (int i = 0; i < 3; i++) {
        lv_obj_t *b = make_button(screen, names[i], PEN_COLOURS[i], colour_clicked, (void *)(intptr_t)i);
        lv_obj_set_pos(b, 20 + i * 170, 112);
    }
    lv_obj_t *clr = make_button(screen, "Clear", 0xb0bec5, clear_clicked, NULL);
    lv_obj_set_pos(clr, 550, 112);

    /* Brightness slider. */
    s.bright_label = lv_label_create(screen);
    lv_label_set_text_fmt(s.bright_label, "Brightness: %d %%", s.saved_brightness);
    lv_obj_set_pos(s.bright_label, 20, 214);
    lv_obj_t *slider = lv_slider_create(screen);
    lv_obj_set_size(slider, 640, 30);
    lv_obj_set_pos(slider, 40, 262);
    lv_slider_set_range(slider, 5, 100);
    lv_slider_set_value(slider, s.saved_brightness, LV_ANIM_OFF);
    lv_obj_set_ext_click_area(slider, 20);
    lv_obj_add_event_cb(slider, slider_changed, LV_EVENT_VALUE_CHANGED, NULL);

    s.finger_label = lv_label_create(screen);
    lv_label_set_text(s.finger_label, "Draw below with one or more fingers");
    lv_obj_set_pos(s.finger_label, 20, 320);

    /* Drawing area: an LVGL canvas over our own pixel buffer in PSRAM. */
    s.pixels = heap_caps_calloc(CANVAS_W * CANVAS_H, 2, MALLOC_CAP_SPIRAM);
    if (!s.pixels) {
        ESP_LOGE(TAG, "no memory for the canvas");
        return;
    }
    s.canvas = lv_canvas_create(screen);
    lv_canvas_set_buffer(s.canvas, s.pixels, CANVAS_W, CANVAS_H, LV_COLOR_FORMAT_RGB565);
    lv_obj_set_pos(s.canvas, 20, 370);
    lv_obj_set_style_outline_width(s.canvas, 2, 0);
    lv_obj_set_style_outline_color(s.canvas, lv_color_hex(0x455a64), 0);

    s.timer = lv_timer_create(draw_timer, 15, NULL);
}

static void hello_stop(void)
{
    tab5_lock(-1);
    if (s.timer) {
        lv_timer_delete(s.timer);
        s.timer = NULL;
    }
    tab5_unlock();
    free(s.pixels);              /* safe: our screen is no longer drawn */
    s.pixels = NULL;
    tab5_backlight_set(s.saved_brightness);
}

TAB5_DEMO(hello_touch,
          .title = "Hello Touch",
          .description = "Buttons, a brightness slider and multi-finger drawing.",
          .icon = LV_SYMBOL_EDIT,
          .order = 10,
          .group = "Start here",
          .start = hello_start,
          .stop = hello_stop);
