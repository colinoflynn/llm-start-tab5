/*
 * wifi_clock: get online and show the time from the internet.
 *   - big clock, date and time zone (pick yours from the list; it is remembered)
 *   - where the time comes from: internet (SNTP), the battery-backed RTC, or not set
 *   - the shared Wi-Fi picker: scan, choose a network, type the password
 *
 * The Wi-Fi part is one call (tab5_wifi_picker_create); connecting, keeping the
 * connection and setting the clock happen in common/tab5_wifi.
 */
#include <string.h>
#include <time.h>
#include "tab5.h"
#include "tab5_wifi.h"

static struct {
    lv_obj_t *clock, *date, *source, *tz_dd;
    lv_timer_t *timer;
} s;

/* A few common time zones (POSIX TZ strings). Add yours. The first one is the
 * factory default (TAB5_DEFAULT_TZ in tab5.h): Halifax, Nova Scotia, Canada. */
static const struct { const char *name, *tz; } ZONES[] = {
    { "Halifax, NS (Canada)", TAB5_DEFAULT_TZ },
    { "UTC", "UTC0" },
    { "London (UK)", "GMT0BST,M3.5.0/1,M10.5.0" },
    { "Berlin / Paris / Madrid", "CET-1CEST,M3.5.0,M10.5.0/3" },
    { "Helsinki / Athens", "EET-2EEST,M3.5.0/3,M10.5.0/4" },
    { "New York", "EST5EDT,M3.2.0,M11.1.0" },
    { "Chicago", "CST6CDT,M3.2.0,M11.1.0" },
    { "Los Angeles", "PST8PDT,M3.2.0,M11.1.0" },
    { "India", "IST-5:30" },
    { "Shanghai / Singapore", "CST-8" },
    { "Tokyo", "JST-9" },
    { "Sydney (Australia)", "AEST-10AEDT,M10.1.0,M4.1.0/3" },
};
#define NZONES (sizeof(ZONES) / sizeof(ZONES[0]))

static void tick(lv_timer_t *t)
{
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    char buf[64];
    if (tab5_time_valid()) {
        strftime(buf, sizeof(buf), "%H:%M:%S", &lt);
        lv_label_set_text(s.clock, buf);
        strftime(buf, sizeof(buf), "%A, %d %B %Y", &lt);
        lv_label_set_text(s.date, buf);
    } else {
        lv_label_set_text(s.clock, "--:--:--");
        lv_label_set_text(s.date, "Clock not set yet: connect to Wi-Fi below");
    }
    const char *src = tab5_time_synced() ? "internet time (SNTP), saved to the RTC"
                    : tab5_time_valid() ? "the Tab5's battery-backed clock (RTC)"
                    : "not set";
    lv_label_set_text_fmt(s.source, "Time source: %s", src);
}

static void tz_changed(lv_event_t *e)
{
    int i = lv_dropdown_get_selected(lv_event_get_target(e));
    if (i >= (int)NZONES) {
        return;    /* "Other": a zone set with the tz command, not in the list */
    }
    tab5_time_set_timezone(ZONES[i].tz, true);
    tick(NULL);
}

static void clock_start(lv_obj_t *screen)
{
    memset(&s, 0, sizeof(s));

    s.clock = lv_label_create(screen);
    lv_obj_set_style_text_font(s.clock, &lv_font_montserrat_48, 0);
    lv_obj_set_style_transform_scale(s.clock, 512, 0);    /* 2x: 96 px tall digits */
    lv_obj_set_style_transform_pivot_x(s.clock, lv_pct(50), 0);
    lv_obj_set_style_transform_pivot_y(s.clock, lv_pct(50), 0);
    lv_obj_align(s.clock, LV_ALIGN_TOP_MID, 0, 70);

    s.date = lv_label_create(screen);
    lv_obj_set_style_text_font(s.date, &lv_font_montserrat_28, 0);
    lv_obj_align(s.date, LV_ALIGN_TOP_MID, 0, 170);

    s.source = lv_label_create(screen);
    lv_obj_set_style_text_font(s.source, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s.source, lv_color_hex(0x9aa7b4), 0);
    lv_obj_align(s.source, LV_ALIGN_TOP_MID, 0, 216);

    lv_obj_t *tzl = lv_label_create(screen);
    lv_label_set_text(tzl, "Time zone");
    lv_obj_align(tzl, LV_ALIGN_TOP_LEFT, 24, 276);
    s.tz_dd = lv_dropdown_create(screen);
    lv_obj_set_width(s.tz_dd, 440);
    lv_obj_align(s.tz_dd, LV_ALIGN_TOP_RIGHT, -24, 262);
    char cur[64];
    tab5_time_get_timezone(cur, sizeof(cur));
    lv_dropdown_clear_options(s.tz_dd);
    int sel = -1;
    for (int i = 0; i < (int)NZONES; i++) {
        lv_dropdown_add_option(s.tz_dd, ZONES[i].name, LV_DROPDOWN_POS_LAST);
        if (sel < 0 && strcmp(cur, ZONES[i].tz) == 0) {
            sel = i;
        }
    }
    if (sel < 0) {    /* set with `tab5.py tz ...` to a zone that is not in the list */
        lv_dropdown_add_option(s.tz_dd, "Other (from tz command)", LV_DROPDOWN_POS_LAST);
        sel = NZONES;
    }
    lv_dropdown_set_selected(s.tz_dd, sel);
    lv_obj_add_event_cb(s.tz_dd, tz_changed, LV_EVENT_VALUE_CHANGED, NULL);

    /* Wi-Fi picker in the lower part of the screen */
    lv_obj_t *box = lv_obj_create(screen);
    lv_obj_update_layout(screen);
    lv_obj_set_size(box, lv_pct(100), lv_obj_get_height(screen) - 350);
    lv_obj_align(box, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(box, 0, 0);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    tab5_wifi_picker_create(box);

    s.timer = lv_timer_create(tick, 1000, NULL);
    tick(NULL);
}

static void clock_stop(void)
{
    tab5_lock(-1);
    lv_timer_delete(s.timer);
    tab5_unlock();
}

TAB5_DEMO(wifi_clock,
          .title = "Wi-Fi Clock",
          .description = "Join a Wi-Fi network on the screen and show internet time.",
          .icon = LV_SYMBOL_WIFI,
          .order = 300,
          .group = "Internet",
          .start = clock_start,
          .stop = clock_stop);
