/*
 * grove_io: the Tab5 talking to the physical world through its pins.
 *
 * Free pins (all 3.3 V signals; see README.md for the full pin map):
 *   Ext.Port1 (side, 2.54 mm 10-pin header): G0, G1, G49, G50 (+ 3V3, 5V, GND)
 *   Port A (Grove HY2.0-4P, the red 4-pin socket): G53 = SDA (yellow wire),
 *     G54 = SCL (white wire), plus 5 V (red) and GND (black)
 *
 * Five small tools, each with its own pin chooser:
 *   Output   switch a pin on/off or blink it (an LED + resistor to GND)
 *   Input    watch a pin live (a button to GND; the pin has a pull-up)
 *   PWM      dim an LED: the pin switches 1000 times a second, the slider
 *            sets how much of each cycle it is on
 *   Analog   measure a voltage 0..3.1 V (potentiometer, light sensor...)
 *   I2C scan list the addresses of Grove sensors plugged into Port A
 * plus a switch for the 5 V supply of Port A / the headers (off at boot).
 *
 * The pins are set up with ESP-IDF drivers: driver/gpio.h (on/off),
 * driver/ledc.h (PWM), esp_adc/adc_oneshot.h (analog), driver/i2c_master.h
 * (I2C). stop() gives every pin back (gpio_reset_pin) so nothing stays driven.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/i2c_master.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "bsp/m5stack_tab5.h"
#include "esp_io_expander.h"
#include "tab5.h"

static const char *TAG = "grove_io";

/* ---- the pins ---------------------------------------------------------------------- */

static const int PINS[] = { 0, 1, 49, 50, 53, 54 };
#define NPINS 6
static const char *PIN_OPTIONS = "G0\nG1\nG49\nG50\nG53\nG54";
/* Analog-capable pins (ESP32-P4 ADC unit 2: GPIO49..54 = channels 0..5) */
static const int ADC_PINS[] = { 49, 50, 53, 54 };
#define NADC 4
static const char *ADC_OPTIONS = "G49\nG50\nG53\nG54";

#define PORTA_SDA 53
#define PORTA_SCL 54
#define PWM_TIMER LEDC_TIMER_2       /* timer 0 / a low channel belong to the backlight */
#define PWM_CHANNEL LEDC_CHANNEL_6
#define PWM_HZ 1000

enum { F_OUT, F_IN, F_PWM, F_ADC, NF };
static const char *const F_NAMES[NF] = { "Output", "Input", "PWM", "Analog" };

typedef struct { int addr_lo, addr_hi; const char *what; } known_t;
/* Common I2C addresses (several chips share some; this is a guess, not a promise). */
static const known_t KNOWN[] = {
    { 0x0C, 0x0C, "AK8963 / AK09918 compass" },
    { 0x10, 0x10, "VEML7700 light" },
    { 0x14, 0x14, "GT911 touch" },
    { 0x18, 0x19, "LIS3DH accelerometer / MCP9808 temp" },
    { 0x1E, 0x1E, "HMC5883L / QMC compass" },
    { 0x20, 0x27, "PCF8574 / MCP23017 pin expander, LCD backpack" },
    { 0x23, 0x23, "BH1750 light (M5 DLight)" },
    { 0x29, 0x29, "VL53L0X distance (M5 ToF) / TCS34725 colour" },
    { 0x38, 0x38, "AHT10/AHT20 temp+humidity / FT6x36 touch" },
    { 0x39, 0x39, "APDS-9960 gesture / TSL2561 light" },
    { 0x3C, 0x3D, "SSD1306 / SH1106 OLED display" },
    { 0x40, 0x40, "INA219 power / HDC1080 / PCA9685 servo driver" },
    { 0x44, 0x45, "SHT3x / SHT4x temp+humidity (M5 ENV III/IV)" },
    { 0x48, 0x4B, "ADS1115 ADC / TMP102 temp" },
    { 0x50, 0x57, "EEPROM (AT24Cxx) / MAX30102 at 0x57" },
    { 0x51, 0x51, "PCF8563 / BM8563 clock" },
    { 0x53, 0x53, "ADXL345 accelerometer" },
    { 0x5A, 0x5A, "MLX90614 IR thermometer / CCS811 / MPR121 touch" },
    { 0x5C, 0x5C, "AM2320 / LPS22 pressure" },
    { 0x62, 0x62, "SCD40/SCD41 CO2 (M5 CO2 unit)" },
    { 0x68, 0x69, "MPU6050 / MPU6886 / BMI270 IMU / DS3231 clock" },
    { 0x70, 0x70, "PCA9548 I2C hub (M5 PaHub) / QMP6988 pressure" },
    { 0x76, 0x77, "BMP280 / BME280 / BME680 / BMP388 pressure" },
};
#define NKNOWN (int)(sizeof(KNOWN) / sizeof(KNOWN[0]))

static struct {
    int pin[NF];                /* GPIO used by each tool */
    bool out_on, blink;
    int duty;                   /* PWM 0..100 % */
    bool pwm_ready;
    adc_oneshot_unit_handle_t adc;
    adc_cali_handle_t cali;
    int adc_mv, adc_raw;
    int in_level, in_presses;
    int inject_in;              /* -1 real, else 0/1 (remote "grove input") */
    int inject_mv;              /* -1 real, else millivolts (remote "grove analog") */
    int ext5v_was;              /* 5 V output state before start, restored in stop */
    volatile int ext5v_now;     /* read by the worker task (I2C stays out of LVGL) */
    volatile int ext5v_want;    /* -1 nothing to do, else 0/1, applied by the scan task */
    bool running;
    int64_t last_blink;
    /* scan task */
    TaskHandle_t task;
    SemaphoreHandle_t wake, done, scan_lock;
    volatile bool stop, scan_req;
    char scan_text[600];
    volatile bool scan_new;
    /* UI */
    lv_obj_t *dd[NF], *out_sw, *blink_cb, *out_read, *in_led, *in_text, *pwm_text, *adc_text, *adc_bar;
    lv_obj_t *scan_btn, *scan_res, *msg, *ext5v_sw;
    lv_timer_t *timer;
} s;

static int pin_index(const int *list, int n, int gpio)
{
    for (int i = 0; i < n; i++) {
        if (list[i] == gpio) {
            return i;
        }
    }
    return 0;
}

/* ---- setting pins up and giving them back ----------------------------------------- */

static void release(int f)
{
    int p = s.pin[f];
    if (f == F_PWM && s.pwm_ready) {
        ledc_stop(LEDC_LOW_SPEED_MODE, PWM_CHANNEL, 0);
    }
    gpio_reset_pin(p);          /* back to a plain input, nothing driven */
}

static void setup(int f)
{
    int p = s.pin[f];
    switch (f) {
    case F_OUT:
        /* INPUT_OUTPUT: we can read back what the pin really does */
        gpio_reset_pin(p);
        gpio_set_direction(p, GPIO_MODE_INPUT_OUTPUT);
        gpio_set_level(p, s.out_on);
        break;
    case F_IN:
        gpio_reset_pin(p);
        gpio_set_direction(p, GPIO_MODE_INPUT);
        gpio_set_pull_mode(p, GPIO_PULLUP_ONLY);     /* reads HIGH until a button pulls it to GND */
        break;
    case F_PWM: {
        ledc_channel_config_t ch = {
            .gpio_num = p, .speed_mode = LEDC_LOW_SPEED_MODE, .channel = PWM_CHANNEL,
            .timer_sel = PWM_TIMER, .duty = s.duty * 1023 / 100,
        };
        s.pwm_ready = ledc_channel_config(&ch) == ESP_OK;
        break;
    }
    case F_ADC: {
        adc_oneshot_chan_cfg_t cc = { .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12 };
        adc_oneshot_config_channel(s.adc, (adc_channel_t)(p - 49), &cc);
        break;
    }
    }
}

/* ---- I2C scan of Port A (in the task: it takes up to a second) ---------------------- */

static int i2c_scan(char *out, size_t len)
{
    int n = 0, w = 0;
    out[0] = 0;
    /* Both lines should idle HIGH (pull-ups). LOW means a short or a stuck device. */
    gpio_reset_pin(PORTA_SDA);           /* note: a reset pin has its input switched off */
    gpio_reset_pin(PORTA_SCL);
    gpio_set_direction(PORTA_SDA, GPIO_MODE_INPUT);
    gpio_set_direction(PORTA_SCL, GPIO_MODE_INPUT);
    gpio_set_pull_mode(PORTA_SDA, GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(PORTA_SCL, GPIO_PULLUP_ONLY);
    vTaskDelay(pdMS_TO_TICKS(2));
    if (!gpio_get_level(PORTA_SDA) || !gpio_get_level(PORTA_SCL)) {
        snprintf(out, len, "SDA or SCL is held LOW: check the wiring (short to GND?)");
        return -1;
    }
    i2c_master_bus_config_t bc = {
        .i2c_port = -1,                      /* any free I2C controller */
        .sda_io_num = PORTA_SDA, .scl_io_num = PORTA_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bus;
    if (i2c_new_master_bus(&bc, &bus) != ESP_OK) {
        snprintf(out, len, "could not start I2C on G53/G54");
        return -1;
    }
    for (int a = 0x08; a <= 0x77; a++) {
        if (i2c_master_probe(bus, a, 20) == ESP_OK) {
            const char *what = "unknown device";
            for (int k = 0; k < NKNOWN; k++) {
                if (a >= KNOWN[k].addr_lo && a <= KNOWN[k].addr_hi) {
                    what = KNOWN[k].what;
                    break;
                }
            }
            if (w < (int)len) {
                w += snprintf(out + w, len - w, "0x%02X  %s\n", a, what);
            }
            n++;
        }
    }
    i2c_del_master_bus(bus);
    gpio_reset_pin(PORTA_SDA);
    gpio_reset_pin(PORTA_SCL);
    if (n == 0) {
        snprintf(out, len, "No device answered (addresses 0x08-0x77).\n"
                           "Plug a Grove I2C unit into Port A and switch 5 V on.");
    }
    return n;
}

/* Port A's pins are free for scanning only if no tool uses them. */
static bool porta_free(void)
{
    for (int f = 0; f < NF; f++) {
        if (s.running && (s.pin[f] == PORTA_SDA || s.pin[f] == PORTA_SCL)) {
            return false;
        }
    }
    return true;
}

/* 5 V supply of Port A / Ext.Port / M5-Bus: IO expander 0x43, pin 2 (EXT5V_EN). */
static int ext5v_get(void)
{
    /* Read the expander's registers directly: its input register does not show
     * the level of a pin it drives. On = output, driven (not high-impedance), high. */
    static i2c_master_dev_handle_t dev;
    static const uint8_t regs[3] = { 0x03, 0x05, 0x07 };    /* direction, output, high-impedance */
    uint8_t r[3];
    if (!dev) {
        i2c_device_config_t cfg = { .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = 0x43, .scl_speed_hz = 400000 };
        if (i2c_master_bus_add_device(bsp_i2c_get_handle(), &cfg, &dev) != ESP_OK) {
            dev = NULL;
            return -1;
        }
    }
    for (int i = 0; i < 3; i++) {
        if (i2c_master_transmit_receive(dev, &regs[i], 1, &r[i], 1, 50) != ESP_OK) {
            return -1;
        }
    }
    return (r[0] >> 2 & 1) && (r[1] >> 2 & 1) && !(r[2] >> 2 & 1);
}

static void ext5v_set(int on)
{
    esp_io_expander_handle_t e = bsp_io_expander_init();
    if (e) {
        esp_io_expander_set_dir(e, IO_EXPANDER_PIN_NUM_2, IO_EXPANDER_OUTPUT);
        esp_io_expander_set_level(e, IO_EXPANDER_PIN_NUM_2, on);
        esp_io_expander_set_output_mode(e, IO_EXPANDER_PIN_NUM_2, IO_EXPANDER_OUTPUT_MODE_PUSH_PULL);
        ESP_LOGI(TAG, "5 V on Port A / headers %s", on ? "ON" : "off");
    }
}

static void worker(void *arg)
{
    while (!s.stop) {
        xSemaphoreTake(s.wake, pdMS_TO_TICKS(100));
        if (s.ext5v_want >= 0) {
            ext5v_set(s.ext5v_want);
            s.ext5v_want = -1;
        }
        s.ext5v_now = ext5v_get();
        if (s.scan_req) {
            s.scan_req = false;
            xSemaphoreTake(s.scan_lock, portMAX_DELAY);
            if (porta_free()) {
                int n = i2c_scan(s.scan_text, sizeof(s.scan_text));
                ESP_LOGI(TAG, "I2C scan: %d device(s)", n);
            } else {
                snprintf(s.scan_text, sizeof(s.scan_text),
                         "G53/G54 are used by a tool above: pick other pins there first.");
            }
            xSemaphoreGive(s.scan_lock);
            s.scan_new = true;
        }
    }
    xSemaphoreGive(s.done);
    vTaskDelete(NULL);
}

/* ---- screen ---------------------------------------------------------------------- */

static void update_out_label(void)
{
    lv_label_set_text_fmt(s.out_read, "pin reads %s", gpio_get_level(s.pin[F_OUT]) ? "HIGH (3.3 V)" : "LOW (0 V)");
}

static void tick(lv_timer_t *t)          /* every 50 ms, inside LVGL */
{
    int64_t now = esp_timer_get_time();
    if (s.blink && now - s.last_blink > 500000) {
        s.last_blink = now;
        s.out_on = !s.out_on;
        gpio_set_level(s.pin[F_OUT], s.out_on);
        lv_obj_set_state(s.out_sw, LV_STATE_CHECKED, s.out_on);
    }
    update_out_label();

    int lvl = s.inject_in >= 0 ? s.inject_in : gpio_get_level(s.pin[F_IN]);
    if (lvl != s.in_level) {
        if (lvl == 0) {
            s.in_presses++;
        }
        s.in_level = lvl;
    }
    lv_obj_set_style_bg_color(s.in_led, lv_color_hex(lvl ? 0x37474f : 0x00e676), 0);
    lv_label_set_text_fmt(s.in_text, "%s   presses: %d%s", lvl ? "HIGH (not pressed)" : "LOW (pressed)",
                          s.in_presses, s.inject_in >= 0 ? "  [injected]" : "");

    int raw = 0, mv = 0;
    if (s.inject_mv >= 0) {
        mv = s.inject_mv;
    } else if (s.adc && adc_oneshot_read(s.adc, (adc_channel_t)(s.pin[F_ADC] - 49), &raw) == ESP_OK) {
        if (!s.cali || adc_cali_raw_to_voltage(s.cali, raw, &mv) != ESP_OK) {
            mv = raw * 3100 / 4095;
        }
    }
    s.adc_raw = raw;
    s.adc_mv = (s.adc_mv * 3 + mv) / 4;      /* a little smoothing */
    lv_label_set_text_fmt(s.adc_text, "%d.%02d V%s", s.adc_mv / 1000, (s.adc_mv % 1000) / 10,
                          s.inject_mv >= 0 ? " [injected]" : "");
    lv_bar_set_value(s.adc_bar, s.adc_mv, LV_ANIM_OFF);

    if (s.scan_new) {
        s.scan_new = false;
        lv_label_set_text(s.scan_res, s.scan_text);
        lv_obj_remove_state(s.scan_btn, LV_STATE_DISABLED);
    }
    int e5 = s.ext5v_now;
    if (e5 >= 0 && s.ext5v_want < 0) {
        lv_obj_set_state(s.ext5v_sw, LV_STATE_CHECKED, e5);
    }
}

static void pin_changed(lv_event_t *e)
{
    int f = (int)(intptr_t)lv_event_get_user_data(e);
    int sel = lv_dropdown_get_selected(lv_event_get_target(e));
    int p = f == F_ADC ? ADC_PINS[sel] : PINS[sel];
    for (int o = 0; o < NF; o++) {
        if (o != f && s.pin[o] == p) {        /* one pin, one job */
            lv_label_set_text_fmt(s.msg, "G%d is already the %s pin: pick another.", p, F_NAMES[o]);
            lv_dropdown_set_selected(lv_event_get_target(e),
                                     f == F_ADC ? pin_index(ADC_PINS, NADC, s.pin[f]) : pin_index(PINS, NPINS, s.pin[f]));
            return;
        }
    }
    release(f);
    s.pin[f] = p;
    setup(f);
    lv_label_set_text_fmt(s.msg, "%s now on G%d.", F_NAMES[f], p);
}

static void out_toggled(lv_event_t *e)
{
    s.out_on = lv_obj_has_state(s.out_sw, LV_STATE_CHECKED);
    gpio_set_level(s.pin[F_OUT], s.out_on);
    update_out_label();
}

static void blink_toggled(lv_event_t *e)
{
    s.blink = lv_obj_has_state(s.blink_cb, LV_STATE_CHECKED);
}

static void pwm_changed(lv_event_t *e)
{
    s.duty = lv_slider_get_value(lv_event_get_target(e));
    if (s.pwm_ready) {
        ledc_set_duty(LEDC_LOW_SPEED_MODE, PWM_CHANNEL, s.duty * 1023 / 100);
        ledc_update_duty(LEDC_LOW_SPEED_MODE, PWM_CHANNEL);
    }
    lv_label_set_text_fmt(s.pwm_text, "on %d %% of the time, %d times a second", s.duty, PWM_HZ);
}

static void scan_clicked(lv_event_t *e)
{
    lv_obj_add_state(s.scan_btn, LV_STATE_DISABLED);
    lv_label_set_text(s.scan_res, "Scanning...");
    s.scan_req = true;
    xSemaphoreGive(s.wake);
}

static void ext5v_toggled(lv_event_t *e)
{
    s.ext5v_want = lv_obj_has_state(s.ext5v_sw, LV_STATE_CHECKED);
    xSemaphoreGive(s.wake);
}

static lv_obj_t *card(lv_obj_t *parent, int y, int h, const char *title, int f)
{
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_set_size(c, 688, h);
    lv_obj_set_pos(c, 16, y);
    lv_obj_set_style_pad_all(c, 12, 0);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *l = lv_label_create(c);
    lv_label_set_text(l, title);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_28, 0);
    lv_obj_set_pos(l, 0, 4);
    if (f >= 0) {
        lv_obj_t *dd = lv_dropdown_create(c);
        lv_dropdown_set_options_static(dd, f == F_ADC ? ADC_OPTIONS : PIN_OPTIONS);
        lv_dropdown_set_selected(dd, f == F_ADC ? pin_index(ADC_PINS, NADC, s.pin[f]) : pin_index(PINS, NPINS, s.pin[f]));
        lv_obj_set_size(dd, 130, 56);
        lv_obj_align(dd, LV_ALIGN_TOP_RIGHT, 0, -4);
        lv_obj_add_event_cb(dd, pin_changed, LV_EVENT_VALUE_CHANGED, (void *)(intptr_t)f);
        s.dd[f] = dd;
        lv_obj_t *pl = lv_label_create(c);
        lv_label_set_text(pl, "pin");
        lv_obj_set_style_text_color(pl, lv_color_hex(0x90a4ae), 0);
        lv_obj_align_to(pl, dd, LV_ALIGN_OUT_LEFT_MID, -10, 0);
    }
    return c;
}

static lv_obj_t *text(lv_obj_t *parent, int x, int y, const char *t)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, t);
    lv_obj_set_pos(l, x, y);
    return l;
}

static void grove_start(lv_obj_t *screen)
{
    memset(&s, 0, sizeof(s));
    s.pin[F_OUT] = 0;
    s.pin[F_IN] = 1;
    s.pin[F_PWM] = 50;
    s.pin[F_ADC] = 49;
    s.duty = 30;
    s.inject_in = -1;
    s.inject_mv = -1;
    s.ext5v_want = -1;
    s.in_level = 1;

    /* drivers: PWM timer, ADC unit 2 (+ calibration), then the four pins */
    ledc_timer_config_t tc = {
        .speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = PWM_TIMER, .freq_hz = PWM_HZ, .clk_cfg = LEDC_AUTO_CLK,
    };
    ledc_timer_config(&tc);
    adc_oneshot_unit_init_cfg_t ac = { .unit_id = ADC_UNIT_2 };
    if (adc_oneshot_new_unit(&ac, &s.adc) != ESP_OK) {
        s.adc = NULL;
    }
    adc_cali_curve_fitting_config_t cc = { .unit_id = ADC_UNIT_2, .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12 };
    if (adc_cali_create_scheme_curve_fitting(&cc, &s.cali) != ESP_OK) {
        s.cali = NULL;
    }
    for (int f = 0; f < NF; f++) {
        if (f != F_ADC || s.adc) {
            setup(f);
        }
    }
    s.ext5v_was = s.ext5v_now = ext5v_get();
    s.running = true;

    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *warn = text(screen, 16, 8, LV_SYMBOL_WARNING " Signal pins are 3.3 V. Never connect 5 V to them.");
    lv_obj_set_style_text_color(warn, lv_color_hex(0xffd740), 0);
    lv_obj_set_style_text_font(warn, &lv_font_montserrat_20, 0);

    lv_obj_t *c = card(screen, 40, 150, "Output (LED)", F_OUT);
    s.out_sw = lv_switch_create(c);
    lv_obj_set_size(s.out_sw, 100, 50);
    lv_obj_set_pos(s.out_sw, 0, 64);
    lv_obj_add_event_cb(s.out_sw, out_toggled, LV_EVENT_VALUE_CHANGED, NULL);
    s.blink_cb = lv_checkbox_create(c);
    lv_checkbox_set_text(s.blink_cb, "Blink");
    lv_obj_set_pos(s.blink_cb, 130, 72);
    lv_obj_add_event_cb(s.blink_cb, blink_toggled, LV_EVENT_VALUE_CHANGED, NULL);
    s.out_read = text(c, 290, 74, "");

    c = card(screen, 200, 130, "Input (button)", F_IN);
    s.in_led = lv_obj_create(c);
    lv_obj_remove_style_all(s.in_led);
    lv_obj_set_size(s.in_led, 40, 40);
    lv_obj_set_pos(s.in_led, 0, 58);
    lv_obj_set_style_radius(s.in_led, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s.in_led, LV_OPA_COVER, 0);
    s.in_text = text(c, 56, 64, "");

    c = card(screen, 340, 150, "PWM (dimmer)", F_PWM);
    lv_obj_t *sl = lv_slider_create(c);
    lv_obj_set_size(sl, 620, 24);
    lv_obj_set_pos(sl, 20, 64);
    lv_slider_set_value(sl, s.duty, LV_ANIM_OFF);
    lv_obj_set_ext_click_area(sl, 20);
    lv_obj_add_event_cb(sl, pwm_changed, LV_EVENT_VALUE_CHANGED, NULL);
    s.pwm_text = text(c, 0, 98, "");
    lv_label_set_text_fmt(s.pwm_text, "on %d %% of the time, %d times a second", s.duty, PWM_HZ);

    c = card(screen, 500, 150, "Analog in (0-3.1 V)", F_ADC);
    s.adc_text = text(c, 0, 62, s.adc ? "" : "ADC not available");
    lv_obj_set_style_text_font(s.adc_text, &lv_font_montserrat_32, 0);
    s.adc_bar = lv_bar_create(c);
    lv_obj_set_size(s.adc_bar, 320, 24);
    lv_obj_set_pos(s.adc_bar, 340, 72);
    lv_bar_set_range(s.adc_bar, 0, 3100);

    c = card(screen, 660, 380, "I2C scan of Port A", -1);
    s.scan_btn = lv_button_create(c);
    lv_obj_set_size(s.scan_btn, 160, 56);
    lv_obj_align(s.scan_btn, LV_ALIGN_TOP_RIGHT, 0, -4);
    lv_obj_add_event_cb(s.scan_btn, scan_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl = lv_label_create(s.scan_btn);
    lv_label_set_text(bl, LV_SYMBOL_REFRESH " Scan");
    lv_obj_center(bl);
    text(c, 0, 52, "SDA = G53 (yellow), SCL = G54 (white)");
    lv_obj_t *l5 = text(c, 0, 96, "5 V power on Port A + headers");
    lv_obj_set_style_text_color(l5, lv_color_hex(0x90a4ae), 0);
    s.ext5v_sw = lv_switch_create(c);
    lv_obj_set_size(s.ext5v_sw, 90, 44);
    lv_obj_set_pos(s.ext5v_sw, 400, 88);
    lv_obj_set_state(s.ext5v_sw, LV_STATE_CHECKED, s.ext5v_was == 1);
    lv_obj_add_event_cb(s.ext5v_sw, ext5v_toggled, LV_EVENT_VALUE_CHANGED, NULL);
    s.scan_res = text(c, 0, 144, "Press Scan to list connected I2C devices.");
    lv_obj_set_width(s.scan_res, 660);
    lv_label_set_long_mode(s.scan_res, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_font(s.scan_res, &lv_font_montserrat_20, 0);

    s.msg = text(screen, 16, 1050, "Pins: G0 G1 G49 G50 on Ext.Port1, G53 G54 on Port A. See README.");
    lv_obj_set_style_text_color(s.msg, lv_color_hex(0x90a4ae), 0);
    lv_obj_set_style_text_font(s.msg, &lv_font_montserrat_20, 0);
    lv_obj_set_width(s.msg, 688);
    lv_label_set_long_mode(s.msg, LV_LABEL_LONG_MODE_WRAP);

    s.wake = xSemaphoreCreateBinary();
    s.done = xSemaphoreCreateBinary();
    s.scan_lock = xSemaphoreCreateMutex();
    xTaskCreate(worker, "grove_io", 4096, NULL, 3, &s.task);
    s.timer = lv_timer_create(tick, 50, NULL);
}

static void grove_stop(void)
{
    tab5_lock(-1);
    if (s.timer) {
        lv_timer_delete(s.timer);
        s.timer = NULL;
    }
    tab5_unlock();
    if (s.task) {
        s.stop = true;
        xSemaphoreGive(s.wake);
        xSemaphoreTake(s.done, portMAX_DELAY);
        s.task = NULL;
    }
    s.running = false;
    for (int f = 0; f < NF; f++) {
        release(f);
    }
    ledc_timer_pause(LEDC_LOW_SPEED_MODE, PWM_TIMER);
    ledc_timer_config_t tc = { .speed_mode = LEDC_LOW_SPEED_MODE, .timer_num = PWM_TIMER, .deconfigure = true };
    ledc_timer_config(&tc);
    if (s.cali) {
        adc_cali_delete_scheme_curve_fitting(s.cali);
        s.cali = NULL;
    }
    if (s.adc) {
        adc_oneshot_del_unit(s.adc);
        s.adc = NULL;
    }
    if (s.ext5v_was >= 0 && ext5v_get() != s.ext5v_was) {
        ext5v_set(s.ext5v_was);                 /* leave the 5 V output as we found it */
    }
    vSemaphoreDelete(s.wake);
    vSemaphoreDelete(s.done);
    vSemaphoreDelete(s.scan_lock);
    s.wake = s.done = s.scan_lock = NULL;
}

/* ---- remote command "grove" (tests with nothing wired) ---------------------------- */

static void cmd_grove(const char *args)
{
    char buf[96];
    strlcpy(buf, args ? args : "", sizeof(buf));
    char *argv[4];
    int argc = tab5_remote_split(buf, argv, 4);
    const char *sub = argc ? argv[0] : "status";
    if (!strcmp(sub, "status")) {
        if (!s.running) {
            tab5_remote_reply("demo not open; pin levels:");
        } else {
            tab5_remote_reply("out G%d=%d (set %d, blink %d)  in G%d=%d presses %d  pwm G%d %d%%  analog G%d %d mV raw %d",
                              s.pin[F_OUT], gpio_get_level(s.pin[F_OUT]), s.out_on, s.blink,
                              s.pin[F_IN], s.inject_in >= 0 ? s.inject_in : gpio_get_level(s.pin[F_IN]), s.in_presses,
                              s.pin[F_PWM], s.duty, s.pin[F_ADC], s.adc_mv, s.adc_raw);
        }
        char line[128];
        int w = 0;
        for (int i = 0; i < NPINS; i++) {
            w += snprintf(line + w, sizeof(line) - w, "G%d=%d ", PINS[i], gpio_get_level(PINS[i]));
        }
        tab5_remote_reply("%s ext5v=%d", line, ext5v_get());
    } else if (!strcmp(sub, "out") && argc == 2 && s.running) {
        tab5_lock(-1);
        s.out_on = atoi(argv[1]) != 0;
        gpio_set_level(s.pin[F_OUT], s.out_on);
        lv_obj_set_state(s.out_sw, LV_STATE_CHECKED, s.out_on);
        update_out_label();
        tab5_unlock();
        tab5_remote_reply("out G%d set %d, reads back %d", s.pin[F_OUT], s.out_on, gpio_get_level(s.pin[F_OUT]));
    } else if (!strcmp(sub, "input") && argc == 2) {
        s.inject_in = !strcmp(argv[1], "real") ? -1 : atoi(argv[1]) != 0;
        tab5_remote_reply("input %s", s.inject_in < 0 ? "real pin" : s.inject_in ? "injected HIGH" : "injected LOW");
    } else if (!strcmp(sub, "analog") && argc == 2) {
        s.inject_mv = !strcmp(argv[1], "real") ? -1 : atoi(argv[1]);
        tab5_remote_reply("analog %s", s.inject_mv < 0 ? "real pin" : "injected");
    } else if (!strcmp(sub, "scan")) {
        /* runs here in the remote task; the same lock as the on-screen scan */
        static char out[600];
        if (s.running && !porta_free()) {
            tab5_remote_reply("error: G53/G54 in use by a tool");
            return;
        }
        if (s.scan_lock) {
            xSemaphoreTake(s.scan_lock, portMAX_DELAY);
        }
        int n = i2c_scan(out, sizeof(out));
        if (s.scan_lock) {
            xSemaphoreGive(s.scan_lock);
        }
        tab5_remote_reply("found %d", n);
        for (char *l = strtok(out, "\n"); l; l = strtok(NULL, "\n")) {
            tab5_remote_reply("%s", l);
        }
    } else {
        tab5_remote_reply("grove status | out 0|1 | input 0|1|real | analog MV|real | scan");
        if (strcmp(sub, "help")) {
            tab5_remote_reply("error: bad arguments (out needs the demo open)");
        }
    }
}

__attribute__((constructor)) static void grove_register(void)
{
    tab5_remote_add_command("grove", "status | out 0|1 | input 0|1|real | analog MV|real | scan", cmd_grove);
}

TAB5_DEMO(grove_io,
          .title = "Pins & Grove",
          .description = "Blink, read a button, dim, measure volts, scan I2C.",
          .icon = LV_SYMBOL_SHUFFLE,
          .order = 410,
          .group = "Sensors and pins",
          .start = grove_start,
          .stop = grove_stop);
