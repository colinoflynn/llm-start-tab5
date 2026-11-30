/*
 * voice_recorder: record from the microphones, play it back on the speaker,
 * see the waveform, keep a list of recordings.
 *
 * Recordings are 16 kHz, 16-bit mono (what tab5_audio delivers), up to 30 s.
 * They live in memory (PSRAM) while the demo is open. If a microSD card is in
 * the slot, each one is also saved as a WAV file in /sdcard/REC/ and the list
 * shows the files already there; without a card the screen says so.
 *
 * Pattern: the UI (buttons, list) only sets requests; one worker task does the
 * slow things (SD card, recording, files) and updates the screen under the
 * display lock.
 */
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "tab5_storage.h"
#include "tab5.h"
#include "tab5_audio.h"

static const char *TAG = "voice_recorder";

#define W           680
#define WAVE_H      220
#define MAX_SEC     30
#define MAX_SAMPLES (MAX_SEC * TAB5_AUDIO_RATE)
#define MAX_RECS    12
#define REC_DIR     TAB5_STORAGE_SD_PATH "/REC"

typedef struct {
    char name[16];               /* "REC001" */
    int16_t *pcm;                /* in PSRAM, NULL if only on the SD card (not loaded) */
    size_t n;                    /* samples (known for files too, from the header) */
    bool on_sd;
    lv_obj_t *btn;
} rec_t;

enum { REQ_RECORD = 1, REQ_STOP_REC = 2, REQ_LOAD = 4, REQ_DELETE = 8 };

static struct {
    lv_obj_t *status, *storage, *canvas, *cursor, *list, *rec_btn, *rec_lbl, *play_btn, *play_lbl, *del_btn, *badge;
    uint16_t *px;
    lv_timer_t *timer;
    TaskHandle_t task;
    SemaphoreHandle_t done;
    volatile bool quit;
    volatile uint32_t req;
    bool audio_on;
    /* state shared with the task (the display lock protects it) */
    rec_t recs[MAX_RECS];
    int nrecs, sel;
    bool sd;                     /* card mounted and held by us (common/tab5_storage) */
    esp_err_t sd_err;
    int next_no;
    int16_t *rec_buf;            /* recording in progress */
    volatile size_t rec_n;
    volatile bool recording;
    int play_id;
    int64_t play_t0;
    size_t play_n;
} s;


/* ---------------------------------------------------------------- drawing */

static void draw_wave(const int16_t *x, size_t n, size_t span)
{
    const uint16_t bg = 0x10A3, mid = 0x3186, fg = 0x5E7F;   /* dark, grey line, light blue */
    for (int i = 0; i < W * WAVE_H; i++) {
        s.px[i] = bg;
    }
    for (int c = 0; c < W; c++) {
        s.px[(WAVE_H / 2) * W + c] = mid;
    }
    if (!x || !n || !span) {
        return;
    }
    for (int c = 0; c < W; c++) {
        size_t a = (size_t)((uint64_t)span * c / W), b = (size_t)((uint64_t)span * (c + 1) / W);
        if (a >= n) {
            break;
        }
        if (b > n) b = n;
        int lo = 0, hi = 0;
        for (size_t i = a; i < b; i++) {
            if (x[i] < lo) lo = x[i];
            if (x[i] > hi) hi = x[i];
        }
        int y0 = WAVE_H / 2 - hi * (WAVE_H / 2 - 2) / 32768;
        int y1 = WAVE_H / 2 - lo * (WAVE_H / 2 - 2) / 32768;
        for (int y = y0; y <= y1; y++) {
            s.px[y * W + c] = fg;
        }
    }
}

static void show_selected(void)          /* display lock held */
{
    for (int i = 0; i < s.nrecs; i++) {
        if (i == s.sel) lv_obj_add_state(s.recs[i].btn, LV_STATE_CHECKED);
        else lv_obj_remove_state(s.recs[i].btn, LV_STATE_CHECKED);
    }
    rec_t *r = s.sel >= 0 ? &s.recs[s.sel] : NULL;
    draw_wave(r ? r->pcm : NULL, r ? r->n : 0, r ? r->n : 0);
    lv_obj_invalidate(s.canvas);
    if (r && !r->pcm) {
        lv_label_set_text_fmt(s.status, "Loading %s...", r->name);
    } else if (r) {
        lv_label_set_text_fmt(s.status, "%s  %.1f s", r->name, r->n / (float)TAB5_AUDIO_RATE);
    } else {
        lv_label_set_text(s.status, s.nrecs ? "Pick a recording" : "Press Record and speak");
    }
}

static void list_clicked(lv_event_t *e);

static void add_list_entry(int i)        /* display lock held */
{
    rec_t *r = &s.recs[i];
    char t[64];
    snprintf(t, sizeof(t), "%s   %.1f s   %s", r->name, r->n / (float)TAB5_AUDIO_RATE,
             r->on_sd ? "SD card" : "memory only");
    r->btn = lv_list_add_button(s.list, LV_SYMBOL_AUDIO, t);
    lv_obj_add_flag(r->btn, LV_OBJ_FLAG_CHECKABLE);
    lv_obj_set_style_bg_color(r->btn, lv_color_hex(0x1e4a7a), LV_STATE_CHECKED);
    lv_obj_add_event_cb(r->btn, list_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
}

static void rebuild_list(void)           /* display lock held */
{
    lv_obj_clean(s.list);
    for (int i = 0; i < s.nrecs; i++) {
        add_list_entry(i);
    }
    show_selected();
}

/* ---------------------------------------------------------------- SD card */

static void sd_check(void)
{
    esp_err_t err = tab5_storage_sd_mount();          /* reference-counted, shared */
    s.sd_err = err;
    s.sd = err == ESP_OK;
    if (s.sd) {
        mkdir(REC_DIR, 0777);
    }
    ESP_LOGI(TAG, "SD card: %s (%s)", s.sd ? "yes" : "no", esp_err_to_name(err));
}

static void sd_list(void)
{
    DIR *d = opendir(REC_DIR);
    if (!d) {
        return;
    }
    struct dirent *e;
    while ((e = readdir(d)) && s.nrecs < MAX_RECS) {
        int no;
        if (sscanf(e->d_name, "REC%3d.WAV", &no) != 1 && sscanf(e->d_name, "rec%3d.wav", &no) != 1) {
            continue;
        }
        char path[300];
        snprintf(path, sizeof(path), REC_DIR "/%s", e->d_name);
        struct stat st;
        if (stat(path, &st) != 0 || st.st_size <= 44) {
            continue;
        }
        rec_t *r = &s.recs[s.nrecs++];
        memset(r, 0, sizeof(*r));
        snprintf(r->name, sizeof(r->name), "REC%03d", no);
        r->n = (st.st_size - 44) / 2;
        r->on_sd = true;
        if (no >= s.next_no) {
            s.next_no = no + 1;
        }
    }
    closedir(d);
}

static bool sd_save(rec_t *r)
{
    char path[64];
    snprintf(path, sizeof(path), REC_DIR "/%s.WAV", r->name);
    FILE *f = fopen(path, "wb");
    if (!f) {
        return false;
    }
    uint8_t h[44];
    tab5_audio_wav_header(h, r->n, TAB5_AUDIO_RATE);
    bool ok = fwrite(h, 1, 44, f) == 44 && fwrite(r->pcm, 2, r->n, f) == r->n;
    ok = (fclose(f) == 0) && ok;
    ESP_LOGI(TAG, "saved %s: %s", path, ok ? "ok" : "FAILED");
    return ok;
}

static void sd_load(rec_t *r)
{
    char path[64];
    snprintf(path, sizeof(path), REC_DIR "/%s.WAV", r->name);
    FILE *f = fopen(path, "rb");
    if (!f) {
        return;
    }
    int16_t *b = heap_caps_malloc(r->n * 2, MALLOC_CAP_SPIRAM);
    if (b && fseek(f, 44, SEEK_SET) == 0) {
        r->n = fread(b, 2, r->n, f);
    }
    fclose(f);
    tab5_lock(-1);
    r->pcm = b;
    tab5_unlock();
}

static void sd_delete(rec_t *r)
{
    char path[64];
    snprintf(path, sizeof(path), REC_DIR "/%s.WAV", r->name);
    remove(path);
}

/* ---------------------------------------------------------------- worker */

static void finish_recording(void)
{
    s.recording = false;
    size_t n = s.rec_n;
    int16_t *b = s.rec_buf;
    s.rec_buf = NULL;
    if (n < TAB5_AUDIO_RATE / 10) {                     /* under 0.1 s: drop it */
        free(b);
        tab5_lock(-1);
        lv_label_set_text(s.rec_lbl, "Record");
        show_selected();
        tab5_unlock();
        return;
    }
    int16_t *shrunk = heap_caps_realloc(b, n * 2, MALLOC_CAP_SPIRAM);
    if (shrunk) {
        b = shrunk;
    }
    tab5_lock(-1);
    if (s.nrecs == MAX_RECS) {                          /* full: forget the oldest */
        free(s.recs[0].pcm);
        memmove(&s.recs[0], &s.recs[1], sizeof(rec_t) * (MAX_RECS - 1));
        s.nrecs--;
    }
    rec_t *r = &s.recs[s.nrecs];
    memset(r, 0, sizeof(*r));
    snprintf(r->name, sizeof(r->name), "REC%03d", s.next_no++ % 1000);
    r->pcm = b;
    r->n = n;
    s.sel = s.nrecs++;
    tab5_unlock();
    ESP_LOGI(TAG, "recorded %s: %u samples (%.1f s), level %.1f dBFS", r->name, (unsigned)n,
             n / (float)TAB5_AUDIO_RATE, tab5_audio_rms_dbfs(b, (int)n));
    if (s.sd) {
        r->on_sd = sd_save(r);
    }
    tab5_lock(-1);
    lv_label_set_text(s.rec_lbl, "Record");
    rebuild_list();
    tab5_unlock();
}

static void worker(void *arg)
{
    sd_check();
    if (s.sd) {
        sd_list();
    }
    tab5_lock(-1);
    if (s.sd) {
        lv_label_set_text(s.storage, "SD card found: recordings are also saved as WAV files in " REC_DIR);
    } else if (s.sd_err == ESP_ERR_NOT_SUPPORTED) {
        lv_label_set_text(s.storage, "SD card not readable (format it FAT32 on a computer): recordings stay in memory only.");
    } else {
        lv_label_set_text(s.storage, "No SD card: recordings stay in memory only and are lost when you leave this demo.");
    }
    rebuild_list();
    tab5_unlock();

    tab5_audio_mic_t mic;
    int64_t last_draw = 0;
    while (!s.quit) {
        uint32_t req = __atomic_exchange_n(&s.req, 0, __ATOMIC_SEQ_CST);
        if ((req & REQ_RECORD) && !s.recording) {
            s.rec_buf = heap_caps_malloc(MAX_SAMPLES * 2, MALLOC_CAP_SPIRAM);
            if (s.rec_buf) {
                s.rec_n = 0;
                tab5_audio_mic_begin(&mic);
                s.recording = true;
            }
        }
        if (s.recording) {
            int got = tab5_audio_mic_read(&mic, s.rec_buf + s.rec_n, 800, 60);   /* 50 ms chunks */
            s.rec_n += got;
            int64_t now = esp_timer_get_time();
            if (now - last_draw > 100000) {             /* live waveform, 10 times a second */
                last_draw = now;
                tab5_lock(-1);
                draw_wave(s.rec_buf, s.rec_n, MAX_SAMPLES);
                lv_obj_invalidate(s.canvas);
                lv_label_set_text_fmt(s.status, "Recording  %.1f / %d s", s.rec_n / (float)TAB5_AUDIO_RATE, MAX_SEC);
                tab5_unlock();
            }
            if ((req & REQ_STOP_REC) || s.rec_n + 800 > MAX_SAMPLES) {
                finish_recording();
            }
            continue;
        }
        if (req & REQ_LOAD) {
            tab5_lock(-1);
            rec_t *r = s.sel >= 0 ? &s.recs[s.sel] : NULL;
            bool need = r && !r->pcm && r->on_sd;
            tab5_unlock();
            if (need) {
                /* keep at most one SD recording in memory */
                tab5_lock(-1);
                for (int i = 0; i < s.nrecs; i++) {
                    if (i != s.sel && s.recs[i].on_sd && s.recs[i].pcm && s.play_id <= 0) {
                        free(s.recs[i].pcm);
                        s.recs[i].pcm = NULL;
                    }
                }
                tab5_unlock();
                sd_load(r);
                tab5_lock(-1);
                show_selected();
                tab5_unlock();
            }
        }
        if (req & REQ_DELETE) {
            tab5_lock(-1);
            if (s.sel >= 0) {
                tab5_audio_stop_sound(s.play_id);       /* never free what is playing */
                s.play_id = 0;
                rec_t r = s.recs[s.sel];
                memmove(&s.recs[s.sel], &s.recs[s.sel + 1], sizeof(rec_t) * (s.nrecs - s.sel - 1));
                s.nrecs--;
                s.sel = -1;
                rebuild_list();
                tab5_unlock();
                free(r.pcm);
                if (r.on_sd) {
                    sd_delete(&r);
                }
            } else {
                tab5_unlock();
            }
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
    }
    if (s.recording) {
        free(s.rec_buf);
        s.rec_buf = NULL;
        s.recording = false;
    }
    xSemaphoreGive(s.done);
    vTaskSuspend(NULL);          /* stop() deletes this task */
}

static void request(uint32_t r)
{
    __atomic_fetch_or(&s.req, r, __ATOMIC_SEQ_CST);
    if (s.task) {
        xTaskNotifyGive(s.task);
    }
}

/* ---------------------------------------------------------------- UI events */

static void stop_playing(void)
{
    if (s.play_id > 0) {
        tab5_audio_stop_sound(s.play_id);
        s.play_id = 0;
    }
    lv_obj_add_flag(s.cursor, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(s.play_lbl, LV_SYMBOL_PLAY "  Play");
}

static void rec_clicked(lv_event_t *e)
{
    if (s.recording) {
        request(REQ_STOP_REC);
        return;
    }
    stop_playing();
    lv_label_set_text(s.rec_lbl, LV_SYMBOL_STOP "  Stop");
    request(REQ_RECORD);
}

static void play_clicked(lv_event_t *e)
{
    if (s.play_id > 0) {
        stop_playing();
        show_selected();
        return;
    }
    rec_t *r = s.sel >= 0 ? &s.recs[s.sel] : NULL;
    if (s.recording || !r || !r->pcm) {
        return;
    }
    s.play_id = tab5_audio_play_pcm(r->pcm, r->n, TAB5_AUDIO_RATE, 1, 0);
    if (s.play_id > 0) {
        s.play_t0 = esp_timer_get_time();
        s.play_n = r->n;
        lv_label_set_text(s.play_lbl, LV_SYMBOL_STOP "  Stop");
        lv_label_set_text_fmt(s.status, "Playing %s", r->name);
        lv_obj_remove_flag(s.cursor, LV_OBJ_FLAG_HIDDEN);
    }
}

static void del_clicked(lv_event_t *e)
{
    if (!s.recording && s.sel >= 0) {
        if (s.play_id > 0) {
            stop_playing();
        }
        request(REQ_DELETE);
    }
}

static void list_clicked(lv_event_t *e)
{
    if (s.recording) {
        return;
    }
    stop_playing();
    s.sel = (int)(intptr_t)lv_event_get_user_data(e);
    show_selected();
    request(REQ_LOAD);
}

static void tick(lv_timer_t *t)         /* playback cursor, end of playback, test badge */
{
    if (s.play_id > 0) {
        if (!tab5_audio_is_playing(s.play_id)) {
            stop_playing();
            show_selected();
        } else {
            float f = (esp_timer_get_time() - s.play_t0) / 1e6f * TAB5_AUDIO_RATE / s.play_n;
            lv_obj_set_x(s.cursor, 20 + (int)((f > 1 ? 1 : f) * (W - 2)));
        }
    }
    if (tab5_audio_is_injected()) {
        lv_label_set_text_fmt(s.badge, "TEST INPUT: %s", tab5_audio_injected_name());
        lv_obj_remove_flag(s.badge, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s.badge, LV_OBJ_FLAG_HIDDEN);
    }
}

static lv_obj_t *button(lv_obj_t *parent, const char *text, uint32_t color, int x, int y, lv_event_cb_t cb, lv_obj_t **label)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, 213, 100);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_style_bg_color(b, lv_color_hex(color), 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_28, 0);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    if (label) {
        *label = l;
    }
    return b;
}

static void recorder_start(lv_obj_t *screen)
{
    memset(&s, 0, sizeof(s));
    s.sel = -1;
    s.next_no = 1;
    lv_obj_update_layout(screen);
    int H = lv_obj_get_height(screen);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    s.status = lv_label_create(screen);
    lv_obj_set_style_text_font(s.status, &lv_font_montserrat_40, 0);
    lv_label_set_text(s.status, "Starting...");
    lv_obj_set_pos(s.status, 20, 14);
    s.storage = lv_label_create(screen);
    lv_obj_set_style_text_font(s.storage, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s.storage, lv_color_hex(0x9aa5b1), 0);
    lv_label_set_long_mode(s.storage, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s.storage, W);
    lv_label_set_text(s.storage, "Looking for an SD card...");
    lv_obj_set_pos(s.storage, 20, 70);

    s.px = heap_caps_malloc(W * WAVE_H * 2, MALLOC_CAP_SPIRAM);
    if (!s.px) {
        lv_label_set_text(s.status, "Out of memory");
        return;
    }
    s.canvas = lv_canvas_create(screen);
    lv_canvas_set_buffer(s.canvas, s.px, W, WAVE_H, LV_COLOR_FORMAT_RGB565);
    lv_obj_set_pos(s.canvas, 20, 130);
    draw_wave(NULL, 0, 0);
    s.cursor = lv_obj_create(screen);
    lv_obj_remove_style_all(s.cursor);
    lv_obj_set_size(s.cursor, 3, WAVE_H);
    lv_obj_set_style_bg_opa(s.cursor, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s.cursor, lv_color_hex(0xffd23f), 0);
    lv_obj_set_pos(s.cursor, 20, 130);
    lv_obj_add_flag(s.cursor, LV_OBJ_FLAG_HIDDEN);
    s.badge = lv_label_create(screen);
    lv_obj_set_style_bg_opa(s.badge, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s.badge, lv_color_hex(0xb03020), 0);
    lv_obj_set_style_pad_all(s.badge, 6, 0);
    lv_obj_set_style_text_font(s.badge, &lv_font_montserrat_20, 0);
    lv_obj_align(s.badge, LV_ALIGN_TOP_RIGHT, -24, 136);
    lv_obj_add_flag(s.badge, LV_OBJ_FLAG_HIDDEN);

    int by = 130 + WAVE_H + 24;
    s.rec_btn = button(screen, "Record", 0xc0392b, 20, by, rec_clicked, &s.rec_lbl);
    s.play_btn = button(screen, LV_SYMBOL_PLAY "  Play", 0x2e7d32, 20 + 233, by, play_clicked, &s.play_lbl);
    s.del_btn = button(screen, LV_SYMBOL_TRASH "  Delete", 0x455a64, 20 + 466, by, del_clicked, NULL);

    lv_obj_t *l = lv_label_create(screen);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_24, 0);
    lv_label_set_text(l, "Recordings (tap one to select)");
    lv_obj_set_pos(l, 20, by + 124);
    s.list = lv_list_create(screen);
    lv_obj_set_size(s.list, W, H - (by + 164) - 20);
    lv_obj_set_pos(s.list, 20, by + 164);

    s.timer = lv_timer_create(tick, 50, NULL);
    if (tab5_audio_start() != ESP_OK) {
        lv_label_set_text(s.status, "No audio");
        return;
    }
    s.audio_on = true;
    s.done = xSemaphoreCreateBinary();
    xTaskCreatePinnedToCoreWithCaps(worker, "recorder", 6144, NULL, 4, &s.task, 0, MALLOC_CAP_SPIRAM);
}

static void recorder_stop(void)
{
    tab5_lock(-1);
    if (s.timer) {
        lv_timer_delete(s.timer);
    }
    if (s.play_id > 0) {
        tab5_audio_stop_sound(s.play_id);
    }
    if (s.canvas) {
        lv_obj_add_flag(s.canvas, LV_OBJ_FLAG_HIDDEN);
    }
    tab5_unlock();
    if (s.task) {
        s.quit = true;
        xTaskNotifyGive(s.task);
        xSemaphoreTake(s.done, portMAX_DELAY);
        vTaskDeleteWithCaps(s.task);
    }
    if (s.done) {
        vSemaphoreDelete(s.done);
    }
    if (s.audio_on) {
        tab5_audio_stop();
    }
    for (int i = 0; i < s.nrecs; i++) {
        free(s.recs[i].pcm);
    }
    heap_caps_free(s.px);
    if (s.sd) {
        tab5_storage_sd_unmount();                     /* files are closed: the task has ended */
    }
}

TAB5_DEMO(voice_recorder,
          .title = "Voice Recorder",
          .description = "Record, play back and see your voice; saves to SD if present.",
          .icon = LV_SYMBOL_VOLUME_MAX,
          .order = 210,
          .group = "Sound",
          .start = recorder_start,
          .stop = recorder_stop);
