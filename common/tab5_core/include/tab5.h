/*
 * Tab5 starter: board helpers shared by every demo.
 *
 * The board is brought up by tab5_app_run() (called from main.c), so a demo
 * never initialises the display, touch or backlight itself. It just uses:
 *   - LVGL (lv_... functions) inside its start() function or with tab5_lock()
 *   - tab5_backlight_set() for screen brightness
 *   - tab5_touch_read() for raw multi-touch points (LVGL itself sees one finger)
 *   - tab5_rtc_...() for the battery-backed real-time clock
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <time.h>
#include "esp_err.h"
#include "lvgl.h"
#include "tab5_demo.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Screen size in pixels (portrait). */
#define TAB5_SCREEN_W 720
#define TAB5_SCREEN_H 1280
/* Height of the top bar (Back button + title) the tour draws above a demo. */
#define TAB5_TOPBAR_H 80

/* Start everything (NVS, display, touch, backlight, RTC time, remote-control
 * service) and show the menu, or the only demo if just one is linked in.
 * Call once from app_main; it returns after start-up (the UI keeps running). */
void tab5_app_run(void);

/* LVGL is not thread-safe. Any task other than the LVGL task (that is: your own
 * tasks, Wi-Fi callbacks, stop()) must wrap lv_... calls in lock/unlock.
 * timeout_ms < 0 waits forever. Returns false on timeout.
 * Inside LVGL callbacks (events, lv_timers) the lock is already held; calling
 * tab5_lock() there anyway is harmless (it is a recursive lock). */
bool tab5_lock(int timeout_ms);
void tab5_unlock(void);

/* Backlight brightness 0..100 %. 0 is black but the screen still works. */
esp_err_t tab5_backlight_set(int percent);
int tab5_backlight_get(void);

/* Raw touch points, up to TAB5_TOUCH_MAX fingers, in screen pixels.
 * Updated every time LVGL polls the touch panel (~every 10-30 ms while touched).
 * Returns the number of fingers currently down. Safe from any task. */
#define TAB5_TOUCH_MAX 5
typedef struct {
    int16_t x, y;
    uint8_t id;      /* stays the same while the same finger is down */
} tab5_touch_point_t;
int tab5_touch_read(tab5_touch_point_t *points, int max);

/* Real-time clock (RX8130 chip, keeps time while the Tab5 is off if its backup
 * cell is charged). Local time is UTC unless you call setenv("TZ",...)/tzset().
 * tab5_rtc_read returns ESP_ERR_INVALID_STATE if the RTC lost its time. */
esp_err_t tab5_rtc_read(struct tm *utc);
esp_err_t tab5_rtc_write(const struct tm *utc);
/* Copy the system clock into the RTC (call after SNTP succeeded). */
esp_err_t tab5_rtc_save_system_time(void);

/* True once the clock has a real date (from the RTC at boot or from the
 * internet via tab5_time_sync() in tab5_wifi.h). */
bool tab5_time_valid(void);
/* Time zone for localtime()/strftime(), as a POSIX TZ string, e.g.
 * "UTC0", "CET-1CEST,M3.5.0,M10.5.0/3" (Berlin/Paris), "PST8PDT,M3.2.0,M11.1.0"
 * (California). save=true remembers it across reboots. Default "UTC0". */
void tab5_time_set_timezone(const char *posix_tz, bool save);
void tab5_time_get_timezone(char *buf, size_t len);

/* Log free memory (internal RAM, PSRAM, largest internal block) with a label.
 * The tour calls this every time a demo starts and stops: compare the numbers
 * to find leaks. */
void tab5_log_heap(const char *label);

/* Handles if you need lower-level access (most demos do not). */
lv_display_t *tab5_display(void);
lv_indev_t *tab5_touch_indev(void);

/* Add a command to the USB remote-control service (what the tools/ scripts talk to).
 * The handler gets the rest of the line after the command word and prints its
 * answer with tab5_remote_reply(). Runs in the remote task (lock not held). */
typedef void (*tab5_remote_cmd_fn)(const char *args);
void tab5_remote_add_command(const char *name, const char *help, tab5_remote_cmd_fn fn);
void tab5_remote_reply(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* Split a command's argument string in place into words; "double quotes" group
 * words, backslash escapes. Returns the number of words. */
int tab5_remote_split(char *args, char **argv, int max);

/* Run fn once in a background task right after start-up (board, NVS and the
 * first screen are ready). For shared services; call from a constructor. */
void tab5_app_on_start(void (*fn)(void));

#ifdef __cplusplus
}
#endif
