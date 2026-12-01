/*
 * Battery monitor (see include/tab5_battery.h): reads the INA226 once a
 * second in a small task, works out percent and low/critical state, and draws
 * the menu's battery indicator and the low-battery warnings (LVGL top layer,
 * so they show over any demo) from an lv_timer.
 *
 * I2C runs only in the task and in tab5_battery_sample() (never inside LVGL);
 * the lv_timer only copies the cached numbers to the screen.
 */
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "driver/i2c_master.h"
#include "bsp/m5stack_tab5.h"
#include "tab5.h"
#include "tab5_internal.h"

static const char *TAG = "tab5_battery";

#define INA226_ADDR     0x41
#define SHUNT_OHM       0.005f
#define PRESENT_V       5.0f        /* below this: no pack (an empty socket reads ~1 V) */
#define CHARGING_MA     20.0f
#define HYST_V          0.15f       /* a level clears only this far above its threshold */
#define PERSIST_S       5           /* a new low/critical/ok level must hold this many readings */
#define TOAST_S         10          /* the "battery low" message closes after this */
#define INIT_TRIES      3           /* INA226 start attempts (one per reading) before giving up */

#ifndef CONFIG_TAB5_BATTERY_LOW_MV
#define CONFIG_TAB5_BATTERY_LOW_MV 6800
#endif
#ifndef CONFIG_TAB5_BATTERY_CRITICAL_MV
#define CONFIG_TAB5_BATTERY_CRITICAL_MV 6400
#endif
#ifdef CONFIG_TAB5_BATTERY_MONITOR
#define MONITOR 1
#else
#define MONITOR 0
#endif
#define LOW_V   (CONFIG_TAB5_BATTERY_LOW_MV / 1000.0f)
#define CRIT_V  (CONFIG_TAB5_BATTERY_CRITICAL_MV / 1000.0f)

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static tab5_battery_t s_info = { .percent = -1 };
static bool s_inject;
static float s_inj_v, s_inj_ma;
static uint32_t s_inj_gen;                  /* bumps on every inject/real: restarts smoothing */

static SemaphoreHandle_t s_i2c_mutex;
static StaticSemaphore_t s_i2c_mutex_buf;
static i2c_master_dev_handle_t s_ina;
static bool s_ina_ok;
static int s_init_tries;
static TaskHandle_t s_task;

/* ---- percent estimate ------------------------------------------------------------- */

/* 2S Li-ion pack voltage -> percent, for a pack under the tablet's load (a few
 * hundred mA). Anchors: M5Stack's runtime test counts 8.23 V as full and 6.0 V
 * as the point where the pack shuts itself off; 6.8 V ~ 15 %. An estimate only:
 * a resting pack reads higher, a charging pack much higher. */
static const float CURVE[][2] = {
    { 6.00f, 0 }, { 6.40f, 5 }, { 6.80f, 15 }, { 7.00f, 25 }, { 7.20f, 40 }, { 7.40f, 55 },
    { 7.60f, 68 }, { 7.80f, 80 }, { 8.00f, 90 }, { 8.20f, 98 }, { 8.30f, 100 },
};
#define CURVE_N (sizeof(CURVE) / sizeof(CURVE[0]))

int tab5_battery_percent_from_volts(float v)
{
    if (v <= CURVE[0][0]) {
        return 0;
    }
    for (int i = 1; i < (int)CURVE_N; i++) {
        if (v < CURVE[i][0]) {
            float f = (v - CURVE[i - 1][0]) / (CURVE[i][0] - CURVE[i - 1][0]);
            return (int)(CURVE[i - 1][1] + f * (CURVE[i][1] - CURVE[i - 1][1]) + 0.5f);
        }
    }
    return 100;
}

/* ---- INA226 ------------------------------------------------------------------------- */

static esp_err_t ina_read(uint8_t reg, uint16_t *v)
{
    uint8_t b[2] = { 0, 0 };
    esp_err_t err = i2c_master_transmit_receive(s_ina, &reg, 1, b, 2, 50);
    *v = (uint16_t)(b[0] << 8 | b[1]);
    return err;
}

/* With s_i2c_mutex held. */
static bool ina_ready(void)
{
    if (s_ina_ok) {
        return true;
    }
    if (s_init_tries >= INIT_TRIES) {
        return false;
    }
    s_init_tries++;
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (!bus) {
        return false;
    }
    if (!s_ina) {
        i2c_device_config_t cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = INA226_ADDR, .scl_speed_hz = 400000,
        };
        if (i2c_master_bus_add_device(bus, &cfg, &s_ina) != ESP_OK) {
            s_ina = NULL;
            return false;
        }
    }
    /* average 16 readings of 1.1 ms, shunt + bus continuous (as M5Stack's library) */
    uint8_t w[3] = { 0x00, 0x45, 0x27 };
    uint16_t id = 0;
    if (i2c_master_transmit(s_ina, w, 3, 50) != ESP_OK || ina_read(0xFE, &id) != ESP_OK) {
        ESP_LOGW(TAG, "INA226 at 0x%02x did not answer (try %d of %d)", INA226_ADDR, s_init_tries, INIT_TRIES);
        return false;
    }
    ESP_LOGI(TAG, "INA226 at 0x%02x, manufacturer id 0x%04x (expect 0x5449)", INA226_ADDR, id);
    s_ina_ok = true;
    return true;
}

static esp_err_t read_chip(float *volts, float *ma)
{
    esp_err_t err = ESP_ERR_NOT_FOUND;
    xSemaphoreTake(s_i2c_mutex, portMAX_DELAY);
    if (ina_ready()) {
        uint16_t shunt, bus;
        err = ina_read(0x01, &shunt);
        if (err == ESP_OK) {
            err = ina_read(0x02, &bus);
        }
        if (err == ESP_OK) {
            *volts = bus * 1.25e-3f;                                 /* 1.25 mV per step */
            /* 2.5 uV per step across 5 mOhm; wired so that charging reads negative */
            *ma = -((int16_t)shunt * 2.5e-6f / SHUNT_OHM) * 1000.0f;
        }
    }
    xSemaphoreGive(s_i2c_mutex);
    return err;
}

esp_err_t tab5_battery_sample(float *volts, float *ma)
{
    portENTER_CRITICAL(&s_mux);
    bool inj = s_inject;
    float iv = s_inj_v, ima = s_inj_ma;
    portEXIT_CRITICAL(&s_mux);
    if (inj) {
        *volts = iv;
        *ma = ima;
        return ESP_OK;
    }
    if (!s_i2c_mutex) {
        return ESP_ERR_INVALID_STATE;
    }
    return read_chip(volts, ma);
}

void tab5_battery_inject(float volts, float ma)
{
    portENTER_CRITICAL(&s_mux);
    s_inject = true;
    s_inj_v = volts;
    s_inj_ma = ma;
    s_inj_gen++;
    portEXIT_CRITICAL(&s_mux);
    if (s_task) {
        xTaskNotifyGive(s_task);        /* read again now, not in up to a second */
    }
}

void tab5_battery_inject_off(void)
{
    portENTER_CRITICAL(&s_mux);
    s_inject = false;
    s_inj_gen++;
    portEXIT_CRITICAL(&s_mux);
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

bool tab5_battery_injecting(void)
{
    return s_inject;
}

/* ---- state (task) ------------------------------------------------------------------- */

static tab5_battery_state_t level_for(float v, bool charging, tab5_battery_state_t cur)
{
    if (charging) {
        return TAB5_BATTERY_OK;
    }
    if (cur == TAB5_BATTERY_CRITICAL) {
        return v < CRIT_V + HYST_V ? TAB5_BATTERY_CRITICAL : v < LOW_V + HYST_V ? TAB5_BATTERY_LOW : TAB5_BATTERY_OK;
    }
    if (v < CRIT_V) {
        return TAB5_BATTERY_CRITICAL;
    }
    if (cur == TAB5_BATTERY_LOW) {
        return v < LOW_V + HYST_V ? TAB5_BATTERY_LOW : TAB5_BATTERY_OK;
    }
    return v < LOW_V ? TAB5_BATTERY_LOW : TAB5_BATTERY_OK;
}

static void battery_task(void *arg)
{
    float smooth = 0;
    uint32_t gen = 0;
    tab5_battery_state_t state = TAB5_BATTERY_NONE, pending = TAB5_BATTERY_NONE;
    int pending_n = 0, fails = 0;
    for (;;) {
        float v = 0, ma = 0;
        esp_err_t err = tab5_battery_sample(&v, &ma);
        if (err != ESP_OK && s_ina_ok && ++fails < 3) {
            /* one failed read (busy bus): keep the last reading rather than "no battery" */
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
            continue;
        }
        if (err == ESP_OK) {
            fails = 0;
        }
        portENTER_CRITICAL(&s_mux);
        bool inj = s_inject;
        uint32_t g = s_inj_gen;
        portEXIT_CRITICAL(&s_mux);

        tab5_battery_t b = { .sensor_ok = err == ESP_OK, .injected = inj, .percent = -1 };
        b.present = b.sensor_ok && v >= PRESENT_V;
        if (b.present) {
            b.volts = v;
            b.ma = ma;
            b.charging = ma > CHARGING_MA;
            /* smoothing: ~6 s time constant; restarts when a pack appears or on inject/real */
            if (state == TAB5_BATTERY_NONE || g != gen) {
                smooth = v;
            } else {
                smooth += 0.15f * (v - smooth);
            }
            b.percent = tab5_battery_percent_from_volts(smooth);
            tab5_battery_state_t want = level_for(v, b.charging, state == TAB5_BATTERY_NONE ? TAB5_BATTERY_OK : state);
            if (state == TAB5_BATTERY_NONE || (b.charging && want == TAB5_BATTERY_OK)) {
                state = want;           /* a pack just appeared, or charging: no waiting */
                pending_n = 0;
            } else if (want != state) {
                pending_n = want == pending ? pending_n + 1 : 1;
                pending = want;
                if (pending_n >= PERSIST_S) {
                    state = want;
                    pending_n = 0;
                }
            } else {
                pending_n = 0;
            }
        } else {
            b.volts = err == ESP_OK ? v : 0;
            b.ma = err == ESP_OK ? ma : 0;
            state = TAB5_BATTERY_NONE;
            pending_n = 0;
        }
        gen = g;
        b.state = state;

        portENTER_CRITICAL(&s_mux);
        tab5_battery_state_t old = s_info.state;
        s_info = b;
        portEXIT_CRITICAL(&s_mux);
        if (old != state) {
            ESP_LOGI(TAG, "battery %s: %d mV, %d mA, ~%d %%%s", tab5_battery_state_name(state), (int)(v * 1000),
                     (int)ma, b.percent, inj ? " (injected)" : "");
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
    }
}

/* ---- getters ------------------------------------------------------------------------ */

bool tab5_battery_get(tab5_battery_t *info)
{
    portENTER_CRITICAL(&s_mux);
    *info = s_info;
    portEXIT_CRITICAL(&s_mux);
    return info->present;
}

#define GETTER(type, name, expr) \
    type name(void) { tab5_battery_t b; tab5_battery_get(&b); return (expr); }
GETTER(bool, tab5_battery_present, b.present)
GETTER(float, tab5_battery_volts, b.volts)
GETTER(float, tab5_battery_ma, b.ma)
GETTER(bool, tab5_battery_charging, b.charging)
GETTER(int, tab5_battery_percent, b.percent)
GETTER(tab5_battery_state_t, tab5_battery_state, b.state)

const char *tab5_battery_state_name(tab5_battery_state_t st)
{
    switch (st) {
    case TAB5_BATTERY_OK:       return "ok";
    case TAB5_BATTERY_LOW:      return "low";
    case TAB5_BATTERY_CRITICAL: return "critical";
    default:                    return "none";
    }
}

/* ---- screen (lv_timer, LVGL lock held) ---------------------------------------------- */

#define COL_OUTLINE 0x9aa7b4
#define COL_OK      0x4caf50
#define COL_LOW     0xffb300
#define COL_CRIT    0xef5350
#define COL_BOLT    0xffd740

static struct {
    lv_obj_t *ind, *bolt, *pct, *fill;        /* menu header indicator (NULL in standalone builds) */
    lv_obj_t *toast, *banner, *banner_label;
    int toast_age;
    tab5_battery_state_t shown;              /* state the warnings last reacted to */
} u;

void tab5_battery_menu_attach(lv_obj_t *menu)
{
    /* top right of the menu header, level with the title; nothing else is there */
    lv_obj_t *c = lv_obj_create(menu);
    lv_obj_remove_style_all(c);
    lv_obj_set_size(c, LV_SIZE_CONTENT, 32);
    lv_obj_align(c, LV_ALIGN_TOP_RIGHT, -24, 30);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(c, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(c, 8, 0);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(c, LV_OBJ_FLAG_HIDDEN);

    u.bolt = lv_label_create(c);
    lv_label_set_text(u.bolt, LV_SYMBOL_CHARGE);
    lv_obj_set_style_text_font(u.bolt, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(u.bolt, lv_color_hex(COL_BOLT), 0);

    u.pct = lv_label_create(c);
    lv_label_set_text(u.pct, "");
    lv_obj_set_style_text_font(u.pct, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(u.pct, lv_color_hex(COL_OUTLINE), 0);

    lv_obj_t *body = lv_obj_create(c);          /* battery outline */
    lv_obj_remove_style_all(body);
    lv_obj_set_size(body, 44, 22);
    lv_obj_set_style_border_width(body, 2, 0);
    lv_obj_set_style_border_color(body, lv_color_hex(COL_OUTLINE), 0);
    lv_obj_set_style_radius(body, 4, 0);
    lv_obj_set_style_pad_all(body, 3, 0);
    lv_obj_remove_flag(body, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    u.fill = lv_obj_create(body);
    lv_obj_remove_style_all(u.fill);
    lv_obj_set_style_bg_opa(u.fill, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(u.fill, 1, 0);
    lv_obj_set_size(u.fill, 0, lv_pct(100));
    lv_obj_t *nub = lv_obj_create(c);           /* the + terminal */
    lv_obj_remove_style_all(nub);
    lv_obj_set_size(nub, 4, 10);
    lv_obj_set_style_bg_opa(nub, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(nub, lv_color_hex(COL_OUTLINE), 0);
    lv_obj_set_style_margin_left(nub, -8, 0);    /* touch the outline (cancels the row gap) */
    u.ind = c;
}

static void toast_clicked(lv_event_t *e)
{
    lv_obj_delete_async(u.toast);
    u.toast = NULL;
}

static void show_toast(const tab5_battery_t *b)
{
    if (u.toast) {
        return;
    }
    lv_obj_t *t = lv_obj_create(lv_layer_top());
    lv_obj_set_width(t, 640);
    lv_obj_set_height(t, LV_SIZE_CONTENT);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, TAB5_TOPBAR_H + 16);
    lv_obj_set_style_bg_color(t, lv_color_hex(0x2b2200), 0);
    lv_obj_set_style_bg_opa(t, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(t, lv_color_hex(COL_LOW), 0);
    lv_obj_set_style_border_width(t, 2, 0);
    lv_obj_set_style_radius(t, 16, 0);
    lv_obj_set_style_pad_all(t, 18, 0);
    lv_obj_set_style_shadow_width(t, 0, 0);
    lv_obj_remove_flag(t, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(t, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(t, toast_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = lv_label_create(t);
    lv_obj_set_width(l, lv_pct(100));
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_label_set_text_fmt(l, LV_SYMBOL_BATTERY_1 "  Battery low: about %d %% left.\n"
                          "Plug in USB-C to charge. (Tap to close)", b->percent);
    u.toast = t;
    u.toast_age = 0;
}

static void hide_toast(void)
{
    if (u.toast) {
        lv_obj_delete(u.toast);
        u.toast = NULL;
    }
}

static void show_banner(const tab5_battery_t *b)
{
    if (!u.banner) {
        /* bottom of the screen, small; not clickable, so taps still reach what is under it */
        lv_obj_t *t = lv_obj_create(lv_layer_top());
        lv_obj_remove_style_all(t);
        lv_obj_set_size(t, TAB5_SCREEN_W, LV_SIZE_CONTENT);
        lv_obj_align(t, LV_ALIGN_BOTTOM_MID, 0, 0);
        lv_obj_set_style_bg_color(t, lv_color_hex(0xb71c1c), 0);
        lv_obj_set_style_bg_opa(t, LV_OPA_COVER, 0);
        lv_obj_set_style_pad_hor(t, 20, 0);
        lv_obj_set_style_pad_ver(t, 10, 0);
        lv_obj_remove_flag(t, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        u.banner_label = lv_label_create(t);
        lv_obj_set_width(u.banner_label, lv_pct(100));
        lv_label_set_long_mode(u.banner_label, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(u.banner_label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(u.banner_label, &lv_font_montserrat_20, 0);
        lv_obj_set_style_text_color(u.banner_label, lv_color_white(), 0);
        u.banner = t;
    }
    char txt[160];
    snprintf(txt, sizeof(txt), LV_SYMBOL_WARNING "  Battery critical (%d.%d V): switches off soon. Plug in USB-C.", (int)b->volts, (int)(b->volts * 10) % 10);
    if (strcmp(lv_label_get_text(u.banner_label), txt)) {
        lv_label_set_text(u.banner_label, txt);
    }
}

static void hide_banner(void)
{
    if (u.banner) {
        lv_obj_delete(u.banner);
        u.banner = NULL;
        u.banner_label = NULL;
    }
}

static void ui_tick(lv_timer_t *t)
{
    tab5_battery_t b;
    tab5_battery_get(&b);

    if (u.ind) {
        if (!b.present) {
            lv_obj_add_flag(u.ind, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(u.ind, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text_fmt(u.pct, "%d %%", b.percent);
            if (b.charging) {
                lv_obj_remove_flag(u.bolt, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(u.bolt, LV_OBJ_FLAG_HIDDEN);
            }
            uint32_t col = b.charging || b.state == TAB5_BATTERY_OK ? COL_OK
                           : b.state == TAB5_BATTERY_LOW ? COL_LOW : COL_CRIT;
            lv_obj_set_style_bg_color(u.fill, lv_color_hex(col), 0);
            int w = 34 * b.percent / 100;            /* inner width of the outline */
            lv_obj_set_width(u.fill, w < 2 ? 2 : w);
        }
    }

    /* warnings: none without a pack or while charging */
    tab5_battery_state_t st = (b.present && !b.charging) ? b.state : TAB5_BATTERY_OK;
    if (st == TAB5_BATTERY_CRITICAL) {
        hide_toast();
        show_banner(&b);
    } else {
        hide_banner();
        if (st == TAB5_BATTERY_LOW && u.shown != TAB5_BATTERY_LOW && u.shown != TAB5_BATTERY_CRITICAL) {
            show_toast(&b);         /* once, when the pack first drops to low */
        }
        if (st != TAB5_BATTERY_LOW) {
            hide_toast();
        }
    }
    if (u.toast && ++u.toast_age >= TOAST_S) {
        hide_toast();
    }
    u.shown = st;
}

/* ---- remote command ----------------------------------------------------------------- */

static void reply_status(void)
{
    tab5_battery_t b;
    tab5_battery_get(&b);
    tab5_remote_reply("battery %s present %s volts %.3f ma %+.0f charging %s percent %d state %s%s",
                      b.sensor_ok ? "sensor_ok" : "sensor_missing", b.present ? "yes" : "no", (double)b.volts,
                      (double)b.ma, b.charging ? "yes" : "no", b.percent, tab5_battery_state_name(b.state),
                      b.injected ? " (injected)" : "");
    tab5_lock(-1);
    const char *shown = u.banner ? "critical_banner" : u.toast ? "low_message" : "none";
    bool ind = u.ind && !lv_obj_has_flag(u.ind, LV_OBJ_FLAG_HIDDEN);
    tab5_unlock();
    tab5_remote_reply("indicator %s warning %s thresholds low %d mV critical %d mV (estimates)",
                      u.ind ? (ind ? "shown" : "hidden") : "no_menu", shown,
                      CONFIG_TAB5_BATTERY_LOW_MV, CONFIG_TAB5_BATTERY_CRITICAL_MV);
    if (s_task) {
        tab5_remote_reply("task stack free %u bytes", (unsigned)uxTaskGetStackHighWaterMark(s_task));
    }
}

static void cmd_battery(const char *args)
{
    char buf[64];
    strlcpy(buf, args ? args : "", sizeof(buf));
    char *argv[4];
    int argc = tab5_remote_split(buf, argv, 4);
    const char *sub = argc ? argv[0] : "status";
    if (!strcmp(sub, "inject") && argc == 3) {
        float v = strtof(argv[1], NULL), ma = strtof(argv[2], NULL);
        tab5_battery_inject(v, ma);
        tab5_remote_reply("injecting %.2f V %+.0f mA until 'battery real' (state changes after ~%d s)",
                          (double)v, (double)ma, PERSIST_S);
    } else if (!strcmp(sub, "real")) {
        tab5_battery_inject_off();
        tab5_remote_reply("using the INA226 again");
    } else if (!strcmp(sub, "status")) {
        reply_status();
    } else {
        tab5_remote_reply("battery [status] | inject VOLTS MILLIAMPS | real   (+mA = charging, below 5 V = no battery)");
        if (strcmp(sub, "help")) {
            tab5_remote_reply("error: bad arguments");
        }
    }
}

/* ---- start -------------------------------------------------------------------------- */

void tab5_battery_start(void)
{
    s_i2c_mutex = xSemaphoreCreateMutexStatic(&s_i2c_mutex_buf);
    tab5_remote_add_command("battery", "status | inject VOLTS MA | real (indicator + low-battery warning)",
                            cmd_battery);
    if (MONITOR) {
        /* Stack in PSRAM (internal RAM is scarce). Allowed because this task never
         * writes flash and never ends; the I2C interrupt is not IRAM-safe in this
         * configuration, so it never touches the PSRAM stack while the cache is off. */
        if (xTaskCreatePinnedToCoreWithCaps(battery_task, "tab5_batt", 4096, NULL, 2, &s_task, 0,
                                            MALLOC_CAP_SPIRAM) != pdPASS) {
            ESP_LOGE(TAG, "no memory for the battery task: no indicator, no warnings");
            return;
        }
        tab5_lock(-1);
        lv_timer_create(ui_tick, 1000, NULL);
        tab5_unlock();
    }
}
