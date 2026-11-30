/*
 * Pine Drop: an endless downhill skiing game, steered by tilting the Tab5.
 *
 * How it draws (the interesting part for a game on a chip without a GPU):
 *   - The game does NOT use LVGL widgets for its picture. Its own task draws
 *     each frame as a 240 x 400 picture (a third of the screen size), with
 *     plain C (pd_gfx.c). Chunky 3x3 pixels are the art style.
 *   - It draws 40 rows at a time into a small buffer in fast internal RAM.
 *     The P4's PPA (a 2D copy/scale engine) scales each finished strip 3x
 *     straight into the display's frame buffer while the CPU draws the next
 *     strip into a second buffer. (Drawing the whole picture in PSRAM first
 *     was ~2.5x slower: PSRAM bandwidth is the bottleneck, the panel itself
 *     reads ~105 MB/s from it.)
 *   - LVGL only draws the tour's top bar; nothing of ours is an LVGL object, so
 *     LVGL never redraws over the game.
 *   - Frames are paced by a timer to the panel's refresh rate (~57 Hz).
 *
 * Input: tilt (common/tab5_imu) after a "hold it how you like, then tap" step;
 * dragging a finger also steers (and is the fallback without a tilt sensor).
 * Remote commands for testing without hands: `game help`.
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "nvs.h"
#include "driver/ppa.h"
#include "tab5.h"
#include "pd.h"
#if PD_HAVE_TAB5_IMU
#include "tab5_imu.h"
#endif
#if PD_HAVE_TAB5_AUDIO
#include "tab5_audio.h"
#endif

static const char *TAG = "pine_drop";

/* Frames are paced by the panel itself by default (tab5_display_wait_vsync):
 * one game frame per refresh, ~57 Hz on the ST7121 panel, ~48 Hz on ILI9881C.
 * `game pace HZ` switches to a timer (0 = as fast as possible, for measuring). */
#define PACE_VSYNC (-1.0f)
#define DEFAULT_PACE_HZ PACE_VSYNC
#define FB_W TAB5_SCREEN_W
#define FB_H TAB5_SCREEN_H
#define STRIP_H 40                /* rows of the small picture drawn at a time (19 KB) */

typedef enum { GS_TITLE, GS_CALIB, GS_COUNT, GS_PLAY, GS_PAUSE, GS_OVER } gstate_t;
static const char *const GS_NAME[] = { "title", "calibrate", "countdown", "play", "pause", "over" };

enum { CMD_NONE, CMD_START, CMD_PAUSE, CMD_RESUME, CMD_TITLE, CMD_CALIBRATE };

typedef struct {
    float fps_last, fps_min;
    uint32_t frames, late;
    uint64_t sum_interval_us, sum_work_us, sum_wait_us;
    uint32_t max_interval_us, max_work_us, max_wait_us;
    int64_t since_us;
} stats_t;

static struct {
    bool running;
    int view_h, fb_y0;
    px_t *buf[2];               /* two strip buffers in internal RAM */
    int cur;
    void *fb;
    ppa_client_handle_t ppa;
    SemaphoreHandle_t ppa_idle;
    TaskHandle_t task;
    SemaphoreHandle_t task_done;
    esp_timer_handle_t timer;
    volatile bool stop;
    world_t *w;
    gstate_t gs;
    float gs_t;
    uint32_t seed;
    bool run_is_bot;            /* this run was (partly) played by the bot: no best score */

    /* tilt */
    bool imu_started, imu_ok;
    float fax, fay, faz;        /* filtered acceleration */
    float tilt_x, tilt_y;
    bool cal_set;
    float cal_roll, cal_pitch;
    float imu_steer, imu_tuck;

    /* touch */
    bool tdown, tdrag;
    int t0x, t0y, tx, ty, tmoved;
    int64_t t0_us;
    bool tap;
    int tapx, tapy;

    /* what steers right now */
    const char *src;
    float steer, tuck;
    float touch_peak_steer, touch_peak_tuck;   /* strongest finger input of the last drag (for tests) */

    /* remote control */
    volatile int cmd;
    volatile bool ovr_tilt, autoplay;
    volatile float ovr_x, ovr_y;
    volatile float pace_hz;
    volatile bool sound;
    volatile bool stats_reset;
    volatile bool view3d;       /* behind-the-skier view instead of the top view */
    volatile bool bench_req, bench_done;
    float bench_ms[4];

    stats_t st;
    int fps_count;
    int64_t fps_t0;
    int best;
    bool new_best;
    bool audio_ok;
} s;

static bool s_cmd_registered;

/* ---- best score in NVS -------------------------------------------------------- */

static int best_load(void)
{
    nvs_handle_t h;
    uint32_t v = 0;
    if (nvs_open("pine_drop", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u32(h, "best", &v);
        nvs_close(h);
    }
    return (int)v;
}

static void view_save(bool v3d)
{
    nvs_handle_t h;
    if (nvs_open("pine_drop", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "view3d", v3d);
        nvs_commit(h);
        nvs_close(h);
    }
}

static bool view_load(void)
{
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open("pine_drop", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "view3d", &v);
        nvs_close(h);
    }
    return v != 0;
}

static void best_save(int v)
{
    nvs_handle_t h;
    if (nvs_open("pine_drop", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u32(h, "best", (uint32_t)v);
        nvs_commit(h);
        nvs_close(h);
    }
}

/* ---- sound effects (common/tab5_audio if present) ---------------------------------- */

static void sfx(int bits)
{
    if (!bits || !s.sound) {
        return;
    }
#if PD_HAVE_TAB5_AUDIO
    if (!s.audio_ok) {
        return;
    }
    if (bits & PD_SFX_GATE) {
        tab5_audio_tone_ex(&(tab5_tone_t) { .wave = TAB5_WAVE_SINE, .hz = 988, .ms = 70, .level = 35 });
        tab5_audio_tone_ex(&(tab5_tone_t) { .wave = TAB5_WAVE_SINE, .hz = 1319, .ms = 110, .level = 35, .delay_ms = 70 });
    }
    if (bits & PD_SFX_MISS) {
        tab5_audio_tone_ex(&(tab5_tone_t) { .wave = TAB5_WAVE_SQUARE, .hz = 220, .hz_end = 180, .ms = 160, .level = 18 });
    }
    if (bits & PD_SFX_JUMP) {
        tab5_audio_tone_ex(&(tab5_tone_t) { .wave = TAB5_WAVE_TRIANGLE, .hz = 300, .hz_end = 900, .ms = 220, .level = 30 });
    }
    if (bits & PD_SFX_LAND) {
        tab5_audio_tone_ex(&(tab5_tone_t) { .wave = TAB5_WAVE_NOISE, .hz = 1000, .ms = 90, .level = 25 });
    }
    if (bits & PD_SFX_CRASH) {
        tab5_audio_tone_ex(&(tab5_tone_t) { .wave = TAB5_WAVE_NOISE, .hz = 1000, .ms = 320, .level = 35, .release_ms = 200 });
        tab5_audio_tone_ex(&(tab5_tone_t) { .wave = TAB5_WAVE_SINE, .hz = 220, .hz_end = 70, .ms = 350, .level = 40 });
    }
#else
    /* SOUND HOOK: without common/tab5_audio there is no sound. Play effects for
     * PD_SFX_GATE / MISS / JUMP / LAND / CRASH here. */
#endif
}

/* ---- input ---------------------------------------------------------------------- */

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

static float dead(float v, float dz)
{
    return v > dz ? v - dz : v < -dz ? v + dz : 0;
}

/* Tilt as two angles that work at any holding angle:
 *   roll  = how far the right edge is lowered (steer), from the x component
 *   pitch = rotation around the screen's left-right axis (tuck / brake) */
static void tilt_angles(float *roll, float *pitch)
{
    float n = sqrtf(s.fax * s.fax + s.fay * s.fay + s.faz * s.faz);
    if (n < 0.2f) {
        *roll = *pitch = 0;
        return;
    }
    *roll = asinf(clampf(-s.fax / n, -1, 1)) * (180 / 3.14159265f);
    *pitch = atan2f(s.fay / n, s.faz / n) * (180 / 3.14159265f);
}

static void calibrate_now(void)
{
    tilt_angles(&s.cal_roll, &s.cal_pitch);
    s.cal_set = true;
    ESP_LOGI(TAG, "calibrated: roll %.1f pitch %.1f deg (a = %.2f %.2f %.2f)",
             s.cal_roll, s.cal_pitch, s.fax, s.fay, s.faz);
}

static void read_imu(float dt)
{
#if PD_HAVE_TAB5_IMU
    tab5_imu_sample_t smp;
    if (s.imu_started && tab5_imu_read(&smp)) {
        float k = s.imu_ok ? 1.0f - expf(-dt / 0.05f) : 1.0f;   /* 50 ms smoothing */
        s.fax += (smp.ax - s.fax) * k;
        s.fay += (smp.ay - s.fay) * k;
        s.faz += (smp.az - s.faz) * k;
        s.tilt_x = smp.tilt_x;
        s.tilt_y = smp.tilt_y;
        s.imu_ok = true;
    }
#endif
    if (s.imu_ok && s.cal_set) {
        float roll, pitch;
        tilt_angles(&roll, &pitch);
        float dp = pitch - s.cal_pitch;
        if (dp > 180) {
            dp -= 360;
        } else if (dp < -180) {
            dp += 360;
        }
        s.imu_steer = clampf(dead(roll - s.cal_roll, 1.5f) / 20.0f, -1, 1);   /* 21.5 deg = full */
        s.imu_tuck = clampf(dead(dp, 4.0f) / 16.0f, -1, 1);                  /* 20 deg = full */
    } else {
        s.imu_steer = s.imu_tuck = 0;
    }
}

static void read_touch(void)
{
    tab5_touch_point_t p[1];
    int n = tab5_touch_read(p, 1);
    int x = 0, y = 0;
    if (n > 0) {
        x = p[0].x / PD_SCALE;
        y = (p[0].y - s.fb_y0) / PD_SCALE;
        if (y < 0) {
            n = 0;              /* the tour's top bar (Back) is not ours */
        }
    }
    s.tap = false;
    if (n > 0 && !s.tdown) {
        s.tdown = true;
        s.touch_peak_steer = s.touch_peak_tuck = 0;
        s.t0x = s.tx = x;
        s.t0y = s.ty = y;
        s.tmoved = 0;
        s.t0_us = esp_timer_get_time();
    } else if (n > 0) {
        s.tx = x;
        s.ty = y;
        int m = abs(x - s.t0x) + abs(y - s.t0y);
        if (m > s.tmoved) {
            s.tmoved = m;
        }
    } else if (s.tdown) {
        s.tdown = false;
        if (s.tmoved < 14 && esp_timer_get_time() - s.t0_us < 450000) {
            s.tap = true;
            s.tapx = s.t0x;
            s.tapy = s.t0y;
        }
    }
}

/* ---- layout of the few buttons (small-picture coordinates) ------------------------- */
#define PAUSE_X 212
#define PAUSE_Y 3
#define PAUSE_S 24
#define BTN_W 170
#define BTN_H 32
static int btn_y(int i) { return s.view_h / 2 - 60 + i * 44; }

static bool in_rect(int x, int y, int rx, int ry, int rw, int rh)
{
    return x >= rx && y >= ry && x < rx + rw && y < ry + rh;
}

/* ---- game flow -------------------------------------------------------------------- */

static void set_state(gstate_t g)
{
    if (s.gs != g) {
        ESP_LOGI(TAG, "state %s -> %s", GS_NAME[s.gs], GS_NAME[g]);
    }
    s.gs = g;
    s.gs_t = 0;
}

static void new_world(void)
{
    s.seed = esp_random();
    world_reset(s.w, s.seed, s.view_h);
}

static void start_run(void)
{
    new_world();
    s.run_is_bot = s.autoplay;
    s.new_best = false;
    set_state(GS_COUNT);
}

static int total_score(const world_t *w)
{
    return w->score + (int)(w->y / PX_PER_M);
}

static void choose_input(bool bot)
{
    world_t *w = s.w;
    if (s.ovr_tilt) {
        s.steer = s.ovr_x;
        s.tuck = s.ovr_y;
        s.src = "remote";
    } else if (bot) {
        bot_think(w, &s.steer, &s.tuck);
        s.src = "autoplay";
    } else if (s.tdown && s.tdrag) {
        s.steer = clampf((s.tx - s.t0x) / 36.0f, -1, 1);
        s.tuck = clampf((s.t0y - s.ty) / 36.0f, -1, 1);
        s.src = "touch";
        if (fabsf(s.steer) > fabsf(s.touch_peak_steer)) {
            s.touch_peak_steer = s.steer;
        }
        if (fabsf(s.tuck) > fabsf(s.touch_peak_tuck)) {
            s.touch_peak_tuck = s.tuck;
        }
    } else if (s.imu_ok && s.cal_set) {
        s.steer = s.imu_steer;
        s.tuck = s.imu_tuck;
        s.src = "tilt";
    } else {
        s.steer = 0;
        s.tuck = 0;
        s.src = "none";
    }
    w->steer = s.steer;
    w->tuck = s.tuck;
}

static void handle_cmd(void)
{
    int c = s.cmd;
    s.cmd = CMD_NONE;
    switch (c) {
    case CMD_START:
        if (!s.cal_set && s.imu_ok) {
            calibrate_now();
        }
        start_run();
        break;
    case CMD_PAUSE:
        if (s.gs == GS_PLAY) {
            set_state(GS_PAUSE);
        }
        break;
    case CMD_RESUME:
        if (s.gs == GS_PAUSE) {
            set_state(GS_PLAY);
        }
        break;
    case CMD_TITLE:
        new_world();
        set_state(GS_TITLE);
        break;
    case CMD_CALIBRATE:
        if (s.imu_ok) {
            calibrate_now();
        }
        if (s.gs == GS_CALIB) {
            start_run();
        }
        break;
    default:
        break;
    }
}

static void logic(float dt)
{
    world_t *w = s.w;
    s.gs_t += dt;
    w->quiet = s.gs == GS_TITLE;
    switch (s.gs) {
    case GS_TITLE:
        choose_input(true);
        world_update(w, dt, s.view_h, false);
        if (w->over) {
            new_world();
        }
        if (s.tap) {
            if (s.imu_ok) {
                set_state(GS_CALIB);
            } else {
                start_run();
            }
        }
        break;
    case GS_CALIB:
        if (s.tap) {
            calibrate_now();
            start_run();
        }
        break;
    case GS_COUNT:
        choose_input(s.autoplay);
        if (s.gs_t > 1.6f) {
            set_state(GS_PLAY);
        }
        break;
    case GS_PLAY: {
        if (s.tdown && s.gs_t > 0 && !s.tdrag && !in_rect(s.t0x, s.t0y, PAUSE_X - 6, 0, PAUSE_S + 12, PAUSE_S + 10)) {
            s.tdrag = true;
        }
        if (!s.tdown) {
            s.tdrag = false;
        }
        if (s.tap && in_rect(s.tapx, s.tapy, PAUSE_X - 6, 0, PAUSE_S + 12, PAUSE_S + 10)) {
            set_state(GS_PAUSE);
            break;
        }
        if (s.autoplay || s.ovr_tilt) {
            s.run_is_bot = true;         /* driven by the bot or by remote commands */
        }
        choose_input(s.autoplay);
        world_update(w, dt, s.view_h, false);
        sfx(w->sfx);
        w->sfx = 0;
        if (w->over) {
            int sc = total_score(w);
            ESP_LOGI(TAG, "run over: score %d, %.0f m, gates %d/%d, jumps %d, %s",
                     sc, w->y / PX_PER_M, w->gates_ok, w->gates_ok + w->gates_missed, w->jumps,
                     s.run_is_bot ? "autoplay/remote (best not saved)" : "player");
            if (!s.run_is_bot && sc > s.best) {
                s.best = sc;
                s.new_best = true;
                best_save(sc);
            }
            set_state(GS_OVER);
        }
        break;
    }
    case GS_PAUSE:
        if (s.tap) {
            if (in_rect(s.tapx, s.tapy, (PD_W - BTN_W) / 2, btn_y(0), BTN_W, BTN_H)) {
                set_state(GS_PLAY);
            } else if (in_rect(s.tapx, s.tapy, (PD_W - BTN_W) / 2, btn_y(1), BTN_W, BTN_H) && s.imu_ok) {
                calibrate_now();
                set_state(GS_PLAY);
            } else if (in_rect(s.tapx, s.tapy, (PD_W - BTN_W) / 2, btn_y(2), BTN_W, BTN_H)) {
                s.view3d = !s.view3d;
                view_save(s.view3d);
            } else if (in_rect(s.tapx, s.tapy, (PD_W - BTN_W) / 2, btn_y(3), BTN_W, BTN_H)) {
                new_world();
                set_state(GS_TITLE);
            }
        }
        break;
    case GS_OVER:
        if ((s.tap && s.gs_t > 0.8f) || (s.autoplay && s.gs_t > 2.5f)) {
            if (s.autoplay) {
                start_run();
            } else {
                new_world();
                set_state(GS_TITLE);
            }
        }
        break;
    }
}

/* ---- screens drawn on top of the slope ------------------------------------------------ */

static void draw_button(canvas_t *c, int i, const char *label, bool enabled)
{
    int x = (PD_W - BTN_W) / 2, y = btn_y(i);
    gfx_fill(c, x, y, BTN_W, BTN_H, enabled ? RGB(40, 90, 170) : RGB(60, 66, 84));
    gfx_frame(c, x, y, BTN_W, BTN_H, RGB(200, 220, 255));
    gfx_text_c(c, PD_W / 2, y + 9, label, 2, enabled ? C_TEXT : RGB(150, 150, 160));
}

static void draw_hud(canvas_t *c)
{
    world_t *w = s.w;
    char t[32];
    gfx_darken(c, 0, 0, PD_W, 31);
    snprintf(t, sizeof(t), "%d", total_score(w));
    gfx_text(c, 5, 3, t, 2, C_TEXT);
    snprintf(t, sizeof(t), "%dM  %d KM/H", (int)(w->y / PX_PER_M), (int)(w->v / PX_PER_M * 3.6f));
    gfx_text(c, 5, 21, t, 1, RGB(190, 210, 255));
    if (w->combo > 1) {
        snprintf(t, sizeof(t), "*%d", w->combo);
        gfx_text(c, 104, 5, t, 2, C_GOLD);
    }
    for (int i = 0; i < w->lives; i++) {
        gfx_sprite(c, &pd_spr[SPR_HAT], 140 + i * 22, 8, false);
    }
    /* pause button */
    gfx_fill(c, PAUSE_X, PAUSE_Y, PAUSE_S, PAUSE_S, RGB(40, 60, 110));
    gfx_frame(c, PAUSE_X, PAUSE_Y, PAUSE_S, PAUSE_S, RGB(200, 220, 255));
    gfx_fill(c, PAUSE_X + 7, PAUSE_Y + 6, 4, 12, C_TEXT);
    gfx_fill(c, PAUSE_X + 13, PAUSE_Y + 6, 4, 12, C_TEXT);

    /* touch "joystick" while dragging */
    if (s.tdown && s.tdrag && !s.autoplay) {
        gfx_frame(c, s.t0x - 14, s.t0y - 14, 28, 28, RGB(120, 140, 200));
        gfx_fill(c, s.tx - 4, s.ty - 4, 8, 8, RGB(40, 90, 170));
    }
    if (s.autoplay) {
        gfx_text(c, 4, c->full_h - 11, "AUTOPLAY", 1, C_INK);
    }
    if (s.ovr_tilt) {
        gfx_text(c, PD_W - 42, c->full_h - 11, "REMOTE", 1, C_INK);
    }
}

static void draw_overlay(canvas_t *c)
{
    world_t *w = s.w;
    char t[40];
    int h = c->full_h;
    bool blink = fmodf(s.gs_t, 1.0f) < 0.65f;
    switch (s.gs) {
    case GS_TITLE:
        gfx_darken(c, 0, 8, PD_W, 104);
        gfx_text_c(c, PD_W / 2, 16, "PINE", 5, C_TEXT);
        gfx_text_c(c, PD_W / 2, 56, "DROP", 5, C_GOLD);
        gfx_text_c(c, PD_W / 2, 96, s.imu_ok ? "TILT TO STEER" : "DRAG TO STEER", 1, RGB(190, 210, 255));
        gfx_darken(c, 0, h - 96, PD_W, 70);
        if (blink) {
            gfx_text_c(c, PD_W / 2, h - 88, "TAP TO PLAY", 2, C_TEXT);
        }
        snprintf(t, sizeof(t), "BEST %d", s.best);
        gfx_text_c(c, PD_W / 2, h - 64, t, 2, C_GOLD);
        gfx_text_c(c, PD_W / 2, h - 42, "GATES, JUMPS, NO TREES", 1, RGB(190, 210, 255));
        break;
    case GS_CALIB: {
        gfx_darken(c, 0, 0, PD_W, h);
        int y = h / 2 - 140;
        gfx_text_c(c, PD_W / 2, y, "HOLD THE TABLET", 2, C_TEXT);
        gfx_text_c(c, PD_W / 2, y + 20, "THE WAY YOU LIKE", 2, C_TEXT);
        gfx_text_c(c, PD_W / 2, y + 40, "TO PLAY,", 2, C_TEXT);
        gfx_text_c(c, PD_W / 2, y + 62, "THEN TAP", 3, C_GOLD);
        /* live bubble: shows the sensor is alive */
        int cx = PD_W / 2, cy = h / 2 + 20;
        gfx_frame(c, cx - 40, cy - 40, 80, 80, RGB(120, 150, 220));
        gfx_fill(c, cx - 40, cy, 80, 1, RGB(80, 100, 160));
        gfx_fill(c, cx, cy - 40, 1, 80, RGB(80, 100, 160));
        int bx = cx + (int)(clampf(s.tilt_x, -1, 1) * 36), by = cy + (int)(clampf(s.tilt_y, -1, 1) * 36);
        gfx_fill(c, bx - 4, by - 4, 8, 8, C_GOLD);
        gfx_text_c(c, PD_W / 2, cy + 54, "TILT LEFT/RIGHT: STEER", 1, RGB(190, 210, 255));
        gfx_text_c(c, PD_W / 2, cy + 68, "TOP AWAY FROM YOU: TUCK", 1, RGB(190, 210, 255));
        gfx_text_c(c, PD_W / 2, cy + 82, "TOP TOWARD YOU: BRAKE", 1, RGB(190, 210, 255));
        break;
    }
    case GS_COUNT: {
        int n = 3 - (int)(s.gs_t / 0.45f);
        if (n > 0) {
            snprintf(t, sizeof(t), "%d", n);
            gfx_text_c(c, PD_W / 2, h / 2 - 60, t, 7, C_TEXT);
        } else {
            gfx_text_c(c, PD_W / 2, h / 2 - 60, "GO!", 7, C_GOLD);
        }
        if (!s.imu_ok && !s.autoplay) {
            gfx_text_c(c, PD_W / 2, h / 2 + 10, "DRAG A FINGER TO STEER", 1, C_INK);
        }
        break;
    }
    case GS_PAUSE:
        gfx_darken(c, 0, 31, PD_W, h - 31);
        gfx_text_c(c, PD_W / 2, btn_y(0) - 50, "PAUSED", 4, C_TEXT);
        draw_button(c, 0, "RESUME", true);
        draw_button(c, 1, "RECALIBRATE", s.imu_ok);
        draw_button(c, 2, s.view3d ? "VIEW: BEHIND" : "VIEW: TOP", true);
        draw_button(c, 3, "QUIT", true);
        break;
    case GS_OVER: {
        gfx_darken(c, 0, 31, PD_W, h - 31);
        int y = h / 2 - 110;
        gfx_text_c(c, PD_W / 2, y, "WIPEOUT!", 4, C_RED);
        snprintf(t, sizeof(t), "SCORE %d", total_score(w));
        gfx_text_c(c, PD_W / 2, y + 46, t, 2, C_TEXT);
        snprintf(t, sizeof(t), "%d M   GATES %d/%d", (int)(w->y / PX_PER_M), w->gates_ok, w->gates_ok + w->gates_missed);
        gfx_text_c(c, PD_W / 2, y + 72, t, 1, RGB(190, 210, 255));
        snprintf(t, sizeof(t), "JUMPS %d   BEST AIR %.1f S", w->jumps, w->best_air);
        gfx_text_c(c, PD_W / 2, y + 86, t, 1, RGB(190, 210, 255));
        if (s.new_best) {
            gfx_text_c(c, PD_W / 2, y + 108, "NEW BEST!", 3, C_GOLD);
        } else {
            snprintf(t, sizeof(t), s.run_is_bot ? "BEST %d (TEST RUN, NOT SAVED)" : "BEST %d", s.best);
            gfx_text_c(c, PD_W / 2, y + 112, t, s.run_is_bot ? 1 : 2, C_GOLD);
        }
        if (s.gs_t > 0.8f && blink) {
            gfx_text_c(c, PD_W / 2, y + 150, s.autoplay ? "AUTOPLAY RESTARTS..." : "TAP TO CONTINUE", s.autoplay ? 1 : 2, C_TEXT);
        }
        break;
    }
    default:
        break;
    }
}

/* ---- frame output: PPA 3x upscale into the frame buffer ------------------------------ */

static bool IRAM_ATTR ppa_done_cb(ppa_client_handle_t c, ppa_event_data_t *e, void *arg)
{
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s.ppa_idle, &woken);
    return woken == pdTRUE;
}

/* Hand one strip to the PPA: it scales it 3x into the frame buffer by itself. */
static void present_strip(const px_t *buf, int oy, int h)
{
    ppa_srm_oper_config_t op = {
        .in = { .buffer = buf, .pic_w = PD_W, .pic_h = h, .block_w = PD_W, .block_h = h,
                .srm_cm = PPA_SRM_COLOR_MODE_RGB565 },
        .out = { .buffer = s.fb, .buffer_size = FB_W * FB_H * 2, .pic_w = FB_W, .pic_h = FB_H,
                 .block_offset_x = 0, .block_offset_y = s.fb_y0 + PD_SCALE * oy, .srm_cm = PPA_SRM_COLOR_MODE_RGB565 },
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
        .scale_x = PD_SCALE, .scale_y = PD_SCALE,
        .mode = PPA_TRANS_MODE_NON_BLOCKING,
    };
    if (ppa_do_scale_rotate_mirror(s.ppa, &op) != ESP_OK) {
        xSemaphoreGive(s.ppa_idle);        /* nothing pending after all */
    }
}

/* Draw one frame, strip by strip. Each strip is drawn into a small buffer in
 * internal RAM (fast), then the PPA copies it out while the CPU draws the next
 * strip into the other buffer. Returns the time spent waiting for the PPA. */
static int64_t render_frame(bool draw, bool send)
{
    int64_t waited = 0;
    for (int oy = 0; oy < s.view_h; oy += STRIP_H) {
        canvas_t c = { .px = s.buf[s.cur], .w = PD_W, .oy = oy, .full_h = s.view_h,
                       .h = s.view_h - oy < STRIP_H ? s.view_h - oy : STRIP_H };
        if (draw) {
            if (s.view3d) {
                world_draw3d(s.w, &c);
            } else {
                world_draw(s.w, &c, true);
            }
            if (s.gs == GS_PLAY || s.gs == GS_PAUSE || s.gs == GS_COUNT) {
                draw_hud(&c);
            }
            draw_overlay(&c);
        }
        if (send) {
            int64_t t = esp_timer_get_time();
            xSemaphoreTake(s.ppa_idle, pdMS_TO_TICKS(100));    /* previous strip done */
            waited += esp_timer_get_time() - t;
            present_strip(c.px, oy, c.h);
            s.cur ^= 1;
        }
    }
    return waited;
}

static void timer_cb(void *arg)
{
    if (s.task) {
        xTaskNotifyGive(s.task);
    }
}

static void pace_apply(float hz)
{
    esp_timer_stop(s.timer);     /* hz < 0: vsync, no timer */
    if (hz > 0) {
        esp_timer_start_periodic(s.timer, (uint64_t)(1e6f / hz));
    }
}

static void stats_clear(void)
{
    memset(&s.st, 0, sizeof(s.st));
    s.st.fps_min = 1e9f;
    s.st.since_us = esp_timer_get_time();
}

/* `game bench`: time the parts of a frame separately (for tuning). */
static void run_bench(void)
{
    int64_t t;
    /* 0: PPA output of all strips, no drawing */
    t = esp_timer_get_time();
    for (int i = 0; i < 5; i++) {
        render_frame(false, true);
    }
    xSemaphoreTake(s.ppa_idle, pdMS_TO_TICKS(100));
    xSemaphoreGive(s.ppa_idle);
    s.bench_ms[0] = (esp_timer_get_time() - t) / 5000.0f;
    /* 1: drawing all strips, no output */
    t = esp_timer_get_time();
    for (int i = 0; i < 5; i++) {
        render_frame(true, false);
    }
    s.bench_ms[1] = (esp_timer_get_time() - t) / 5000.0f;
    /* 2: bot */
    t = esp_timer_get_time();
    for (int i = 0; i < 5; i++) {
        float st, tk;
        bot_think(s.w, &st, &tk);
    }
    s.bench_ms[2] = (esp_timer_get_time() - t) / 5000.0f;
    /* 3: full frame, drawing and output overlapped */
    t = esp_timer_get_time();
    for (int i = 0; i < 5; i++) {
        render_frame(true, true);
    }
    xSemaphoreTake(s.ppa_idle, pdMS_TO_TICKS(100));
    xSemaphoreGive(s.ppa_idle);
    s.bench_ms[3] = (esp_timer_get_time() - t) / 5000.0f;
    s.bench_done = true;
}

static void game_task(void *arg)
{
    if (!art_build()) {
        ESP_LOGE(TAG, "out of PSRAM for the pictures");
    }
    new_world();
    set_state(GS_TITLE);
    stats_clear();
    float pace = s.pace_hz;
    pace_apply(pace);
    int64_t last = esp_timer_get_time();
    s.fps_t0 = last;
    int warmup = 30;

    while (!s.stop) {
        if (pace != s.pace_hz) {
            pace = s.pace_hz;
            pace_apply(pace);
        }
        if (pace < 0) {
            tab5_display_wait_vsync(100);
        } else if (pace > 0) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(200));
        } else {
            vTaskDelay(1);                   /* unpaced: as fast as it goes (for measuring) */
        }
        if (s.stop) {
            break;
        }
        int64_t now = esp_timer_get_time();
        float dt = (now - last) / 1e6f;
        uint32_t interval = (uint32_t)(now - last);
        last = now;

        read_imu(dt);
        read_touch();
        if (s.cmd) {
            handle_cmd();
        }
        if (s.bench_req) {
            s.bench_req = false;
            run_bench();
        }
        logic(dt);

        if (s.view3d) {
            world3d_prepare(s.w, s.view_h, dt);
        } else {
            s.w->gen_extra = 0;
        }
        int64_t waited = render_frame(true, true);
        int64_t t_end = esp_timer_get_time();

        /* statistics */
        if (s.stats_reset) {
            s.stats_reset = false;
            stats_clear();
        }
        uint32_t wait = (uint32_t)waited, work = (uint32_t)(t_end - now) - wait;
        if (warmup > 0) {
            warmup--;
        } else {
            stats_t *st = &s.st;
            st->frames++;
            st->sum_interval_us += interval;
            st->sum_work_us += work;
            st->sum_wait_us += wait;
            if (interval > st->max_interval_us) {
                st->max_interval_us = interval;
            }
            if (work > st->max_work_us) {
                st->max_work_us = work;
            }
            if (wait > st->max_wait_us) {
                st->max_wait_us = wait;
            }
            float hz = pace < 0 ? tab5_display_refresh_hz() : pace;
            if (hz > 0 && interval > 1.5e6f / hz) {
                st->late++;
            }
        }
        s.fps_count++;
        if (now - s.fps_t0 >= 1000000) {
            s.st.fps_last = s.fps_count * 1e6f / (now - s.fps_t0);
            if (s.st.frames > 60 && s.st.fps_last < s.st.fps_min) {
                s.st.fps_min = s.st.fps_last;
            }
            s.fps_count = 0;
            s.fps_t0 = now;
        }
    }
    xSemaphoreTake(s.ppa_idle, pdMS_TO_TICKS(200));   /* last frame finished */
    xSemaphoreGive(s.task_done);
    vTaskDelete(NULL);
}

/* ---- remote commands: `game ...` ------------------------------------------------- */

static void cmd_game(const char *args)
{
    char buf[96];
    snprintf(buf, sizeof(buf), "%s", args ? args : "");
    char *argv[4];
    int argc = tab5_remote_split(buf, argv, 4);
    const char *sub = argc ? argv[0] : "help";
    if (!s.running) {
        tab5_remote_reply("error: pine_drop is not open (python tools/tab5.py launch pine_drop)");
        return;
    }
    if (!strcmp(sub, "start")) {
        s.cmd = CMD_START;
        tab5_remote_reply("ok: new run");
    } else if (!strcmp(sub, "pause")) {
        s.cmd = CMD_PAUSE;
        tab5_remote_reply("ok");
    } else if (!strcmp(sub, "resume")) {
        s.cmd = CMD_RESUME;
        tab5_remote_reply("ok");
    } else if (!strcmp(sub, "title")) {
        s.cmd = CMD_TITLE;
        tab5_remote_reply("ok");
    } else if (!strcmp(sub, "calibrate")) {
        s.cmd = CMD_CALIBRATE;
        tab5_remote_reply(s.imu_ok ? "ok: current tilt is now neutral" : "error: no tilt sensor data");
    } else if (!strcmp(sub, "tilt") && argc == 2 && !strcmp(argv[1], "off")) {
        s.ovr_tilt = false;
        tab5_remote_reply("ok: steering back to tilt/touch");
    } else if (!strcmp(sub, "tilt") && argc == 3) {
        s.ovr_x = clampf(strtof(argv[1], NULL), -1, 1);
        s.ovr_y = clampf(strtof(argv[2], NULL), -1, 1);
        s.ovr_tilt = true;
        tab5_remote_reply("ok: steer %.2f, tuck %.2f (+ = tuck, - = brake) until 'game tilt off'",
                          s.ovr_x, s.ovr_y);
    } else if (!strcmp(sub, "autoplay") && argc == 2) {
        s.autoplay = !strcmp(argv[1], "on");
        tab5_remote_reply("ok: autoplay %s", s.autoplay ? "on" : "off");
    } else if (!strcmp(sub, "best") && argc == 2 && !strcmp(argv[1], "reset")) {
        s.best = 0;
        best_save(0);
        tab5_remote_reply("ok: best score cleared");
    } else if (!strcmp(sub, "view") && argc == 2) {
        s.view3d = !strcmp(argv[1], "3d");
        view_save(s.view3d);
        tab5_remote_reply("ok: %s view", s.view3d ? "behind-the-skier (3d)" : "top (2d)");
    } else if (!strcmp(sub, "sound") && argc == 2) {
        s.sound = !strcmp(argv[1], "on");
        tab5_remote_reply("ok: sound %s%s", s.sound ? "on" : "off", s.audio_ok ? "" : " (no audio helper)");
    } else if (!strcmp(sub, "pace") && argc == 2) {
        s.pace_hz = !strcmp(argv[1], "vsync") ? PACE_VSYNC : clampf(strtof(argv[1], NULL), 0, 240);
        tab5_remote_reply("ok: %s (panel %.1f Hz)", s.pace_hz < 0 ? "paced by the panel (vsync)" :
                          s.pace_hz > 0 ? "paced by timer" : "unpaced (as fast as possible)", tab5_display_refresh_hz());
    } else if (!strcmp(sub, "bench")) {
        s.bench_done = false;
        s.bench_req = true;
        for (int i = 0; i < 100 && !s.bench_done; i++) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        tab5_remote_reply("ppa output only %.2f ms | drawing only %.2f ms | bot %.2f ms | whole frame %.2f ms",
                          s.bench_ms[0], s.bench_ms[1], s.bench_ms[2], s.bench_ms[3]);
    } else if (!strcmp(sub, "stats")) {
        if (argc == 2 && !strcmp(argv[1], "reset")) {
            s.stats_reset = true;
            tab5_remote_reply("ok: statistics cleared");
            return;
        }
        stats_t st = s.st;
        world_t *w = s.w;
        uint32_t n = st.frames ? st.frames : 1;
        float secs = (esp_timer_get_time() - st.since_us) / 1e6f;
        tab5_remote_reply("state %s  view %s  source %s  autoplay %s  pace %.1f Hz%s", GS_NAME[s.gs],
                          s.view3d ? "3d" : "2d", s.src ? s.src : "-", s.autoplay ? "on" : "off",
                          s.pace_hz < 0 ? tab5_display_refresh_hz() : s.pace_hz, s.pace_hz < 0 ? " (vsync)" : "");
        tab5_remote_reply("fps %.1f (last 1 s)  avg %.1f  min-1s %.1f  over %.0f s, %lu frames",
                          st.fps_last, st.frames / (secs > 0 ? secs : 1), st.fps_min > 1e8f ? 0 : st.fps_min,
                          secs, (unsigned long)st.frames);
        tab5_remote_reply("frame interval avg %.2f ms max %.2f ms  late (>1.5 periods) %lu",
                          st.sum_interval_us / 1000.0f / n, st.max_interval_us / 1000.0f, (unsigned long)st.late);
        tab5_remote_reply("cpu draw+logic avg %.2f ms max %.2f ms  ppa wait avg %.2f ms max %.2f ms",
                          st.sum_work_us / 1000.0f / n, st.max_work_us / 1000.0f,
                          st.sum_wait_us / 1000.0f / n, st.max_wait_us / 1000.0f);
        tab5_remote_reply("score %d  dist %d m  speed %d km/h  lives %d  crashes %d  gates %d/%d  jumps %d  best %d",
                          total_score(w), (int)(w->y / PX_PER_M), (int)(w->v / PX_PER_M * 3.6f), w->lives,
                          w->crashes, w->gates_ok, w->gates_ok + w->gates_missed, w->jumps, s.best);
        tab5_remote_reply("steer %.2f tuck %.2f heading %.0f  imu %s cal %s  tilt-in %.2f %.2f  last-drag-peak %.2f %.2f",
                          s.steer, s.tuck, w->heading, s.imu_ok ? "ok" : "none", s.cal_set ? "set" : "no",
                          s.imu_steer, s.imu_tuck, s.touch_peak_steer, s.touch_peak_tuck);
    } else {
        tab5_remote_reply("game start | pause | resume | title | calibrate");
        tab5_remote_reply("game tilt X Y   (X -1..1 steer left/right, Y +1 tuck .. -1 brake) | game tilt off");
        tab5_remote_reply("game autoplay on|off | view 2d|3d | sound on|off | pace vsync|HZ (0 = unpaced) | stats [reset] | bench");
        tab5_remote_reply("game best reset   (runs with autoplay or 'game tilt' never save a best score)");
    }
}

/* ---- demo start / stop ------------------------------------------------------------ */

static void game_start(lv_obj_t *screen)
{
    memset(&s, 0, sizeof(s));
    s.pace_hz = DEFAULT_PACE_HZ;
    s.sound = true;
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_update_layout(screen);
    lv_area_t a;
    lv_obj_get_coords(screen, &a);
    s.fb_y0 = a.y1;
    s.view_h = (a.y2 - a.y1 + 1) / PD_SCALE;
    if (s.view_h > PD_H_MAX) {
        s.view_h = PD_H_MAX;
    }
    s.fb = tab5_display_framebuffer();
    size_t bytes = PD_W * STRIP_H * sizeof(px_t);
    s.buf[0] = heap_caps_aligned_calloc(128, 1, bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    s.buf[1] = heap_caps_aligned_calloc(128, 1, bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    s.w = heap_caps_calloc(1, sizeof(world_t), MALLOC_CAP_SPIRAM);
    s.ppa_idle = xSemaphoreCreateBinary();
    s.task_done = xSemaphoreCreateBinary();
    ppa_client_config_t pc = { .oper_type = PPA_OPERATION_SRM, .max_pending_trans_num = 1 };
    if (!s.fb || !s.buf[0] || !s.buf[1] || !s.w || !s.ppa_idle || !s.task_done ||
            ppa_register_client(&pc, &s.ppa) != ESP_OK) {
        ESP_LOGE(TAG, "start failed (memory or PPA)");
        lv_obj_t *l = lv_label_create(screen);
        lv_label_set_text(l, "Pine Drop could not start (out of memory?)");
        lv_obj_center(l);
        return;
    }
    ppa_event_callbacks_t cbs = { .on_trans_done = ppa_done_cb };
    ppa_client_register_event_callbacks(s.ppa, &cbs);
    xSemaphoreGive(s.ppa_idle);
    s.best = best_load();
    s.view3d = view_load();

#if PD_HAVE_TAB5_IMU
    s.imu_started = tab5_imu_start(100) == ESP_OK;
#endif
#if PD_HAVE_TAB5_AUDIO
    s.audio_ok = tab5_audio_start_speaker() == ESP_OK;   /* the game needs no microphones */
#endif
    if (!s_cmd_registered) {
        tab5_remote_add_command("game", "Pine Drop: start | tilt X Y | autoplay on|off | stats | help", cmd_game);
        s_cmd_registered = true;
    }
    const esp_timer_create_args_t ta = { .callback = timer_cb, .name = "pine_drop" };
    esp_timer_create(&ta, &s.timer);
    s.running = true;
    /* core 0: LVGL runs on core 1 */
    xTaskCreatePinnedToCore(game_task, "pine_drop", 8192, NULL, 5, &s.task, 0);
    ESP_LOGI(TAG, "start: picture %dx%d -> screen y %d..%d, imu %s, audio %s", PD_W, s.view_h, s.fb_y0,
             s.fb_y0 + s.view_h * PD_SCALE - 1, s.imu_started ? "started" : "none", s.audio_ok ? "ok" : "none");
}

static void game_stop(void)
{
    ESP_LOGI(TAG, "stop");
    s.running = false;
    if (s.task) {
        s.stop = true;
        xTaskNotifyGive(s.task);
        xSemaphoreTake(s.task_done, pdMS_TO_TICKS(2000));
        s.task = NULL;
    }
    s.running = false;
    if (s.timer) {
        esp_timer_stop(s.timer);
        esp_timer_delete(s.timer);
    }
    if (s.ppa) {
        ppa_unregister_client(s.ppa);
    }
#if PD_HAVE_TAB5_IMU
    if (s.imu_started) {
        tab5_imu_stop();
    }
#endif
#if PD_HAVE_TAB5_AUDIO
    if (s.audio_ok) {
        tab5_audio_stop();
    }
#endif
    art_free();
    heap_caps_free(s.buf[0]);
    heap_caps_free(s.buf[1]);
    heap_caps_free(s.w);
    if (s.ppa_idle) {
        vSemaphoreDelete(s.ppa_idle);
    }
    if (s.task_done) {
        vSemaphoreDelete(s.task_done);
    }
    s.buf[0] = s.buf[1] = NULL;
    s.w = NULL;
    /* our last frame may have landed on top of the menu: let LVGL redraw it */
    tab5_lock(-1);
    lv_obj_invalidate(lv_screen_active());
    tab5_unlock();
}

TAB5_DEMO(pine_drop,
          .title = "Pine Drop",
          .description = "Tilt to ski down an endless slope: gates, jumps, trees.",
          .icon = LV_SYMBOL_DOWNLOAD,
          .order = 20,
          .group = "Start here",
          .start = game_start,
          .stop = game_stop);
