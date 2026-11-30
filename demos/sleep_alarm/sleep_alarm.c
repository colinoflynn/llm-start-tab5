/*
 * sleep_alarm: the real-time clock chip (RX8130) and the Tab5's power states.
 *
 *   - set an alarm on the clock chip and watch the countdown; when the chip
 *     raises its alarm flag the screen says so
 *   - "Screen off" = light sleep: the main chip pauses (RAM kept), the screen
 *     backlight goes off; wakes at the alarm time or on a touch, and carries on
 *     exactly where it was
 *   - "Deep sleep": almost everything in the main chip is switched off; wakes
 *     at the alarm time and starts the firmware again (this demo then reopens
 *     and says how long it slept)
 *   - "Power off": the whole Tab5 switches off and the clock chip's alarm
 *     switches it back on (M5Stack's method; see README: not tested on our bench)
 *   - battery voltage / current from the INA226 power monitor
 *
 * How the hardware is wired (from M5Stack's schematic and code, see README):
 * the clock chip's interrupt pin is NOT connected to the main chip; it goes to
 * a small power-management chip that switches the Tab5 on. So while the Tab5 is
 * on (awake or sleeping), the main chip uses its own timer for the same moment,
 * and reads the clock chip's alarm flag to show that the alarm fired.
 * Every sleep has a timer wake-up, so the Tab5 never stays asleep for good.
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_attr.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "bsp/m5stack_tab5.h"
#include "esp_io_expander.h"
#include "tab5.h"

static const char *TAG = "sleep_alarm";

/* RX8130 registers */
#define RTC_ADDR        0x32
#define R_SEC           0x10
#define R_ALARM_MIN     0x17     /* 0x17 min, 0x18 hour, 0x19 day; bit 7 = "ignore this field" */
#define R_EXT           0x1C     /* bit 3 WADA: alarm day field is day-of-month */
#define R_FLAG          0x1D     /* bit 3 AF: alarm happened (write 0 to clear) */
#define R_CTRL          0x1E     /* bit 3 AIE: alarm drives the IRQ pin (wakes the Tab5 when off) */
#define AF              0x08
#define AIE             0x08
#define WADA            0x08

#define INA_ADDR        0x41     /* INA226 power monitor, 5 milliohm shunt, 2-cell battery */
#define TOUCH_INT_GPIO  GPIO_NUM_23
#define MAX_SLEEP_S     (60 * 60)   /* safety: never sleep longer than an hour */

typedef enum { REQ_LIGHT, REQ_DEEP, REQ_POWEROFF, REQ_QUIT } req_type_t;
typedef struct { req_type_t type; int seconds; } req_t;

/* Survives deep sleep and resets (always-on memory, not cleared at start-up),
 * not a power cycle. RTC_NOINIT, not RTC_DATA: on the bench board (P4 v1.3) the
 * wake from deep sleep is reported as a watchdog reset; RTC_NOINIT data survives
 * every reset, so we do not depend on the reset reason being "deep sleep". */
static RTC_NOINIT_ATTR uint32_t s_deep_magic;
static RTC_NOINIT_ATTR int64_t s_deep_start;     /* clock-chip seconds at sleep start */
static RTC_NOINIT_ATTR int s_deep_planned_s;
#define DEEP_MAGIC 0x51EE9A1A

static struct {
    lv_obj_t *clock, *date, *rtc_lbl, *mins_lbl, *count, *status, *wake_lbl, *power_lbl;
    lv_timer_t *timer;
    int minutes;
    bool alarm_set;
    time_t alarm_at;            /* UTC, clock-chip time */
    int64_t alarm_at_us;        /* the same moment on esp_timer */
    bool fired;
    QueueHandle_t q;
    SemaphoreHandle_t done;
    bool running;
    char last_wake[160];
} s;

static i2c_master_dev_handle_t s_rtc, s_ina;
static bool s_deep_woke;        /* set at boot if we came back from our deep sleep */
static char s_deep_msg[120];

/* ---- clock chip --------------------------------------------------------------- */

static uint8_t bcd2bin(uint8_t v) { return (v >> 4) * 10 + (v & 0x0f); }
static uint8_t bin2bcd(int v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

static esp_err_t dev(i2c_master_dev_handle_t *h, uint8_t addr)
{
    if (*h) {
        return ESP_OK;
    }
    i2c_device_config_t cfg = { .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = addr, .scl_speed_hz = 400000 };
    return i2c_master_bus_add_device(bsp_i2c_get_handle(), &cfg, h);
}

static esp_err_t rtc_rd(uint8_t reg, uint8_t *buf, size_t n)
{
    if (dev(&s_rtc, RTC_ADDR) != ESP_OK) {
        return ESP_FAIL;
    }
    return i2c_master_transmit_receive(s_rtc, &reg, 1, buf, n, 100);
}

static esp_err_t rtc_wr(uint8_t reg, const uint8_t *buf, size_t n)
{
    uint8_t tmp[8] = { reg };
    memcpy(tmp + 1, buf, n);
    if (dev(&s_rtc, RTC_ADDR) != ESP_OK) {
        return ESP_FAIL;
    }
    return i2c_master_transmit(s_rtc, tmp, n + 1, 100);
}

static esp_err_t rtc_wr1(uint8_t reg, uint8_t v)
{
    return rtc_wr(reg, &v, 1);
}

/* days since 1970-01-01 for a civil date (no time zone involved) */
static int64_t days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int yoe = y - era * 400;
    int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

/* The clock chip's time as seconds since 1970 (UTC), whatever it says. */
static bool rtc_now(time_t *t)
{
    uint8_t r[7];
    if (rtc_rd(R_SEC, r, 7) != ESP_OK) {
        return false;
    }
    int y = 2000 + bcd2bin(r[6]), mo = bcd2bin(r[5] & 0x1f), d = bcd2bin(r[4] & 0x3f);
    if (mo < 1 || mo > 12 || d < 1 || d > 31) {
        return false;
    }
    *t = days_from_civil(y, mo, d) * 86400 + bcd2bin(r[2] & 0x3f) * 3600 + bcd2bin(r[1] & 0x7f) * 60
         + bcd2bin(r[0] & 0x7f);
    return true;
}

static bool rtc_alarm_flag(void)
{
    uint8_t f = 0;
    return rtc_rd(R_FLAG, &f, 1) == ESP_OK && (f & AF);
}

static void rtc_alarm_clear(void)
{
    uint8_t c = 0, f = 0;
    if (rtc_rd(R_CTRL, &c, 1) == ESP_OK) {
        rtc_wr1(R_CTRL, c & ~AIE);
    }
    if (rtc_rd(R_FLAG, &f, 1) == ESP_OK) {
        rtc_wr1(R_FLAG, f & ~AF);      /* flags: writing 1 keeps, 0 clears */
    }
    uint8_t off[3] = { 0x80, 0x80, 0x80 };
    rtc_wr(R_ALARM_MIN, off, 3);
}

/* Alarm at the first whole minute at least `seconds` from now (the chip's
 * alarm has minute resolution). irq: also drive the IRQ pin (only for power-off). */
static esp_err_t rtc_alarm_set(int seconds, bool irq, time_t *at)
{
    time_t now;
    if (!rtc_now(&now)) {
        /* chip has no sensible date: give it one (system time or a fixed date) */
        time_t t = time(NULL) > 1700000000 ? time(NULL) : 1767225600;   /* 2026-01-01 */
        struct tm utc;
        gmtime_r(&t, &utc);
        tab5_rtc_write(&utc);
        if (!rtc_now(&now)) {
            return ESP_FAIL;
        }
    }
    time_t a = now + seconds;
    if (a % 60) {
        a += 60 - a % 60;
    }
    struct tm tm;
    gmtime_r(&a, &tm);
    uint8_t c = 0, e = 0, f = 0;
    rtc_rd(R_CTRL, &c, 1);
    rtc_wr1(R_CTRL, c & ~AIE);                          /* off while changing it */
    rtc_rd(R_EXT, &e, 1);
    rtc_wr1(R_EXT, e | WADA);                           /* day field = day of month */
    uint8_t al[3] = { bin2bcd(tm.tm_min), bin2bcd(tm.tm_hour), bin2bcd(tm.tm_mday) };
    rtc_wr(R_ALARM_MIN, al, 3);
    rtc_rd(R_FLAG, &f, 1);
    rtc_wr1(R_FLAG, f & ~AF);
    if (irq) {
        rtc_wr1(R_CTRL, (c & ~AIE) | AIE);
    }
    *at = a;
    ESP_LOGI(TAG, "RTC alarm set for %02d:%02d UTC (in %d s)%s", tm.tm_hour, tm.tm_min, (int)(a - now),
             irq ? ", IRQ enabled" : "");
    return ESP_OK;
}

/* ---- power monitor ---------------------------------------------------------------- */

static bool power_read(float *volts, float *amps)
{
    if (dev(&s_ina, INA_ADDR) != ESP_OK) {
        return false;
    }
    uint8_t reg = 0x01, b[2];
    if (i2c_master_transmit_receive(s_ina, &reg, 1, b, 2, 50) != ESP_OK) {
        return false;
    }
    int16_t shunt = (int16_t)(b[0] << 8 | b[1]);
    reg = 0x02;
    if (i2c_master_transmit_receive(s_ina, &reg, 1, b, 2, 50) != ESP_OK) {
        return false;
    }
    *volts = ((b[0] << 8) | b[1]) * 0.00125f;
    *amps = shunt * 2.5e-6f / 0.005f;
    return true;
}

/* ---- sleeping (in the sleep task, never in LVGL) ----------------------------------- */

static void set_status(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_status(const char *fmt, ...)
{
    char buf[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    tab5_lock(-1);
    if (s.running) {
        lv_label_set_text(s.status, buf);
    }
    tab5_unlock();
}

static void light_sleep(int seconds)
{
    if (seconds < 1) {
        seconds = 1;
    }
    if (seconds > MAX_SLEEP_S) {
        seconds = MAX_SLEEP_S;
    }
    /* The touch chip's interrupt line idles at one level and changes when a
     * finger lands. Wake on the other level. (On the oldest Tab5 variant the
     * driver holds this pin low itself; then touch wake is not possible.) */
    gpio_num_t tp = TOUCH_INT_GPIO;
    int idle = gpio_get_level(tp);
    bool touch_ok = idle == 1;
    ESP_LOGI(TAG, "light sleep for up to %d s (touch wake %s, touch line idle %d); USB serial drops now",
             seconds, touch_ok ? "on" : "off", idle);
    vTaskDelay(pdMS_TO_TICKS(300));          /* let the log and remote replies go out */

    int bl = tab5_backlight_get();
    tab5_lock(-1);                           /* LVGL stays still while we sleep */
    tab5_backlight_set(0);
    esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000);
    if (touch_ok) {
        gpio_wakeup_enable(tp, GPIO_INTR_LOW_LEVEL);
        esp_sleep_enable_gpio_wakeup();
    }
    int64_t t0 = esp_timer_get_time();
    esp_err_t err = esp_light_sleep_start();
    int64_t slept = esp_timer_get_time() - t0;
    uint32_t causes = esp_sleep_get_wakeup_causes();
    if (touch_ok) {
        gpio_wakeup_disable(tp);
    }
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    const char *why = err != ESP_OK ? "error" : (causes & BIT(ESP_SLEEP_WAKEUP_GPIO)) ? "touch"
                      : (causes & BIT(ESP_SLEEP_WAKEUP_TIMER)) ? "timer" : "other";
    snprintf(s.last_wake, sizeof(s.last_wake), "Light sleep: woke by %s after %.1f s%s", why, slept / 1e6,
             err != ESP_OK ? " (sleep refused)" : "");
    tab5_backlight_set(bl);
    lv_obj_invalidate(lv_screen_active());   /* redraw everything */
    if (s.running) {
        lv_label_set_text(s.wake_lbl, s.last_wake);
    }
    tab5_unlock();
    ESP_LOGI(TAG, "%s (%s)", s.last_wake, esp_err_to_name(err));
}

static void deep_sleep(int seconds)
{
    if (seconds < 1) {
        seconds = 1;
    }
    if (seconds > MAX_SLEEP_S) {
        seconds = MAX_SLEEP_S;
    }
    time_t now = 0;
    rtc_now(&now);
    s_deep_magic = DEEP_MAGIC;
    s_deep_start = now;
    s_deep_planned_s = seconds;
    ESP_LOGI(TAG, "deep sleep for %d s; the firmware restarts on wake. USB serial drops now", seconds);
    set_status("Deep sleep for %d s...", seconds);
    vTaskDelay(pdMS_TO_TICKS(300));
    tab5_lock(-1);
    tab5_backlight_set(0);
    esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000);
    esp_deep_sleep_start();                   /* does not return */
}

/* M5Stack's power-off: arm the clock chip's alarm to drive its IRQ pin (which
 * the power-management chip watches), then pulse PWROFF on IO expander 0x44
 * pin 4. Only from the on-screen button: if it does not wake up, someone
 * has to press the power button. */
static void power_off(int seconds)
{
    time_t at;
    if (rtc_alarm_set(seconds, true, &at) != ESP_OK) {
        set_status("Could not set the clock chip alarm: not powering off.");
        return;
    }
    set_status("Powering off; the clock chip should switch the Tab5 on in %d s.", (int)(at - time(NULL)));
    ESP_LOGW(TAG, "power off now (RTC alarm armed)");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_io_expander_handle_t io = bsp_io_expander1_init();
    if (io) {
        esp_io_expander_set_dir(io, IO_EXPANDER_PIN_NUM_4, IO_EXPANDER_OUTPUT);
        for (int i = 0; i < 10; i++) {
            esp_io_expander_set_level(io, IO_EXPANDER_PIN_NUM_4, i & 1);
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        esp_io_expander_set_level(io, IO_EXPANDER_PIN_NUM_4, 0);
    }
    vTaskDelay(pdMS_TO_TICKS(2000));
    /* still here: the power did not go off (e.g. kept on by USB power) */
    uint8_t c = 0;
    if (rtc_rd(R_CTRL, &c, 1) == ESP_OK) {
        rtc_wr1(R_CTRL, c & ~AIE);
    }
    ESP_LOGW(TAG, "still running 2 s after the power-off pulse");
    set_status("Still on: the power-off pulse did not switch the Tab5 off (USB power?). Alarm IRQ disarmed.");
}

static int seconds_to_alarm(void)
{
    if (!s.alarm_set) {
        return -1;
    }
    int64_t left = (s.alarm_at_us - esp_timer_get_time()) / 1000000;
    return left < 1 ? 1 : (int)left + 1;
}

static void sleep_task(void *arg)
{
    req_t r;
    while (xQueueReceive(s.q, &r, portMAX_DELAY) && r.type != REQ_QUIT) {
        int secs = r.seconds;
        if (r.type == REQ_LIGHT) {
            light_sleep(secs);
        } else if (r.type == REQ_DEEP) {
            deep_sleep(secs);
        } else if (r.type == REQ_POWEROFF) {
            power_off(secs);
        }
    }
    xSemaphoreGive(s.done);
    vTaskDelete(NULL);
}

/* ---- UI ---------------------------------------------------------------------------- */

static void show_minutes(void)
{
    lv_label_set_text_fmt(s.mins_lbl, "%d min", s.minutes);
}

static void set_alarm(int seconds)
{
    time_t at, now;
    if (rtc_alarm_set(seconds, false, &at) != ESP_OK || !rtc_now(&now)) {
        lv_label_set_text(s.status, "Clock chip not answering.");
        return;
    }
    s.alarm_set = true;
    s.fired = false;
    s.alarm_at = at;
    s.alarm_at_us = esp_timer_get_time() + (int64_t)(at - now) * 1000000;
    struct tm tm;
    time_t local = time(NULL) + (at - now) + 30;    /* same moment on the system clock */
    local -= local % 60;                            /* (the two clocks can differ by a second) */
    localtime_r(&local, &tm);
    lv_label_set_text_fmt(s.status, "Alarm set on the clock chip for %02d:%02d:00%s.", tm.tm_hour, tm.tm_min,
                          tab5_time_valid() ? "" : " (clock not set from the internet yet)");
}

static void tick(lv_timer_t *t)
{
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    char buf[48];
    strftime(buf, sizeof(buf), "%H:%M:%S", &lt);
    lv_label_set_text(s.clock, buf);
    strftime(buf, sizeof(buf), "%A %d %B %Y", &lt);
    lv_label_set_text(s.date, tab5_time_valid() ? buf : "(clock not set: connect Wi-Fi once)");

    time_t rt;
    if (rtc_now(&rt)) {
        struct tm u;
        gmtime_r(&rt, &u);
        lv_label_set_text_fmt(s.rtc_lbl, "Clock chip (UTC): %04d-%02d-%02d %02d:%02d:%02d", u.tm_year + 1900,
                              u.tm_mon + 1, u.tm_mday, u.tm_hour, u.tm_min, u.tm_sec);
    }
    if (s.alarm_set) {
        bool flag = rtc_alarm_flag();
        int left = (int)((s.alarm_at_us - esp_timer_get_time()) / 1000000);
        if (flag && !s.fired) {
            s.fired = true;
            ESP_LOGI(TAG, "RTC alarm flag set (alarm fired)");
        }
        if (s.fired) {
            lv_label_set_text(s.count, "ALARM!");
            lv_obj_set_style_text_color(s.count, lv_palette_main(LV_PALETTE_RED), 0);
            lv_label_set_text(s.status, "The clock chip raised its alarm flag.");
        } else {
            if (left < 0) {
                left = 0;
            }
            lv_label_set_text_fmt(s.count, "%02d:%02d", left / 60, left % 60);
            lv_obj_set_style_text_color(s.count, lv_color_white(), 0);
        }
    }
    float v, a;
    if (power_read(&v, &a) && v < 4.0f) {
        lv_label_set_text_fmt(s.power_lbl, "No battery connected (%.1f V): running on USB power only.", v);
    } else if (power_read(&v, &a)) {
        lv_label_set_text_fmt(s.power_lbl, "Battery: %.2f V, %+.0f mA  (2-cell battery: about 6.4 V empty, 8.4 V full)",
                              v, a * 1000);
    }
}

static void minus_clicked(lv_event_t *e)
{
    s.minutes = s.minutes > 1 ? s.minutes - 1 : 1;
    show_minutes();
}

static void plus_clicked(lv_event_t *e)
{
    s.minutes = s.minutes < 60 ? s.minutes + 1 : 60;
    show_minutes();
}

static void set_clicked(lv_event_t *e)
{
    set_alarm(s.minutes * 60 - 59);   /* the next whole minute at least N-1 min away: "in about N min" */
    tick(NULL);
}

static void clear_clicked(lv_event_t *e)
{
    rtc_alarm_clear();
    s.alarm_set = false;
    s.fired = false;
    lv_label_set_text(s.count, "--:--");
    lv_obj_set_style_text_color(s.count, lv_color_white(), 0);
    lv_label_set_text(s.status, "No alarm.");
}

static void sleep_clicked(lv_event_t *e)
{
    req_type_t type = (req_type_t)(intptr_t)lv_event_get_user_data(e);
    if (!s.alarm_set || s.fired) {
        set_clicked(NULL);
    }
    req_t r = { .type = type, .seconds = seconds_to_alarm() };
    xQueueSend(s.q, &r, 0);
}

static lv_obj_t *button(lv_obj_t *parent, const char *text, lv_event_cb_t cb, void *ud, int w, int h)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_set_width(l, w - 20);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(l);
    return b;
}

static lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, int y)
{
    lv_obj_t *l = lv_label_create(parent);
    if (font) {
        lv_obj_set_style_text_font(l, font, 0);
    }
    lv_obj_set_width(l, 680);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, y);
    lv_label_set_text(l, "");
    return l;
}

static void deep_check(void);

static void sleep_alarm_start(lv_obj_t *screen)
{
    deep_check();
    memset(&s, 0, sizeof(s));
    s.minutes = 1;
    s.running = true;
    s.q = xQueueCreate(2, sizeof(req_t));
    s.done = xSemaphoreCreateBinary();

    lv_obj_t *col = lv_obj_create(screen);   /* scrolls if the screen is short */
    lv_obj_set_size(col, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_opa(col, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(col, 0, 0);
    lv_obj_set_style_pad_all(col, 0, 0);

    s.clock = label(col, &lv_font_montserrat_48, 10);
    s.date = label(col, NULL, 70);
    s.rtc_lbl = label(col, &lv_font_montserrat_20, 104);
    lv_obj_set_style_text_color(s.rtc_lbl, lv_color_hex(0xb0bec5), 0);

    lv_obj_t *t = label(col, &lv_font_montserrat_28, 150);
    lv_label_set_text(t, "Alarm in");
    lv_obj_t *m = button(col, LV_SYMBOL_MINUS, minus_clicked, NULL, 90, 80);
    lv_obj_align(m, LV_ALIGN_TOP_LEFT, 40, 196);
    s.mins_lbl = lv_label_create(col);
    lv_obj_set_style_text_font(s.mins_lbl, &lv_font_montserrat_40, 0);
    lv_obj_align(s.mins_lbl, LV_ALIGN_TOP_LEFT, 150, 210);
    show_minutes();
    lv_obj_t *p = button(col, LV_SYMBOL_PLUS, plus_clicked, NULL, 90, 80);
    lv_obj_align(p, LV_ALIGN_TOP_LEFT, 290, 196);
    lv_obj_t *sb = button(col, "Set", set_clicked, NULL, 130, 80);
    lv_obj_align(sb, LV_ALIGN_TOP_LEFT, 410, 196);
    lv_obj_t *cb = button(col, "Clear", clear_clicked, NULL, 130, 80);
    lv_obj_align(cb, LV_ALIGN_TOP_LEFT, 560, 196);
    lv_obj_set_style_bg_color(cb, lv_palette_darken(LV_PALETTE_GREY, 2), 0);

    s.count = label(col, &lv_font_montserrat_48, 300);
    lv_label_set_text(s.count, "--:--");
    s.status = label(col, &lv_font_montserrat_20, 362);
    lv_label_set_text(s.status, "Set an alarm, then try one of the ways to sleep.");

    lv_obj_t *b1 = button(col, LV_SYMBOL_EYE_CLOSE " Screen off until the alarm\n(light sleep: wakes on alarm or touch)",
                          sleep_clicked, (void *)REQ_LIGHT, 680, 100);
    lv_obj_align(b1, LV_ALIGN_TOP_MID, 0, 430);
    lv_obj_t *b2 = button(col, LV_SYMBOL_POWER " Deep sleep until the alarm\n(restarts the app on wake)",
                          sleep_clicked, (void *)REQ_DEEP, 680, 100);
    lv_obj_align(b2, LV_ALIGN_TOP_MID, 0, 545);
    lv_obj_set_style_bg_color(b2, lv_palette_main(LV_PALETTE_INDIGO), 0);
    lv_obj_t *b3 = button(col, LV_SYMBOL_WARNING " Power off until the alarm\n(experimental, see README)",
                          sleep_clicked, (void *)REQ_POWEROFF, 680, 100);
    lv_obj_align(b3, LV_ALIGN_TOP_MID, 0, 660);
    lv_obj_set_style_bg_color(b3, lv_palette_darken(LV_PALETTE_RED, 2), 0);

    s.wake_lbl = label(col, &lv_font_montserrat_20, 775);
    lv_label_set_text(s.wake_lbl, s_deep_woke ? s_deep_msg : "Not slept yet.");
    lv_obj_set_style_text_color(s.wake_lbl, lv_color_hex(0x69f0ae), 0);
    s_deep_woke = false;
    s.power_lbl = label(col, &lv_font_montserrat_20, 845);

    lv_obj_t *help = label(col, &lv_font_montserrat_16, 895);
    lv_obj_set_style_text_align(help, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_color(help, lv_color_hex(0xb0bec5), 0);
    lv_label_set_text(help,
                      "Light sleep pauses the main chip with its memory kept; the screen and the Wi-Fi chip stay "
                      "powered, only the backlight goes off. Deep sleep switches most of the main chip off and "
                      "starts the program again on wake. Power off switches everything off; the clock chip's alarm "
                      "switches it back on (minute steps). The USB connection to a PC drops while asleep.");

    s.timer = lv_timer_create(tick, 1000, NULL);
    tick(NULL);
    xTaskCreatePinnedToCore(sleep_task, "sleep_alarm", 4096, NULL, 3, NULL, 0);
}

static void sleep_alarm_stop(void)
{
    req_t r = { .type = REQ_QUIT };
    xQueueSend(s.q, &r, portMAX_DELAY);
    xSemaphoreTake(s.done, portMAX_DELAY);
    tab5_lock(-1);
    s.running = false;
    lv_timer_delete(s.timer);
    tab5_unlock();
    vQueueDelete(s.q);
    vSemaphoreDelete(s.done);
    s.q = NULL;
    /* the alarm stays set in the clock chip (harmless: its IRQ is off) */
}

/* ---- remote command (tests without touching the board) ---------------------------- */

static void cmd_sleep(const char *args)
{
    char buf[64];
    snprintf(buf, sizeof(buf), "%s", args);
    char *argv[3];
    int argc = tab5_remote_split(buf, argv, 3);
    int n = argc >= 2 ? atoi(argv[1]) : 0;
    if (argc >= 1 && strcmp(argv[0], "status") == 0) {
        time_t rt;
        uint8_t al[3] = { 0 }, fl = 0, ct = 0;
        rtc_rd(R_ALARM_MIN, al, 3);
        rtc_rd(R_FLAG, &fl, 1);
        rtc_rd(R_CTRL, &ct, 1);
        if (rtc_now(&rt)) {
            tab5_remote_reply("rtc_utc %lld", (long long)rt);
        }
        tab5_remote_reply("alarm_regs %02x %02x %02x flag %02x ctrl %02x alarm_fired %d", al[0], al[1], al[2], fl,
                          ct, (fl & AF) != 0);
        tab5_remote_reply("seconds_to_alarm %d", s.q ? seconds_to_alarm() : -1);
        float v, a;
        if (power_read(&v, &a)) {
            tab5_remote_reply("battery_v %.3f current_ma %.1f", v, a * 1000);
        }
        tab5_remote_reply("touch_int_level %d", gpio_get_level(TOUCH_INT_GPIO));
        tab5_remote_reply("last_wake %s", s.last_wake[0] ? s.last_wake : (s_deep_msg[0] ? s_deep_msg : "-"));
        tab5_remote_reply("reset_reason %d wakeup_causes 0x%lx", esp_reset_reason(),
                          (unsigned long)esp_sleep_get_wakeup_causes());
    } else if (argc >= 2 && strcmp(argv[0], "alarm") == 0 && s.q) {
        tab5_lock(-1);
        set_alarm(n);
        tab5_unlock();
        tab5_remote_reply("alarm in %d s", seconds_to_alarm());
    } else if (argc >= 1 && strcmp(argv[0], "clear") == 0 && s.q) {
        tab5_lock(-1);
        clear_clicked(NULL);
        tab5_unlock();
        tab5_remote_reply("cleared");
    } else if (argc >= 2 && (strcmp(argv[0], "light") == 0 || strcmp(argv[0], "deep") == 0) && s.q) {
        if (n < 1 || n > 600) {
            tab5_remote_reply("error seconds must be 1..600");
            return;
        }
        req_t r = { .type = argv[0][0] == 'l' ? REQ_LIGHT : REQ_DEEP, .seconds = n };
        xQueueSend(s.q, &r, 0);
        tab5_remote_reply("%s sleep for %d s starts in 0.3 s; the USB port will disappear until then", argv[0], n);
    } else if (!s.q) {
        tab5_remote_reply("error open the sleep_alarm demo first (launch sleep_alarm)");
    } else {
        tab5_remote_reply("error usage: sleepalarm status | alarm SECONDS | clear | light SECONDS | deep SECONDS");
    }
}

/* Did we just come back from our own deep sleep? (once per boot) */
static void deep_check(void)
{
    static bool checked;
    if (checked) {
        return;
    }
    checked = true;
    esp_reset_reason_t why = esp_reset_reason();
    time_t now = 0;
    if (s_deep_magic == DEEP_MAGIC && (why == ESP_RST_DEEPSLEEP || why == ESP_RST_WDT) && rtc_now(&now)) {
        /* minus the time since this start-up began (bootloader + app, ~3-5 s) */
        int64_t slept = now - s_deep_start - esp_timer_get_time() / 1000000;
        if (slept >= 0 && slept < s_deep_planned_s + 120) {
            snprintf(s_deep_msg, sizeof(s_deep_msg),
                     "Deep sleep: woke after about %lld s (planned %d s); app restarted (reset reason %d)",
                     (long long)slept, s_deep_planned_s, why);
            ESP_LOGI(TAG, "%s", s_deep_msg);
            s_deep_woke = true;
        }
    }
    s_deep_magic = 0;
}

/* After our own deep sleep: reopen the demo (in the tour) to show the result. */
static void after_boot(void)
{
    deep_check();
    if (s_deep_woke && !tab5_demo_current()) {
        tab5_demo_launch("sleep_alarm");
    }
}

__attribute__((constructor)) static void sleep_alarm_register(void)
{
    tab5_remote_add_command("sleepalarm", "status | alarm S | clear | light S | deep S (sleep_alarm demo)", cmd_sleep);
    tab5_app_on_start(after_boot);
}

TAB5_DEMO(sleep_alarm,
          .title = "Sleep & Alarm",
          .description = "Clock chip alarm, countdown, light/deep sleep and wake-up.",
          .icon = LV_SYMBOL_BELL,
          .order = 510,
          .group = "Board and files",
          .start = sleep_alarm_start,
          .stop = sleep_alarm_stop);
