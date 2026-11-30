/*
 * Tab5 motion sensor helper: reads the BMI270 accelerometer + gyroscope in a
 * small background task and keeps the latest sample for tab5_imu_read().
 *
 * The chip sits on the board's internal I2C bus (address 0x68), the same bus
 * as the touch panel, RTC and IO expanders; the BSP owns the bus.
 * The driver is the registry component espressif/bmi270 (pulled in by the BSP).
 *
 * For tests with nobody holding the board, the remote command "imu" replaces
 * the sensor values (see tab5_imu.h).
 */
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "bsp/m5stack_tab5.h"
#include "bmi270.h"
#include "tab5.h"
#include "tab5_imu.h"

static const char *TAG = "tab5_imu";

/*
 * Chip axes -> screen axes. The BMI270's own x/y/z are fixed by how it is
 * soldered on the board; these lines turn them into the screen axes described
 * in tab5_imu.h. The gyroscope uses the same lines: each rotation rate is
 * about the same screen direction, positive by the right-hand rule (thumb
 * along the axis, fingers curl the positive way); for z, which points at you,
 * positive = turning counter-clockwise as you look at the screen.
 *
 * Where this comes from:
 *  - M5Stack's axis drawing (docs.m5stack.com/en/core/Tab5, "IMU Triaxial
 *    Direction", image IMU-Tab5.jpg): landscape with the USB ports on the
 *    right; chip X+ points to the front long edge, Y+ to the left short side,
 *    Z+ into the screen.
 *  - Portrait as drawn here = that landscape turned with the USB side up
 *    (M5Stack's landscape firmware uses LVGL rotation 90), so: front long edge
 *    = right edge of the portrait screen = chip X+, left short side = bottom
 *    edge = chip Y+, out of the screen = chip Z-.
 *  - Bench board lying still: chip z reads -0.99 g, i.e. lying screen up.
 *    That confirms the z line only.
 * Note: screen x right / y down / z out is a mirror-image ("left-handed")
 * set of axes, so this mapping is a mirror too; that is expected.
 * x and y NOT yet checked by hand: tilt the right edge down and `imu status`
 * must show a_g x going negative (tilt x positive); bottom edge down: y negative.
 * M5Stack's factory firmware (hal_imu.cpp) implies the opposite x and y signs
 * for its accelerometer; if the hands-on check disagrees with these lines,
 * negate both SCREEN_X and SCREEN_Y.
 */
#define SCREEN_X(c) ((c)[0])
#define SCREEN_Y(c) ((c)[1])
#define SCREEN_Z(c) (-(c)[2])

typedef enum { SRC_REAL, SRC_INJECT, SRC_PLAY } src_t;

static struct {
    SemaphoreHandle_t mutex;      /* protects refcount / task start+stop */
    SemaphoreHandle_t done;       /* given by the task when it exits */
    portMUX_TYPE lock;            /* protects the fields below */
    int refs;
    int rate_hz;
    volatile bool stop;
    TaskHandle_t task;
    bmi270_handle_t *dev;         /* created once, kept across stop/start */
    esp_err_t dev_err;
    tab5_imu_sample_t latest;
    float raw[6];                 /* last real chip reading, chip axes */
    bool have;
    uint32_t count;
    src_t src;
    float inj[6];                 /* injected ax ay az gx gy gz */
    int play;                     /* script index while src == SRC_PLAY */
    int64_t play_t0;
    src_t after_play;
} s = { .lock = portMUX_INITIALIZER_UNLOCKED };

/* ---- scripted motions for `imu play` -------------------------------------------- */

static const char *const k_scripts[] = { "tilt", "shake", "spin", "rotate" };
static const float k_script_s[] = { 6.0f, 1.5f, 2.0f, 8.0f };
#define NSCRIPTS (int)(sizeof(k_scripts) / sizeof(k_scripts[0]))

/* Fill v[6] for script `n` at time t seconds. Returns false when it is over. */
static bool script_value(int n, float t, float v[6])
{
    memset(v, 0, 6 * sizeof(float));
    v[2] = 1.0f;
    if (t >= k_script_s[n]) {
        return false;
    }
    const float pi = 3.14159265f;
    switch (n) {
    case 0: {   /* tilt: lean 20 degrees and go once around the circle */
        float lean = 20.0f * pi / 180.0f, dir = 2 * pi * t / k_script_s[n];
        v[0] = -sinf(lean) * cosf(dir);
        v[1] = -sinf(lean) * sinf(dir);
        v[2] = cosf(lean);
        break;
    }
    case 1:     /* shake: +-2.5 g left-right at 6 Hz */
        v[0] = 2.5f * sinf(2 * pi * 6 * t);
        v[5] = 300.0f * cosf(2 * pi * 6 * t);
        break;
    case 2:     /* spin: lying flat, turning 180 deg/s */
        v[5] = 180.0f;
        break;
    case 3: {   /* rotate: held upright, then turned to each side (2 s each) */
        static const float g[4][3] = { { 0, -1, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 1, 0, 0 } };
        int k = (int)(t / 2.0f) & 3;
        v[0] = g[k][0];
        v[1] = g[k][1];
        v[2] = g[k][2];
        break;
    }
    }
    return true;
}

/* ---- sampling task --------------------------------------------------------------- */

static float clamp1(float v)
{
    return v > 1 ? 1 : v < -1 ? -1 : v;
}

static esp_err_t sensor_on(void)
{
    if (!s.dev) {
        bmi270_driver_config_t dc = {
            .addr = BMI270_I2C_ADDRESS_L,
            .interface = BMI270_USE_I2C,
            .i2c_bus = bsp_i2c_get_handle(),
        };
        if (!dc.i2c_bus) {
            return ESP_ERR_INVALID_STATE;
        }
        esp_err_t err = bmi270_create(&dc, &s.dev);   /* ~0.2 s: uploads the chip's config */
        if (err != ESP_OK) {
            s.dev = NULL;
            return err;
        }
    }
    bmi270_config_t cfg = {
        .acce_odr = s.rate_hz > 100 ? BMI270_ACC_ODR_400_HZ : BMI270_ACC_ODR_200_HZ,
        .acce_range = BMI270_ACC_RANGE_4_G,
        .gyro_odr = s.rate_hz > 100 ? BMI270_GYR_ODR_400_HZ : BMI270_GYR_ODR_200_HZ,
        .gyro_range = BMI270_GYR_RANGE_1000_DPS,
    };
    return bmi270_start(s.dev, &cfg);
}

static void imu_task(void *arg)
{
    s.dev_err = sensor_on();
    if (s.dev_err != ESP_OK) {
        ESP_LOGE(TAG, "BMI270 not available (%s); only injected values will work",
                 esp_err_to_name(s.dev_err));
    } else {
        ESP_LOGI(TAG, "BMI270 running, %d Hz", s.rate_hz);
    }
    TickType_t period = pdMS_TO_TICKS(1000 / s.rate_hz);
    if (period < 1) {
        period = 1;
    }
    TickType_t wake = xTaskGetTickCount();
    while (!s.stop) {
        float v[6], raw[6];
        bool ok = false, real_ok = false;
        if (s.dev_err == ESP_OK &&
            bmi270_get_acce_data(s.dev, &raw[0], &raw[1], &raw[2]) == ESP_OK &&
            bmi270_get_gyro_data(s.dev, &raw[3], &raw[4], &raw[5]) == ESP_OK) {
            real_ok = true;
        }
        int64_t now = esp_timer_get_time();

        portENTER_CRITICAL(&s.lock);
        if (real_ok) {
            memcpy(s.raw, raw, sizeof(raw));
        }
        if (s.src == SRC_PLAY && !script_value(s.play, (now - s.play_t0) / 1e6f, v)) {
            s.src = s.after_play;
        }
        if (s.src == SRC_PLAY) {
            ok = true;
        } else if (s.src == SRC_INJECT) {
            memcpy(v, s.inj, sizeof(v));
            ok = true;
        } else if (real_ok) {
            v[0] = SCREEN_X(raw);
            v[1] = SCREEN_Y(raw);
            v[2] = SCREEN_Z(raw);
            v[3] = SCREEN_X(raw + 3);
            v[4] = SCREEN_Y(raw + 3);
            v[5] = SCREEN_Z(raw + 3);
            ok = true;
        }
        if (ok) {
            s.latest = (tab5_imu_sample_t) {
                .ax = v[0], .ay = v[1], .az = v[2],
                .gx = v[3], .gy = v[4], .gz = v[5],
                /* the part of gravity along the screen: a ball would roll this way */
                .tilt_x = clamp1(-v[0]), .tilt_y = clamp1(-v[1]),
                .t_us = now,
            };
            s.have = true;
            s.count++;
        }
        portEXIT_CRITICAL(&s.lock);
        vTaskDelayUntil(&wake, period);
    }
    if (s.dev && s.dev_err == ESP_OK) {
        bmi270_stop(s.dev);   /* sensor blocks off: saves power */
    }
    xSemaphoreGive(s.done);
    vTaskDelete(NULL);
}

/* ---- public API ------------------------------------------------------------------ */

static void init_once(void)
{
    static portMUX_TYPE m = portMUX_INITIALIZER_UNLOCKED;
    portENTER_CRITICAL(&m);
    bool need = (s.mutex == NULL);
    portEXIT_CRITICAL(&m);
    if (need) {
        SemaphoreHandle_t mx = xSemaphoreCreateMutex();
        SemaphoreHandle_t dn = xSemaphoreCreateBinary();
        portENTER_CRITICAL(&m);
        if (!s.mutex) {
            s.mutex = mx;
            s.done = dn;
            mx = dn = NULL;
        }
        portEXIT_CRITICAL(&m);
        if (mx) {
            vSemaphoreDelete(mx);
            vSemaphoreDelete(dn);
        }
    }
}

esp_err_t tab5_imu_start(int rate_hz)
{
    init_once();
    xSemaphoreTake(s.mutex, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (s.refs == 0) {
        s.rate_hz = rate_hz < 10 ? 10 : rate_hz > 400 ? 400 : rate_hz;
        s.stop = false;
        s.have = false;
        s.count = 0;
        /* internal-RAM stack: the task talks to I2C and must not run from PSRAM */
        if (xTaskCreate(imu_task, "tab5_imu", 4096, NULL, 4, &s.task) != pdPASS) {
            err = ESP_ERR_NO_MEM;
        }
    }
    if (err == ESP_OK) {
        s.refs++;
    }
    xSemaphoreGive(s.mutex);
    return err;
}

void tab5_imu_stop(void)
{
    init_once();
    xSemaphoreTake(s.mutex, portMAX_DELAY);
    if (s.refs > 0 && --s.refs == 0) {
        s.stop = true;
        xSemaphoreTake(s.done, portMAX_DELAY);   /* at most one sample period + first init */
        s.task = NULL;
        s.have = false;
    }
    xSemaphoreGive(s.mutex);
}

bool tab5_imu_read(tab5_imu_sample_t *out)
{
    portENTER_CRITICAL(&s.lock);
    bool have = s.have;
    if (have && out) {
        *out = s.latest;
    }
    portEXIT_CRITICAL(&s.lock);
    return have;
}

/* ---- remote command "imu" -------------------------------------------------------- */

static void cmd_imu(const char *args)
{
    char buf[160];
    strlcpy(buf, args ? args : "", sizeof(buf));
    char *argv[8];
    int argc = tab5_remote_split(buf, argv, 8);
    const char *sub = argc ? argv[0] : "status";

    if (!strcmp(sub, "inject") && (argc == 4 || argc == 7)) {
        float v[6] = { 0 };
        for (int i = 1; i < argc; i++) {
            v[i - 1] = strtof(argv[i], NULL);
        }
        portENTER_CRITICAL(&s.lock);
        memcpy(s.inj, v, sizeof(v));
        s.src = SRC_INJECT;
        portEXIT_CRITICAL(&s.lock);
        tab5_remote_reply("injecting a=(%.2f %.2f %.2f) g=(%.1f %.1f %.1f) until 'imu real'",
                          v[0], v[1], v[2], v[3], v[4], v[5]);
    } else if (!strcmp(sub, "real")) {
        portENTER_CRITICAL(&s.lock);
        s.src = SRC_REAL;
        portEXIT_CRITICAL(&s.lock);
        tab5_remote_reply("using the real sensor");
    } else if (!strcmp(sub, "play") && argc == 2) {
        int n = 0;
        while (n < NSCRIPTS && strcmp(argv[1], k_scripts[n])) {
            n++;
        }
        if (n == NSCRIPTS) {
            tab5_remote_reply("error: unknown script; try tilt, shake, spin, rotate");
            return;
        }
        portENTER_CRITICAL(&s.lock);
        if (s.src != SRC_PLAY) {
            s.after_play = s.src;
        }
        s.play = n;
        s.play_t0 = esp_timer_get_time();
        s.src = SRC_PLAY;
        portEXIT_CRITICAL(&s.lock);
        tab5_remote_reply("playing '%s' for %.1f s", k_scripts[n], k_script_s[n]);
    } else if (!strcmp(sub, "status")) {
        tab5_imu_sample_t v;
        float raw[6];
        portENTER_CRITICAL(&s.lock);
        bool have = s.have;
        v = s.latest;
        memcpy(raw, s.raw, sizeof(raw));
        src_t src = s.src;
        uint32_t count = s.count;
        portEXIT_CRITICAL(&s.lock);
        static const char *const srcs[] = { "real", "inject", "play" };
        tab5_remote_reply("running %s users %d rate_hz %d source %s sensor %s samples %lu",
                          s.task ? "yes" : "no", s.refs, s.rate_hz, srcs[src],
                          s.dev ? (s.dev_err == ESP_OK ? "ok" : esp_err_to_name(s.dev_err)) : "not-started",
                          (unsigned long)count);
        if (have) {
            tab5_remote_reply("a_g %.3f %.3f %.3f", v.ax, v.ay, v.az);
            tab5_remote_reply("gyro_dps %.2f %.2f %.2f", v.gx, v.gy, v.gz);
            tab5_remote_reply("tilt %.3f %.3f", v.tilt_x, v.tilt_y);
            tab5_remote_reply("raw_chip_a_g %.3f %.3f %.3f", raw[0], raw[1], raw[2]);
            tab5_remote_reply("raw_chip_gyro %.2f %.2f %.2f", raw[3], raw[4], raw[5]);
        } else {
            tab5_remote_reply("no sample (no demo has started the IMU; 'imu on' starts it)");
        }
    } else if (!strcmp(sub, "on")) {
        tab5_remote_reply(tab5_imu_start(100) == ESP_OK ? "started (100 Hz); 'imu off' to stop" : "error: start failed");
    } else if (!strcmp(sub, "off")) {
        tab5_imu_stop();
        tab5_remote_reply("stopped one user");
    } else {
        tab5_remote_reply("imu status | inject AX AY AZ [GX GY GZ] | real | play tilt|shake|spin|rotate | on | off");
        tab5_remote_reply("values in g and deg/s, screen axes: +x right, +y down, +z out of the screen");
        if (strcmp(sub, "help")) {
            tab5_remote_reply("error: bad arguments");
        }
    }
}

__attribute__((constructor)) static void tab5_imu_register(void)
{
    tab5_remote_add_command("imu", "status | inject AX AY AZ [GX GY GZ] | real | play NAME | on | off", cmd_imu);
}
