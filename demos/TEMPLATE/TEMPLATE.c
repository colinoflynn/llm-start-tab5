/*
 * TEMPLATE: copy this folder to demos/<your_demo_name>/ and follow
 * docs/adding-a-demo.md. Rename this file, the SRCS entry in CMakeLists.txt and
 * the first argument of TAB5_DEMO(...) to the folder name.
 *
 * This template shows a counter that a button increments and an lv_timer that
 * updates a label every second: the two most common patterns.
 */
#include <string.h>
#include "esp_log.h"
#include "tab5.h"

static const char *TAG = "TEMPLATE";

/* Everything start() creates goes in here, so stop() can find it and the next
 * start() begins clean (the demo can be opened and closed many times). */
static struct {
    lv_obj_t *label;
    lv_timer_t *timer;
    int count;
    int seconds;
} s;

static void button_clicked(lv_event_t *e)
{
    s.count++;
    lv_label_set_text_fmt(s.label, "Pressed %d times, open for %d s", s.count, s.seconds);
}

static void every_second(lv_timer_t *t)       /* runs inside LVGL: lock already held */
{
    s.seconds++;
    lv_label_set_text_fmt(s.label, "Pressed %d times, open for %d s", s.count, s.seconds);
}

static void template_start(lv_obj_t *screen)  /* display lock held */
{
    memset(&s, 0, sizeof(s));
    ESP_LOGI(TAG, "start");

    lv_obj_t *btn = lv_button_create(screen);
    lv_obj_set_size(btn, 300, 100);
    lv_obj_align(btn, LV_ALIGN_CENTER, 0, -80);
    lv_obj_add_event_cb(btn, button_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl = lv_label_create(btn);
    lv_label_set_text(bl, "Press me");
    lv_obj_center(bl);

    s.label = lv_label_create(screen);
    lv_label_set_text(s.label, "Pressed 0 times");
    lv_obj_align(s.label, LV_ALIGN_CENTER, 0, 60);

    s.timer = lv_timer_create(every_second, 1000, NULL);
}

static void template_stop(void)               /* display lock NOT held */
{
    ESP_LOGI(TAG, "stop");
    tab5_lock(-1);
    lv_timer_delete(s.timer);                 /* timers are not deleted with the screen */
    tab5_unlock();
    /* free() buffers, stop tasks, remove Wi-Fi listeners here. LVGL objects are
     * deleted by the framework after this returns. */
}

TAB5_DEMO(TEMPLATE,
          .title = "Template",
          .description = "Copy me: a button, a counter and a timer.",
          .start = template_start,
          .stop = template_stop);
