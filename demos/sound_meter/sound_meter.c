/*
 * sound_meter: what the microphones hear.
 *   - a level meter in dB with a peak-hold mark
 *   - a live spectrum (which pitches are loud: low on the left, high on the right)
 *   - a scrolling spectrogram (the spectrum over time, newest line on top)
 *   - a clap counter (a short, sharp sound well above the background)
 *
 * The levels are relative: 0 dB is the loudest sound the microphones can record
 * ("dB full scale"), so everyday sounds read negative. They are not calibrated
 * sound-pressure dB (dB SPL) like a real sound meter's.
 *
 * Pattern: a task reads the microphones (tab5_audio_mic_read), computes, and
 * draws into two canvases with the display lock held for a few milliseconds.
 */
#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "tab5.h"
#include "tab5_audio.h"

static const char *TAG = "sound_meter";

#define W        680              /* canvas width */
#define SPEC_H   220              /* spectrum canvas height */
#define N_FFT    1024             /* 64 ms window at 16 kHz, 15.6 Hz per bin */
#define HOP      512              /* new samples per frame: 32 ms -> ~31 frames/s */
#define F_MIN    50.0f
#define F_MAX    8000.0f
#define DB_LO    (-90.0f)         /* bottom of the spectrum display */
#define DB_HI    (-10.0f)
#define METER_LO (-80.0f)
#define MAX_ROWS 2                /* analysis frames per screen update */

static struct {
    lv_obj_t *level_label, *peak_label, *bar, *peak_mark, *badge, *clap_label;
    lv_obj_t *spec_canvas, *gram_canvas;
    uint16_t *spec_px, *gram_px;
    int gram_h;
    TaskHandle_t task;
    SemaphoreHandle_t done;
    volatile bool quit;
    bool audio_on;
    int16_t *win;                 /* last N_FFT samples */
    float *spec;                  /* N_FFT/2 dB values */
    float col_db[W];              /* displayed (smoothed) spectrum per column */
    float col_bin[W];
    uint16_t *rows;               /* spectrogram rows not drawn yet */
    int nrows;             /* fractional FFT bin of each column */
    uint16_t lut[256];            /* spectrogram colours */
    float level_disp, peak_hold;
    int64_t peak_time;
    /* clap detector */
    int claps;
    float bg_db;                  /* slow background level */
    int cand_age;                 /* sub-blocks since a candidate, -1 = none */
    float cand_db;
    int refractory;
} s EXT_RAM_BSS_ATTR;   /* 6 KB: in PSRAM, internal RAM is for Wi-Fi/TLS */

static uint16_t rgb(int r, int g, int b)
{
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static void make_lut(void)
{
    /* black -> blue -> magenta -> orange -> yellow -> white */
    static const uint8_t k[6][3] = { {0, 0, 0}, {20, 20, 140}, {150, 30, 160}, {240, 100, 30}, {250, 220, 40}, {255, 255, 255} };
    for (int i = 0; i < 256; i++) {
        float t = i / 255.0f * 5;
        int a = (int)t;
        if (a > 4) a = 4;
        float f = t - a;
        s.lut[i] = rgb((int)(k[a][0] + f * (k[a + 1][0] - k[a][0])),
                       (int)(k[a][1] + f * (k[a + 1][1] - k[a][1])),
                       (int)(k[a][2] + f * (k[a + 1][2] - k[a][2])));
    }
}

static float column_value(int x)
{
    float b = s.col_bin[x];
    float b2 = x + 1 < W ? s.col_bin[x + 1] : b + 1;
    int i0 = (int)b, i1 = (int)b2;
    if (i1 > i0 + 1) {                          /* several bins in this column: loudest */
        float m = s.spec[i0];
        for (int i = i0 + 1; i < i1 && i < N_FFT / 2; i++) {
            if (s.spec[i] > m) m = s.spec[i];
        }
        return m;
    }
    float f = b - i0;                           /* between two bins: interpolate */
    return s.spec[i0] + f * (s.spec[i0 + 1 < N_FFT / 2 ? i0 + 1 : i0] - s.spec[i0]);
}

/* Per analysis frame: update the smoothed spectrum and queue one spectrogram row. */
static void analyse_columns(void)
{
    uint16_t *row = s.rows + (size_t)s.nrows * W;
    for (int x = 0; x < W; x++) {
        float v = column_value(x);
        if (v > s.col_db[x]) s.col_db[x] = v;                 /* rise at once */
        else s.col_db[x] = fmaxf(v, s.col_db[x] - 2.0f);      /* fall slowly */
        float u = (v - DB_LO) / (DB_HI - DB_LO);
        int li = (int)(u * 255);
        row[x] = s.lut[li < 0 ? 0 : li > 255 ? 255 : li];
    }
    s.nrows++;
}

/* Per screen update (display lock held): bars + the queued spectrogram rows. */
static void draw_canvases(void)
{
    const uint16_t bg = rgb(16, 20, 28), grid = rgb(48, 56, 70);
    for (int x = 0; x < W; x++) {
        float t = (s.col_db[x] - DB_LO) / (DB_HI - DB_LO);
        int h = (int)(t * SPEC_H);
        h = h < 0 ? 0 : h > SPEC_H ? SPEC_H : h;
        uint16_t c = t > 0.8f ? rgb(255, 80, 60) : t > 0.55f ? rgb(255, 200, 60) : rgb(80, 220, 120);
        for (int y = 0; y < SPEC_H; y++) {
            bool on = y >= SPEC_H - h;
            bool g = (y % (SPEC_H / 4)) == 0;
            s.spec_px[y * W + x] = on ? c : g ? grid : bg;
        }
    }
    int k = s.nrows;
    if (k > 0) {
        /* move the picture k rows down; the newest row goes on top */
        memmove(s.gram_px + (size_t)W * k, s.gram_px, (size_t)W * (s.gram_h - k) * 2);
        for (int i = 0; i < k; i++) {
            memcpy(s.gram_px + (size_t)W * i, s.rows + (size_t)(k - 1 - i) * W, W * 2);
        }
        s.nrows = 0;
    }
}

static void detect_claps(const int16_t *x, int n)
{
    /* sub-blocks of 256 samples (16 ms) */
    for (int o = 0; o + 256 <= n; o += 256) {
        float db = tab5_audio_rms_dbfs(x + o, 256);
        if (s.refractory > 0) {
            s.refractory--;
        }
        if (s.cand_age >= 0) {
            s.cand_age++;
            if (db > s.cand_db) s.cand_db = db;
            if (db < s.cand_db - 10.0f) {          /* fell quickly: it was a clap */
                s.claps++;
                ESP_LOGI(TAG, "clap %d (%.1f dBFS over background %.1f)", s.claps, s.cand_db, s.bg_db);
                s.cand_age = -1;
                s.refractory = 10;                 /* 160 ms */
            } else if (s.cand_age > 8) {           /* stayed loud: speech or music, not a clap */
                s.cand_age = -1;
                s.refractory = 6;
            }
        } else if (s.refractory == 0 && db > -40.0f && db > s.bg_db + 18.0f) {
            s.cand_age = 0;
            s.cand_db = db;
        }
        if (s.cand_age < 0) {                       /* background follows slowly (~0.5 s) */
            s.bg_db += (db - s.bg_db) * 0.03f;
        }
    }
}

static void meter_task(void *arg)
{
    tab5_audio_mic_t mic;
    tab5_audio_mic_begin(&mic);
    int16_t *hop = s.win + (N_FFT - HOP);
    int frames = 0;
    int64_t t_report = esp_timer_get_time();
    while (!s.quit) {
        memmove(s.win, s.win + HOP, (N_FFT - HOP) * sizeof(int16_t));
        if (tab5_audio_mic_read(&mic, hop, HOP, 200) < HOP) {
            continue;                              /* stopped, or not started yet */
        }
        float rms = tab5_audio_rms_dbfs(hop, HOP);
        float peak = tab5_audio_peak_dbfs(hop, HOP);
        detect_claps(hop, HOP);
        tab5_audio_spectrum(s.win, N_FFT, s.spec);

        int64_t now = esp_timer_get_time();
        s.level_disp = rms > s.level_disp ? rms : s.level_disp - 0.8f;   /* ~25 dB/s fall */
        if (peak >= s.peak_hold || now - s.peak_time > 2000000) {
            s.peak_hold = peak;
            s.peak_time = now;
        }

        analyse_columns();
        /* Draw every second frame (~15 per second): redrawing ~0.5 megapixel of
         * canvas 30 times a second would keep the display lock busy all the time. */
        if (s.nrows < MAX_ROWS) {
            continue;
        }
        tab5_lock(-1);
        draw_canvases();
        lv_obj_invalidate(s.spec_canvas);
        lv_obj_invalidate(s.gram_canvas);
        lv_label_set_text_fmt(s.level_label, "%d dB", (int)lrintf(s.level_disp));
        lv_bar_set_value(s.bar, (int)lrintf(fmaxf(s.level_disp, METER_LO)), LV_ANIM_OFF);
        float pt = (fmaxf(s.peak_hold, METER_LO) - METER_LO) / -METER_LO;
        lv_obj_set_x(s.peak_mark, 20 + (int)(pt * (W - 4)));
        lv_label_set_text_fmt(s.peak_label, "peak %d dB", (int)lrintf(s.peak_hold));
        lv_label_set_text_fmt(s.clap_label, "Claps: %d", s.claps);
        if (tab5_audio_is_injected()) {
            lv_label_set_text_fmt(s.badge, "TEST INPUT: %s", tab5_audio_injected_name());
            lv_obj_remove_flag(s.badge, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s.badge, LV_OBJ_FLAG_HIDDEN);
        }
        tab5_unlock();

        frames++;
        if (now - t_report > 10000000) {
            ESP_LOGI(TAG, "%.1f frames/s, level %.1f dBFS, claps %d, dropped %lu", frames * 1e6f / (now - t_report),
                     rms, s.claps, (unsigned long)mic.dropped);
            frames = 0;
            t_report = now;
        }
    }
    xSemaphoreGive(s.done);
    vTaskSuspend(NULL);            /* stop() deletes us (a PSRAM-stack task cannot delete itself) */
}

static void reset_clicked(lv_event_t *e)
{
    s.claps = 0;
    lv_label_set_text(s.clap_label, "Claps: 0");
}

static lv_obj_t *small_label(lv_obj_t *parent, const char *text, int x, int y)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(0x9aa5b1), 0);
    lv_obj_set_pos(l, x, y);
    return l;
}

static void meter_start(lv_obj_t *screen)
{
    memset(&s, 0, sizeof(s));
    s.bg_db = -60.0f;
    s.cand_age = -1;
    s.level_disp = s.peak_hold = -90.0f;
    lv_obj_update_layout(screen);
    int H = lv_obj_get_height(screen);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    s.level_label = lv_label_create(screen);
    lv_obj_set_style_text_font(s.level_label, &lv_font_montserrat_48, 0);
    lv_label_set_text(s.level_label, "-- dB");
    lv_obj_set_pos(s.level_label, 20, 10);
    s.peak_label = lv_label_create(screen);
    lv_obj_set_style_text_font(s.peak_label, &lv_font_montserrat_28, 0);
    lv_label_set_text(s.peak_label, "peak -- dB");
    lv_obj_align(s.peak_label, LV_ALIGN_TOP_RIGHT, -20, 22);
    small_label(screen, "Relative level: 0 dB = loudest the microphones can record (not calibrated dB SPL)", 20, 72);
    lv_label_set_long_mode(lv_obj_get_child(screen, -1), LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lv_obj_get_child(screen, -1), W);

    s.bar = lv_bar_create(screen);
    lv_bar_set_range(s.bar, (int)METER_LO, 0);
    lv_bar_set_value(s.bar, (int)METER_LO, LV_ANIM_OFF);
    lv_obj_set_size(s.bar, W, 40);
    lv_obj_set_pos(s.bar, 20, 130);
    lv_obj_set_style_radius(s.bar, 4, 0);
    lv_obj_set_style_radius(s.bar, 4, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s.bar, lv_color_hex(0x2a3340), 0);
    lv_obj_set_style_bg_color(s.bar, lv_color_hex(0x36c46b), LV_PART_INDICATOR);
    lv_obj_set_style_bg_grad_color(s.bar, lv_color_hex(0xff5a3c), LV_PART_INDICATOR);
    lv_obj_set_style_bg_grad_dir(s.bar, LV_GRAD_DIR_HOR, LV_PART_INDICATOR);
    s.peak_mark = lv_obj_create(screen);
    lv_obj_remove_style_all(s.peak_mark);
    lv_obj_set_size(s.peak_mark, 4, 52);
    lv_obj_set_style_bg_opa(s.peak_mark, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s.peak_mark, lv_color_white(), 0);
    lv_obj_set_pos(s.peak_mark, 20, 124);
    for (int db = -80; db <= 0; db += 20) {
        lv_obj_t *l = small_label(screen, "", 0, 176);
        lv_label_set_text_fmt(l, "%d", db);
        lv_obj_set_x(l, 20 + (int)((db - METER_LO) / -METER_LO * (W - 40)));
    }

    small_label(screen, "Spectrum (pitch: low left, high right)", 20, 212);
    s.spec_px = heap_caps_malloc(W * SPEC_H * 2, MALLOC_CAP_SPIRAM);
    s.gram_h = H - 300 - SPEC_H - 140;
    s.gram_px = heap_caps_calloc((size_t)W * s.gram_h, 2, MALLOC_CAP_SPIRAM);
    s.win = heap_caps_calloc(N_FFT, 2, MALLOC_CAP_SPIRAM);
    s.spec = heap_caps_calloc(N_FFT / 2, sizeof(float), MALLOC_CAP_SPIRAM);
    s.rows = heap_caps_calloc((size_t)W * MAX_ROWS, 2, MALLOC_CAP_SPIRAM);
    if (!s.rows || !s.spec_px || !s.gram_px || !s.win || !s.spec) {
        ESP_LOGE(TAG, "out of memory");
        lv_label_set_text(s.level_label, "Out of memory");
        return;
    }
    for (int i = 0; i < W * SPEC_H; i++) {
        s.spec_px[i] = rgb(16, 20, 28);
    }
    s.spec_canvas = lv_canvas_create(screen);
    lv_canvas_set_buffer(s.spec_canvas, s.spec_px, W, SPEC_H, LV_COLOR_FORMAT_RGB565);
    lv_obj_set_pos(s.spec_canvas, 20, 240);
    int ay = 240 + SPEC_H + 2;
    const int marks[] = { 100, 300, 1000, 3000, 8000 };
    const char *names[] = { "100 Hz", "300", "1 kHz", "3 kHz", "8 kHz" };
    for (int i = 0; i < 5; i++) {
        int x = (int)(logf(marks[i] / F_MIN) / logf(F_MAX / F_MIN) * W);
        lv_obj_t *l = small_label(screen, names[i], 20 + x - (i == 4 ? 70 : 10), ay);
        (void)l;
    }
    small_label(screen, "Spectrogram (newest at the top, ~30 lines per second)", 20, ay + 30);
    s.gram_canvas = lv_canvas_create(screen);
    lv_canvas_set_buffer(s.gram_canvas, s.gram_px, W, s.gram_h, LV_COLOR_FORMAT_RGB565);
    lv_obj_set_pos(s.gram_canvas, 20, ay + 58);

    int cy = ay + 58 + s.gram_h + 20;
    s.clap_label = lv_label_create(screen);
    lv_obj_set_style_text_font(s.clap_label, &lv_font_montserrat_48, 0);
    lv_label_set_text(s.clap_label, "Claps: 0");
    lv_obj_set_pos(s.clap_label, 20, cy + 10);
    lv_obj_t *btn = lv_button_create(screen);
    lv_obj_set_size(btn, 200, 80);
    lv_obj_set_pos(btn, W + 20 - 200, cy);
    lv_obj_add_event_cb(btn, reset_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl = lv_label_create(btn);
    lv_label_set_text(bl, "Reset");
    lv_obj_center(bl);

    s.badge = lv_label_create(screen);
    lv_obj_set_style_bg_opa(s.badge, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s.badge, lv_color_hex(0xb03020), 0);
    lv_obj_set_style_pad_all(s.badge, 6, 0);
    lv_obj_set_style_text_font(s.badge, &lv_font_montserrat_20, 0);
    lv_obj_align(s.badge, LV_ALIGN_TOP_RIGHT, -20, 216);
    lv_obj_add_flag(s.badge, LV_OBJ_FLAG_HIDDEN);

    /* frequency of each spectrum column, on a log scale from F_MIN to F_MAX */
    for (int x = 0; x < W; x++) {
        float f = F_MIN * powf(F_MAX / F_MIN, (float)x / W);
        s.col_bin[x] = f * N_FFT / TAB5_AUDIO_RATE;
        s.col_db[x] = DB_LO;
    }
    make_lut();

    if (tab5_audio_start() != ESP_OK) {
        lv_label_set_text(s.level_label, "No audio");
        return;
    }
    s.audio_on = true;
    s.done = xSemaphoreCreateBinary();
    xTaskCreatePinnedToCoreWithCaps(meter_task, "sound_meter", 6144, NULL, 4, &s.task, 0, MALLOC_CAP_SPIRAM);
}

static void meter_stop(void)
{
    if (s.task) {
        s.quit = true;
        xSemaphoreTake(s.done, portMAX_DELAY);
        vTaskDeleteWithCaps(s.task);
    }
    if (s.done) {
        vSemaphoreDelete(s.done);
    }
    if (s.audio_on) {
        tab5_audio_stop();
    }
    /* the canvases are deleted after stop() returns; they must not draw freed
     * memory meanwhile: point them at nothing first */
    tab5_lock(-1);
    if (s.spec_canvas) lv_obj_add_flag(s.spec_canvas, LV_OBJ_FLAG_HIDDEN);
    if (s.gram_canvas) lv_obj_add_flag(s.gram_canvas, LV_OBJ_FLAG_HIDDEN);
    tab5_unlock();
    heap_caps_free(s.spec_px);
    heap_caps_free(s.gram_px);
    heap_caps_free(s.win);
    heap_caps_free(s.spec);
    heap_caps_free(s.rows);
}

TAB5_DEMO(sound_meter,
          .title = "Sound Meter",
          .description = "Level in dB, spectrum, spectrogram and a clap counter.",
          .icon = LV_SYMBOL_AUDIO,
          .order = 200,
          .group = "Sound",
          .start = meter_start,
          .stop = meter_stop);
