/*
 * power_monitor: where the Tab5's energy goes.
 *
 * The Tab5 measures its own battery with an INA226 "power monitor" chip: it
 * sits in the battery wire and reports the battery voltage and the current
 * flowing in (charging) or out (running on battery). This demo shows those
 * numbers, a rolling one-minute chart, the charger's status pins, and a
 * brightness slider so you can watch the screen's share of the current.
 *
 * Hardware (all on the board's internal I2C bus, owned by the BSP):
 *   INA226 at address 0x41, 5 milliohm shunt resistor, measures the 2-cell
 *     (2S, 7.4 V nominal) Li-ion battery pack.
 *   IO expander PI4IOE5V6408 at 0x44 ("expander 1" in the BSP):
 *     pin 7 CHG_EN (charger on), pin 6 CHG_STAT (charger IC status),
 *     pin 5 nCHG_QC_EN (charge current: high = 0.5 A, low = 1 A),
 *     pin 3 USB5V_EN (5 V out on the USB-A port).
 *   IO expander at 0x43 ("expander 0"): pin 2 EXT5V_EN (5 V on the Grove /
 *     expansion header).
 * This demo reads those pins. The one it can switch is CHG_EN (the
 * "Allow charging" switch): with this ESP-IDF firmware nothing else drives it,
 * and M5Stack's own firmware sets it high at start-up.
 *
 * A small task reads the chips 4 times a second (I2C must not run inside LVGL
 * callbacks); an lv_timer copies the numbers to the screen.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_check.h"
#include "driver/i2c_master.h"
#include "bsp/m5stack_tab5.h"
#include "esp_io_expander.h"
#include "tab5.h"

static const char *TAG = "power_monitor";

#define INA226_ADDR   0x41
#define SHUNT_OHM     0.005f
#define CHART_POINTS  120          /* 2 points per second -> one minute */
#define IDLE_MA       10           /* below this the battery is neither charging nor discharging */

/* One reading of everything we know about power. */
typedef struct {
    bool ok;                 /* INA226 answered */
    float volts;             /* battery pack voltage */
    float ma;                /* + = charging, - = discharging */
    bool exp_ok;             /* IO expander answered */
    /* expander pins, as pin_state() reports them */
    int chg_en, chg_stat, qc_pin, usb5v, ext5v;
} power_t;

/* Kept for the whole run of the firmware (the remote command uses them too). */
static struct {
    i2c_master_dev_handle_t ina;
    i2c_master_dev_handle_t exp[2];   /* IO expanders 0x43, 0x44 (raw register reads) */
    bool inject;
    float inj_v, inj_ma;
    portMUX_TYPE lock;
    power_t last;
    volatile int set_charge;          /* -1 nothing to do, 0/1 = drive CHG_EN */
    SemaphoreHandle_t i2c_mutex;      /* the demo task and the remote command both read */
    StaticSemaphore_t i2c_mutex_buf;
} g = { .lock = portMUX_INITIALIZER_UNLOCKED, .set_charge = -1 };

/* One run of the demo: cleared in start(). */
static struct {
    TaskHandle_t task;
    SemaphoreHandle_t done;
    volatile bool stop;
    lv_timer_t *timer;
    lv_obj_t *volts, *amps, *watts, *state, *signals, *bright_label, *chart, *charge_sw, *note;
    lv_chart_series_t *ser_ma, *ser_v;
    int saved_brightness;
    int tick;
} s;

/* ---- reading the chips (task / remote context, never inside LVGL) ---------------- */

static esp_err_t ina_read(uint8_t reg, uint16_t *v)
{
    uint8_t b[2];
    esp_err_t err = i2c_master_transmit_receive(g.ina, &reg, 1, b, 2, 50);
    *v = (uint16_t)(b[0] << 8 | b[1]);
    return err;
}

static esp_err_t ina_init(void)
{
    if (g.ina) {
        return ESP_OK;
    }
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (!bus || i2c_master_probe(bus, INA226_ADDR, 50) != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = INA226_ADDR, .scl_speed_hz = 400000,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &cfg, &g.ina), TAG, "add INA226");
    /* Configuration: average 16 readings of 1.1 ms each, measure shunt + bus
     * continuously (same settings as M5Stack's own library). */
    uint8_t w[3] = { 0x00, 0x45, 0x27 };
    esp_err_t err = i2c_master_transmit(g.ina, w, 3, 50);
    uint16_t id = 0;
    ina_read(0xFE, &id);
    ESP_LOGI(TAG, "INA226 at 0x%02x, manufacturer id 0x%04x (expect 0x5449)", INA226_ADDR, id);
    return err;
}

/* Raw registers of IO expander 0 (0x43) or 1 (0x44): direction, output,
 * high-impedance, input. Read directly because the chip's input register does
 * not show the level of a pin it drives itself. */
static esp_err_t exp_regs(int n, uint8_t r[4])
{
    static const uint8_t regs[4] = { 0x03, 0x05, 0x07, 0x0F };
    if (!g.exp[n]) {
        i2c_device_config_t cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = 0x43 + n, .scl_speed_hz = 400000,
        };
        ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bsp_i2c_get_handle(), &cfg, &g.exp[n]), TAG, "expander");
    }
    for (int i = 0; i < 4; i++) {
        ESP_RETURN_ON_ERROR(i2c_master_transmit_receive(g.exp[n], &regs[i], 1, &r[i], 1, 50), TAG, "expander read");
    }
    return ESP_OK;
}

/* PIN_HIGH / PIN_LOW: the expander drives the pin. PIN_FREE_HI / _LO: not
 * driven (input or high-impedance), and this is the level it reads. */
enum { PIN_LOW, PIN_HIGH, PIN_FREE_LO, PIN_FREE_HI };
static int pin_state(const uint8_t r[4], int pin)
{
    bool driven = (r[0] >> pin & 1) && !(r[2] >> pin & 1);
    if (driven) {
        return (r[1] >> pin & 1) ? PIN_HIGH : PIN_LOW;
    }
    return (r[3] >> pin & 1) ? PIN_FREE_HI : PIN_FREE_LO;
}

static const char *pin_text(int st)
{
    static const char *const t[] = { "driven low", "driven high", "not driven (reads low)", "not driven (reads high)" };
    return t[st & 3];
}

static power_t read_power(void)
{
    power_t p = { 0 };
    xSemaphoreTake(g.i2c_mutex, portMAX_DELAY);
    if (ina_init() == ESP_OK) {
        uint16_t shunt, bus;
        if (ina_read(0x01, &shunt) == ESP_OK && ina_read(0x02, &bus) == ESP_OK) {
            p.ok = true;
            p.volts = bus * 1.25e-3f;                                /* 1.25 mV per step */
            /* 2.5 uV per step across 5 mOhm. The shunt is wired so that charging
             * reads negative, hence the minus. */
            p.ma = -((int16_t)shunt * 2.5e-6f / SHUNT_OHM) * 1000.0f;
        }
    }
    esp_io_expander_handle_t e1 = bsp_io_expander1_init();
    int want = g.set_charge;
    if (want >= 0 && e1) {
        /* CHG_EN = expander 1 (0x44) pin 7, push-pull output, as M5Stack's firmware does */
        esp_io_expander_set_dir(e1, IO_EXPANDER_PIN_NUM_7, IO_EXPANDER_OUTPUT);
        esp_io_expander_set_level(e1, IO_EXPANDER_PIN_NUM_7, want);
        /* the PI4IOE5V6408 keeps an output "high impedance" (= not driven) until told otherwise */
        esp_io_expander_set_output_mode(e1, IO_EXPANDER_PIN_NUM_7, IO_EXPANDER_OUTPUT_MODE_PUSH_PULL);
        g.set_charge = -1;
        ESP_LOGI(TAG, "charging %s (CHG_EN %d)", want ? "allowed" : "stopped", want);
    }
    uint8_t r0[4], r1[4];
    if (exp_regs(0, r0) == ESP_OK && exp_regs(1, r1) == ESP_OK) {
        p.exp_ok = true;
        p.chg_en = pin_state(r1, 7);
        p.chg_stat = pin_state(r1, 6);
        p.qc_pin = pin_state(r1, 5);
        p.usb5v = pin_state(r1, 3);
        p.ext5v = pin_state(r0, 2);
    }
    xSemaphoreGive(g.i2c_mutex);
    portENTER_CRITICAL(&g.lock);
    if (g.inject) {
        p.ok = true;
        p.volts = g.inj_v;
        p.ma = g.inj_ma;
    }
    g.last = p;
    portEXIT_CRITICAL(&g.lock);
    return p;
}

static void reader_task(void *arg)
{
    while (!s.stop) {
        read_power();
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    xSemaphoreGive(s.done);
    vTaskDelete(NULL);
}

/* Very rough charge estimate from the voltage of one cell (resting Li-ion). */
static int percent_from_cell(float v)
{
    static const float curve[][2] = { { 3.30f, 0 }, { 3.60f, 10 }, { 3.70f, 30 }, { 3.80f, 55 },
                                      { 3.95f, 75 }, { 4.10f, 92 }, { 4.20f, 100 } };
    if (v <= curve[0][0]) {
        return 0;
    }
    for (int i = 1; i < 7; i++) {
        if (v < curve[i][0]) {
            float f = (v - curve[i - 1][0]) / (curve[i][0] - curve[i - 1][0]);
            return (int)(curve[i - 1][1] + f * (curve[i][1] - curve[i - 1][1]));
        }
    }
    return 100;
}

static const char *state_text(const power_t *p)
{
    if (!p->ok) {
        return "Power monitor chip not found";
    }
    if (p->volts < 5.0f) {
        return "No battery fitted (running from USB)";
    }
    if (p->ma > IDLE_MA) {
        return LV_SYMBOL_CHARGE " Charging";
    }
    if (p->ma < -IDLE_MA) {
        return LV_SYMBOL_BATTERY_2 " Running on battery";
    }
    return LV_SYMBOL_BATTERY_FULL " Idle (full, or charger paused)";
}

#define NOTE_BATTERY "+ current = charging, - current = running on battery. Drag the brightness " \
    "slider and watch the current follow: the screen light is one of the biggest consumers, next to " \
    "the processor and Wi-Fi. The charge % is a rough guess from the voltage; it jumps when the charger " \
    "is plugged in or out."
#define NOTE_NO_BATTERY "No battery: the Tab5 is running from the USB cable. The power monitor chip " \
    "only measures the battery wire, so it reads about 0 mA and the voltage of an empty socket. " \
    "Slide in the NP-F550 battery to see charging and the current the tablet draws."

/* ---- screen ---------------------------------------------------------------------- */

static void ui_tick(lv_timer_t *t)
{
    power_t p;
    portENTER_CRITICAL(&g.lock);
    p = g.last;
    portEXIT_CRITICAL(&g.lock);

    if (p.ok) {
        float cell = p.volts / 2;
        lv_label_set_text_fmt(s.volts, "%.2f V", (double)p.volts);
        lv_label_set_text_fmt(s.amps, "%+.0f mA", (double)p.ma);
        lv_label_set_text_fmt(s.watts, "%.2f W   ~%d %% (%.2f V per cell)",
                              (double)(fabsf(p.ma) * p.volts / 1000.0f), percent_from_cell(cell), (double)cell);
    }
    lv_label_set_text(s.state, state_text(&p));
    if (p.exp_ok && !lv_obj_has_state(s.charge_sw, LV_STATE_PRESSED)) {
        lv_obj_set_state(s.charge_sw, LV_STATE_CHECKED, p.chg_en == PIN_HIGH);
    }
    if (p.ok) {
        lv_label_set_text(s.note, p.volts < 5.0f ? NOTE_NO_BATTERY : NOTE_BATTERY);
    }
    if (p.exp_ok) {
        lv_label_set_text_fmt(s.signals,
                              "Charger on (CHG_EN): %s\n"
                              "Charger status (CHG_STAT): %s\n"
                              "Charge current 0.5 A if high (nCHG_QC_EN): %s\n"
                              "5 V out on USB-A (USB5V_EN): %s\n"
                              "5 V out on Grove/headers (EXT5V_EN): %s",
                              pin_text(p.chg_en), pin_text(p.chg_stat), pin_text(p.qc_pin),
                              pin_text(p.usb5v), pin_text(p.ext5v));
    }
    if (++s.tick % 2 == 0 && p.ok) {    /* chart: 2 points per second */
        lv_chart_set_next_value(s.chart, s.ser_ma, (int32_t)p.ma);
        lv_chart_set_next_value(s.chart, s.ser_v, (int32_t)(p.volts * 100));
    }
}

static void charge_changed(lv_event_t *e)
{
    /* the I2C write happens in the reader task, not here inside LVGL */
    g.set_charge = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED) ? 1 : 0;
}

static void slider_changed(lv_event_t *e)
{
    int v = lv_slider_get_value(lv_event_get_target(e));
    tab5_backlight_set(v);
    lv_label_set_text_fmt(s.bright_label, "Screen brightness: %d %%  (watch the current)", v);
}

static lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, uint32_t colour, int x, int y)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(colour), 0);
    lv_obj_set_pos(l, x, y);
    lv_label_set_text(l, "");
    return l;
}

static void power_start(lv_obj_t *screen)
{
    memset(&s, 0, sizeof(s));
    s.saved_brightness = tab5_backlight_get();
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *t = label(screen, &lv_font_montserrat_20, 0x90a4ae, 24, 16);
    lv_label_set_text(t, "Battery pack (2 cells)");
    s.volts = label(screen, &lv_font_montserrat_48, 0x69f0ae, 24, 48);
    s.amps = label(screen, &lv_font_montserrat_48, 0xffd740, 370, 48);
    lv_label_set_text(s.volts, "-- V");
    lv_label_set_text(s.amps, "-- mA");
    s.watts = label(screen, &lv_font_montserrat_24, 0xffffff, 24, 116);
    s.state = label(screen, &lv_font_montserrat_32, 0xffffff, 24, 160);
    lv_label_set_text(s.state, "Reading...");

    /* Rolling chart: current (yellow, left scale) and voltage (green, right scale). */
    t = label(screen, &lv_font_montserrat_20, 0x90a4ae, 24, 220);
    lv_label_set_text(t, "Last minute:  current (mA, yellow)   voltage (green)");
    s.chart = lv_chart_create(screen);
    lv_obj_set_size(s.chart, 672, 360);
    lv_obj_set_pos(s.chart, 24, 256);
    lv_chart_set_type(s.chart, LV_CHART_TYPE_LINE);
    lv_chart_set_point_count(s.chart, CHART_POINTS);
    lv_chart_set_div_line_count(s.chart, 5, 6);
    lv_chart_set_axis_range(s.chart, LV_CHART_AXIS_PRIMARY_Y, -1500, 1500);
    lv_chart_set_axis_range(s.chart, LV_CHART_AXIS_SECONDARY_Y, 600, 860);   /* 6.0 .. 8.6 V */
    lv_obj_set_style_size(s.chart, 0, 0, LV_PART_INDICATOR);                /* no dots */
    lv_obj_set_style_line_width(s.chart, 3, LV_PART_ITEMS);
    s.ser_ma = lv_chart_add_series(s.chart, lv_color_hex(0xffd740), LV_CHART_AXIS_PRIMARY_Y);
    s.ser_v = lv_chart_add_series(s.chart, lv_color_hex(0x69f0ae), LV_CHART_AXIS_SECONDARY_Y);
    lv_chart_set_all_values(s.chart, s.ser_ma, LV_CHART_POINT_NONE);
    lv_chart_set_all_values(s.chart, s.ser_v, LV_CHART_POINT_NONE);
    t = label(screen, &lv_font_montserrat_16, 0x90a4ae, 30, 620);
    lv_label_set_text(t, "current: +1500 mA top, 0 middle, -1500 bottom    voltage: 8.6 V top, 6.0 V bottom");

    /* Brightness slider: the screen backlight is one of the biggest consumers. */
    s.bright_label = label(screen, &lv_font_montserrat_24, 0xffffff, 24, 666);
    lv_label_set_text_fmt(s.bright_label, "Screen brightness: %d %%  (watch the current)", s.saved_brightness);
    lv_obj_t *sl = lv_slider_create(screen);
    lv_obj_set_size(sl, 620, 30);
    lv_obj_set_pos(sl, 50, 716);
    lv_slider_set_range(sl, 0, 100);
    lv_slider_set_value(sl, s.saved_brightness, LV_ANIM_OFF);
    lv_obj_set_ext_click_area(sl, 24);
    lv_obj_add_event_cb(sl, slider_changed, LV_EVENT_VALUE_CHANGED, NULL);

    t = label(screen, &lv_font_montserrat_24, 0xffffff, 24, 790);
    lv_label_set_text(t, "Allow charging");
    s.charge_sw = lv_switch_create(screen);
    lv_obj_set_size(s.charge_sw, 100, 50);
    lv_obj_set_pos(s.charge_sw, 260, 780);
    lv_obj_add_event_cb(s.charge_sw, charge_changed, LV_EVENT_VALUE_CHANGED, NULL);

    t = label(screen, &lv_font_montserrat_20, 0x90a4ae, 24, 850);
    lv_label_set_text(t, "Charger signals (read from the IO expander chips)");
    s.signals = label(screen, &lv_font_montserrat_20, 0xffffff, 24, 882);
    s.note = label(screen, &lv_font_montserrat_20, 0x90a4ae, 24, 1030);
    lv_obj_set_width(s.note, 672);
    lv_label_set_long_mode(s.note, LV_LABEL_LONG_MODE_WRAP);

    s.done = xSemaphoreCreateBinary();
    xTaskCreate(reader_task, "power_mon", 4096, NULL, 3, &s.task);
    s.timer = lv_timer_create(ui_tick, 250, NULL);
}

static void power_stop(void)
{
    tab5_lock(-1);
    if (s.timer) {
        lv_timer_delete(s.timer);
        s.timer = NULL;
    }
    tab5_unlock();
    if (s.task) {
        s.stop = true;
        xSemaphoreTake(s.done, portMAX_DELAY);
        s.task = NULL;
    }
    if (s.done) {
        vSemaphoreDelete(s.done);
        s.done = NULL;
    }
    tab5_backlight_set(s.saved_brightness);
}

/* ---- remote command "power" (tests without a charger or battery at hand) --------- */

static void cmd_power(const char *args)
{
    char buf[96];
    strlcpy(buf, args ? args : "", sizeof(buf));
    char *argv[4];
    int argc = tab5_remote_split(buf, argv, 4);
    const char *sub = argc ? argv[0] : "status";
    if (!strcmp(sub, "inject") && argc == 3) {
        portENTER_CRITICAL(&g.lock);
        g.inj_v = strtof(argv[1], NULL);
        g.inj_ma = strtof(argv[2], NULL);
        g.inject = true;
        portEXIT_CRITICAL(&g.lock);
        tab5_remote_reply("injecting %.2f V %+.0f mA until 'power real'", (double)g.inj_v, (double)g.inj_ma);
    } else if (!strcmp(sub, "charge") && argc == 2) {
        g.set_charge = !strcmp(argv[1], "on");
        read_power();
        tab5_remote_reply("CHG_EN driven %s", !strcmp(argv[1], "on") ? "high (charging allowed)" : "low (no charging)");
    } else if (!strcmp(sub, "regs")) {
        for (int n = 0; n < 2; n++) {
            uint8_t r[4] = { 0 };
            xSemaphoreTake(g.i2c_mutex, portMAX_DELAY);
            esp_err_t err = exp_regs(n, r);
            xSemaphoreGive(g.i2c_mutex);
            tab5_remote_reply("0x%02x dir %02x out %02x highz %02x in %02x%s", 0x43 + n, r[0], r[1], r[2], r[3],
                              err == ESP_OK ? "" : " (read failed)");
        }
    } else if (!strcmp(sub, "real")) {
        g.inject = false;
        tab5_remote_reply("using the INA226 again");
    } else if (!strcmp(sub, "status")) {
        power_t p = read_power();       /* also works while the demo is closed */
        tab5_remote_reply("ina226 %s%s volts %.3f ma %+.1f", p.ok ? "ok" : "missing",
                          g.inject ? " (injected)" : "", (double)p.volts, (double)p.ma);
        tab5_remote_reply("state %s", state_text(&p));
        if (p.exp_ok) {
            tab5_remote_reply("CHG_EN: %s", pin_text(p.chg_en));
            tab5_remote_reply("CHG_STAT: %s", pin_text(p.chg_stat));
            tab5_remote_reply("nCHG_QC_EN: %s", pin_text(p.qc_pin));
            tab5_remote_reply("USB5V_EN: %s", pin_text(p.usb5v));
            tab5_remote_reply("EXT5V_EN: %s", pin_text(p.ext5v));
        }
    } else {
        tab5_remote_reply("power status | inject VOLTS MILLIAMPS | real | charge on|off   (+mA = charging)");
        if (strcmp(sub, "help")) {
            tab5_remote_reply("error: bad arguments");
        }
    }
}

__attribute__((constructor)) static void power_register(void)
{
    g.i2c_mutex = xSemaphoreCreateMutexStatic(&g.i2c_mutex_buf);
    tab5_remote_add_command("power", "status | inject VOLTS MA | real | charge on|off (battery)", cmd_power);
}

TAB5_DEMO(power_monitor,
          .title = "Power Monitor",
          .description = "Battery voltage, current and charging, live chart.",
          .icon = LV_SYMBOL_CHARGE,
          .order = 400,
          .group = "Sensors and pins",
          .start = power_start,
          .stop = power_stop);
