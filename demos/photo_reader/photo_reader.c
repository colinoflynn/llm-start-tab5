/*
 * Photo Reader: point the Tab5 at something, tap, get text back.
 *
 * "Read text" (OCR: labels, receipts, whiteboards), "Describe", or "Ask" your own
 * question. The Tab5 takes a JPEG photo (hardware encoder), sends it over Wi-Fi
 * to a vision model and shows the answer. Two backends (see pr_internal.h):
 *   - Claude API: needs your API key (set_key.py stores it on the Tab5)
 *   - Local helper: helper/photo_helper.py on your computer (offline OCR, tests)
 *
 * Structure: the screen is built in photo_reader_start(); a tap on Capture puts
 * a job in a queue; one worker task (created once at boot, waits on the queue)
 * takes the photo, calls the backend and puts the answer on screen under the
 * display lock. The worker never touches the screen of a demo that was closed:
 * every job carries the "session" number of the demo opening it came from.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "tab5.h"
#include "tab5_wifi.h"
#include "pr_internal.h"

static const char *TAG = "photo_reader";

#define HISTORY_MAX 5

typedef struct {
    pr_mode_t mode;
    bool ok;
    char *text;             /* PSRAM, already cleaned for the screen font */
    char *raw;              /* PSRAM, as received (for `photo result` over USB) */
    char when[16];
    char detail[128];
} pr_hist_t;

typedef struct {
    uint32_t session;
    pr_mode_t mode;
    bool use_sample;
    char question[256];
} pr_request_t;

/* Everything the open demo has. Touched only with the display lock held. */
static struct {
    bool alive;             /* demo open (screen objects exist) */
    uint32_t session;       /* +1 every start() */
    bool busy;
    pr_settings_t cfg;
    pr_mode_t mode;
    char question[256];
    lv_obj_t *screen, *status, *backend_btn, *backend_lbl, *preview_box, *no_cam_lbl;
    lv_obj_t *chip[PR_MODE_COUNT], *capture_btn, *capture_lbl, *sample_btn, *progress;
    lv_obj_t *tab_answer, *tab_history, *result_box, *result_lbl, *detail_lbl, *history_box;
    lv_obj_t *ask_overlay, *ask_ta;
    lv_timer_t *timer;
    pr_hist_t hist[HISTORY_MAX];    /* [0] = newest */
    int nhist;
    int shown;              /* history index in the answer view, -1 = a message */
} s;

/* Worker: created once, lives forever (a few KB, PSRAM stack). */
static QueueHandle_t s_queue;
static volatile bool s_cancel;
static const pr_backend_t *const s_backends[PR_BACKEND_COUNT] = { &pr_backend_claude, &pr_backend_helper };

/* ---- text for the screen ----------------------------------------------------------- */

/* The built-in fonts have ASCII plus a few symbols. Answers come as UTF-8: turn
 * the common typographic characters into ASCII so they do not show as boxes. */
static char *screen_text(const char *in)
{
    static const char latin1[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYPsaaaaaaaceeeeiiiidnooooo/ouuuuypy";
    size_t n = strlen(in);
    char *out = heap_caps_malloc(n * 2 + 1, MALLOC_CAP_SPIRAM), *o = out;
    if (!out) {
        return NULL;
    }
    const unsigned char *p = (const unsigned char *)in;
    while (*p) {
        if (*p < 0x80) {
            *o++ = *p++;
            continue;
        }
        const char *rep = "?";
        int len = (*p >= 0xF0) ? 4 : (*p >= 0xE0) ? 3 : (*p >= 0xC0) ? 2 : 1;
        if (len == 2 && p[1]) {
            unsigned cp = ((p[0] & 0x1F) << 6) | (p[1] & 0x3F);
            static char one[2];
            if (cp == 0xA0) {
                rep = " ";
            } else if (cp == 0xB0) {
                rep = "\xC2\xB0";           /* the font has the degree sign */
            } else if (cp == 0xB5) {
                rep = "u";
            } else if (cp == 0x3A9) {
                rep = "Ohm";
            } else if (cp >= 0xC0 && cp <= 0xFF) {
                one[0] = latin1[cp - 0xC0];
                one[1] = 0;
                rep = one;
            }
            for (const char *r = rep; *r; r++) {
                *o++ = *r;
            }
            p += 2;
            continue;
        }
        if (len == 3 && p[1] && p[2]) {
            unsigned cp = ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
            switch (cp) {
            case 0x2018: case 0x2019: case 0x2032: rep = "'"; break;
            case 0x201C: case 0x201D: case 0x2033: rep = "\""; break;
            case 0x2010: case 0x2011: case 0x2013: case 0x2014: case 0x2212: rep = "-"; break;
            case 0x2026: rep = "..."; break;
            case 0x2022: rep = "\xE2\x80\xA2"; break;   /* bullet is in the font */
            case 0x00D7: rep = "x"; break;
            case 0x2126: rep = "Ohm"; break;
            case 0x20AC: rep = "EUR"; break;
            default: break;
            }
            for (const char *r = rep; *r; r++) {
                *o++ = *r;
            }
            p += 3;
            continue;
        }
        *o++ = '?';
        while (*p && len--) {
            p++;
        }
    }
    *o = 0;
    return out;
}

/* ---- screen updates (display lock held) ------------------------------------------------- */

static const char *mode_title(pr_mode_t m)
{
    static const char *t[] = { "Read text", "Describe", "Ask..." };
    return m < PR_MODE_COUNT ? t[m] : "?";
}

static bool key_missing(void)
{
    return s.cfg.backend == PR_BACKEND_CLAUDE && !s.cfg.api_key[0];
}

static void show_message(const char *text, const char *detail)
{
    s.shown = -1;
    lv_label_set_text(s.result_lbl, text);
    lv_label_set_text(s.detail_lbl, detail ? detail : "");
    lv_obj_scroll_to_y(s.result_box, 0, LV_ANIM_OFF);
}

static void show_setup_help(void)
{
    if (s.cfg.backend == PR_BACKEND_CLAUDE && !s.cfg.api_key[0]) {
        show_message(
            "No Claude API key on this Tab5 yet.\n\n"
            "1. Make a key at platform.claude.com (API keys).\n"
            "2. On your computer, in the tab5-starter folder, run:\n"
            "   python demos/photo_reader/set_key.py\n"
            "   It asks for the key and stores it on the Tab5\n"
            "   (not in the repo, never on screen).\n\n"
            "No key? Tap \"Claude API\" at the top to use the\n"
            "Local helper on your computer instead\n"
            "(see demos/photo_reader/README.md).",
            "Photos you send go to the Claude API over the internet.");
    } else if (s.cfg.backend == PR_BACKEND_HELPER && !s.cfg.helper_url[0]) {
        show_message(
            "Local helper: no address set yet.\n\n"
            "1. On your computer run:\n"
            "   python demos/photo_reader/helper/photo_helper.py\n"
            "2. It prints a line like\n"
            "   python tools/tab5.py photo helper http://...:8642\n"
            "   Run that line (Tab5 plugged in by USB).\n\n"
            "Tap \"Local helper\" at the top to go back to Claude.",
            "The helper runs on your computer: photos stay on your network.");
    } else {
        show_message(s.cfg.backend == PR_BACKEND_CLAUDE
                         ? "Point the camera at some text, pick a mode,\nthen tap Capture."
                         : "Point the camera at some text, then tap Capture.\n"
                           "Answers come from photo_helper.py on your computer.",
                     s.cfg.backend == PR_BACKEND_CLAUDE ? s.cfg.model : s.cfg.helper_url);
    }
}

static void update_status(void)
{
    char ip[20];
    tab5_wifi_ip(ip, sizeof(ip));
    tab5_wifi_state_t ws = tab5_wifi_state();
    lv_label_set_text_fmt(s.status, "Wi-Fi: %s%s%s", ws == TAB5_WIFI_CONNECTED ? "" : tab5_wifi_state_name(ws),
                          ip[0] ? " " : "", ip);
    lv_label_set_text_fmt(s.backend_lbl, LV_SYMBOL_LOOP " %s", s_backends[s.cfg.backend]->name);
}

static void update_buttons(void)
{
    for (int i = 0; i < PR_MODE_COUNT; i++) {
        if (i == (int)s.mode) {
            lv_obj_add_state(s.chip[i], LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(s.chip[i], LV_STATE_CHECKED);
        }
    }
    if (s.busy) {
        lv_obj_add_state(s.capture_btn, LV_STATE_DISABLED);
        lv_label_set_text(s.capture_lbl, "Working...");
    } else {
        lv_obj_remove_state(s.capture_btn, LV_STATE_DISABLED);
        lv_label_set_text(s.capture_lbl, LV_SYMBOL_EYE_OPEN "\nCapture");
    }
    if (s.sample_btn) {
        lv_label_set_text(lv_obj_get_child(s.sample_btn, 0),
                          pr_source_showing_sample() ? LV_SYMBOL_VIDEO " Back to camera" : LV_SYMBOL_IMAGE " Sample label");
    }
}

static void show_history_entry(int i)
{
    if (i < 0 || i >= s.nhist) {
        return;
    }
    s.shown = i;
    lv_label_set_text(s.result_lbl, s.hist[i].text ? s.hist[i].text : "(out of memory)");
    lv_label_set_text_fmt(s.detail_lbl, "%s  %s  %s", s.hist[i].when, mode_title(s.hist[i].mode), s.hist[i].detail);
    lv_obj_scroll_to_y(s.result_box, 0, LV_ANIM_OFF);
}

static void history_clicked(lv_event_t *e);

static void show_tab(bool history)
{
    if (history) {
        lv_obj_add_flag(s.result_box, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s.detail_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s.history_box, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_state(s.tab_history, LV_STATE_CHECKED);
        lv_obj_remove_state(s.tab_answer, LV_STATE_CHECKED);
        lv_obj_clean(s.history_box);
        if (s.nhist == 0) {
            lv_obj_t *l = lv_label_create(s.history_box);
            lv_label_set_text(l, "No answers yet.");
        }
        for (int i = 0; i < s.nhist; i++) {
            lv_obj_t *b = lv_button_create(s.history_box);
            lv_obj_set_width(b, lv_pct(100));
            lv_obj_set_style_bg_color(b, lv_color_hex(s.hist[i].ok ? 0x2a3a4a : 0x4a2a2a), 0);
            lv_obj_add_event_cb(b, history_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
            lv_obj_t *l = lv_label_create(b);
            lv_obj_set_width(l, lv_pct(100));
            lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
            char first[64] = "";
            if (s.hist[i].text) {
                strlcpy(first, s.hist[i].text, sizeof(first));
                char *nl = strchr(first, '\n');
                if (nl) {
                    *nl = 0;
                }
            }
            lv_label_set_text_fmt(l, "%s  %s: %s", s.hist[i].when, mode_title(s.hist[i].mode), first);
        }
    } else {
        lv_obj_remove_flag(s.result_box, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s.detail_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s.history_box, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_state(s.tab_answer, LV_STATE_CHECKED);
        lv_obj_remove_state(s.tab_history, LV_STATE_CHECKED);
    }
}

static void free_history(void)
{
    for (int i = 0; i < s.nhist; i++) {
        free(s.hist[i].text);
        free(s.hist[i].raw);
    }
    memset(s.hist, 0, sizeof(s.hist));
    s.nhist = 0;
}

/* ---- the worker -------------------------------------------------------------------------- */

static bool session_alive(uint32_t session)
{
    return s.alive && s.session == session;
}

typedef struct {
    uint32_t session;
} progress_ctx_t;

static void set_progress(uint32_t session, const char *text)
{
    tab5_lock(-1);
    if (session_alive(session)) {
        lv_label_set_text(s.progress, text);
    }
    tab5_unlock();
}

static void progress_cb(const char *what, void *arg)
{
    set_progress(((progress_ctx_t *)arg)->session, what);
}

static void run_job(const pr_request_t *rq)
{
    pr_settings_t *cfg = heap_caps_malloc(sizeof(pr_settings_t), MALLOC_CAP_SPIRAM);
    if (!cfg) {
        return;
    }
    tab5_lock(-1);
    bool ok = session_alive(rq->session);
    if (ok) {
        *cfg = s.cfg;
    }
    tab5_unlock();
    if (!ok) {
        free(cfg);
        return;
    }

    set_progress(rq->session, "Taking the photo...");
    uint8_t *jpg = NULL;
    size_t len = 0;
    int w = 0, h = 0;
    esp_err_t err = pr_source_grab_jpeg(rq->use_sample, &jpg, &len, &w, &h);
    pr_result_t res = { 0 };
    if (err != ESP_OK) {
        res.text = pr_strdup_printf("Could not take a photo (%s).", esp_err_to_name(err));
        strlcpy(res.detail, "camera", sizeof(res.detail));
    } else {
        ESP_LOGI(TAG, "photo: %dx%d JPEG %u bytes, mode %s, backend %s", w, h, (unsigned)len,
                 pr_mode_name(rq->mode), s_backends[cfg->backend]->name);
        if (tab5_wifi_state() != TAB5_WIFI_CONNECTED) {
            set_progress(rq->session, "Waiting for Wi-Fi...");
            tab5_wifi_connect(15000);
        }
        progress_ctx_t pctx = { rq->session };
        pr_job_t job = {
            .jpeg = jpg, .jpeg_len = len, .mode = rq->mode, .question = rq->question,
            .cancel = &s_cancel, .progress = progress_cb, .progress_arg = &pctx,
        };
        s_backends[cfg->backend]->ask(cfg, &job, &res);
    }
    free(jpg);
    free(cfg);
    if (!res.text) {
        res.text = pr_strdup_printf("(no answer)");
    }

    pr_hist_t e = { .mode = rq->mode, .ok = res.ok, .raw = res.text };
    e.text = screen_text(res.text ? res.text : "");
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    if (tab5_time_valid()) {
        strftime(e.when, sizeof(e.when), "%H:%M", &tm);
    } else {
        snprintf(e.when, sizeof(e.when), "#%lu", (unsigned long)rq->session);
    }
    snprintf(e.detail, sizeof(e.detail), "%.1f s, %u KB sent%s%.90s", res.ms / 1000.0,
             (unsigned)(res.sent / 1024), res.detail[0] ? ", " : "", res.detail);
    ESP_LOGI(TAG, "answer (%s): %d chars, %s", res.ok ? "ok" : "error", (int)strlen(e.raw ? e.raw : ""), e.detail);

    tab5_lock(-1);
    if (session_alive(rq->session)) {
        if (s.nhist == HISTORY_MAX) {
            free(s.hist[HISTORY_MAX - 1].text);
            free(s.hist[HISTORY_MAX - 1].raw);
            s.nhist--;
        }
        memmove(&s.hist[1], &s.hist[0], s.nhist * sizeof(pr_hist_t));
        s.hist[0] = e;
        s.nhist++;
        s.busy = false;
        pr_source_freeze(false);
        show_tab(false);
        show_history_entry(0);
        lv_label_set_text_fmt(s.progress, res.ok ? "Done in %.1f s" : "Did not work: see below (%.1f s)",
                              res.ms / 1000.0);
        update_buttons();
        e.text = e.raw = NULL;      /* now owned by the history */
    }
    tab5_unlock();
    free(e.text);
    free(e.raw);
}

static void worker_task(void *arg)
{
    pr_request_t *rq = heap_caps_malloc(sizeof(*rq), MALLOC_CAP_SPIRAM);
    for (;;) {
        if (xQueueReceive(s_queue, rq, portMAX_DELAY) == pdTRUE) {
            s_cancel = false;
            run_job(rq);
        }
    }
}

/* Start a capture (display lock held). Returns a short reason if not started. */
static const char *start_capture(bool use_sample)
{
    if (!s.alive) {
        return "demo not open";
    }
    if (s.busy) {
        return "busy";
    }
    if (key_missing() || (s.cfg.backend == PR_BACKEND_HELPER && !s.cfg.helper_url[0])) {
        show_tab(false);
        show_setup_help();
        lv_label_set_text(s.progress, "Set up first (see below)");
        return "not set up (no API key / helper address)";
    }
    pr_request_t rq = { .session = s.session, .mode = s.mode, .use_sample = use_sample };
    strlcpy(rq.question, s.question, sizeof(rq.question));
    if (xQueueSend(s_queue, &rq, 0) != pdTRUE) {
        return "busy";
    }
    s.busy = true;
    pr_source_freeze(true);
    lv_label_set_text(s.progress, "Taking the photo...");
    update_buttons();
    return NULL;
}

/* ---- event handlers (LVGL task, lock held, never block) ------------------------------------ */

static void close_ask(bool accept)
{
    if (!s.ask_overlay) {
        return;
    }
    if (accept) {
        const char *q = lv_textarea_get_text(s.ask_ta);
        if (q && q[0]) {
            strlcpy(s.question, q, sizeof(s.question));
            s.mode = PR_MODE_ASK;
        }
    }
    lv_obj_delete_async(s.ask_overlay);    /* we may be inside one of its own events */
    s.ask_overlay = NULL;
    s.ask_ta = NULL;
    if (s.mode == PR_MODE_ASK) {
        lv_label_set_text_fmt(s.progress, "Question: %s", s.question);
    }
    update_buttons();
}

static void ask_kb_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) {
        close_ask(true);
    } else if (code == LV_EVENT_CANCEL) {
        close_ask(false);
    }
}

static void ask_btn_event(lv_event_t *e)
{
    close_ask((bool)(intptr_t)lv_event_get_user_data(e));
}

static void open_ask(void)
{
    if (s.ask_overlay) {
        return;
    }
    lv_obj_t *o = lv_obj_create(s.screen);
    s.ask_overlay = o;
    lv_obj_add_flag(o, LV_OBJ_FLAG_IGNORE_LAYOUT | LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(o, lv_pct(100), lv_pct(100));
    lv_obj_set_pos(o, 0, 0);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(0x101418), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *t = lv_label_create(o);
    lv_label_set_text(t, "Your question about the photo:");
    lv_obj_align(t, LV_ALIGN_TOP_LEFT, 10, 10);

    s.ask_ta = lv_textarea_create(o);
    lv_obj_set_size(s.ask_ta, lv_pct(100), 180);
    lv_obj_align(s.ask_ta, LV_ALIGN_TOP_MID, 0, 50);
    lv_textarea_set_max_length(s.ask_ta, sizeof(s.question) - 1);
    lv_textarea_set_placeholder_text(s.ask_ta, "e.g. What is the expiry date on this label?");
    lv_textarea_set_text(s.ask_ta, s.question);

    lv_obj_t *ok = lv_button_create(o);
    lv_obj_set_size(ok, 300, 80);
    lv_obj_align(ok, LV_ALIGN_TOP_RIGHT, -10, 250);
    lv_obj_add_event_cb(ok, ask_btn_event, LV_EVENT_CLICKED, (void *)(intptr_t)true);
    lv_obj_t *l = lv_label_create(ok);
    lv_label_set_text(l, LV_SYMBOL_OK " Use question");
    lv_obj_center(l);

    lv_obj_t *cancel = lv_button_create(o);
    lv_obj_set_size(cancel, 220, 80);
    lv_obj_align(cancel, LV_ALIGN_TOP_LEFT, 10, 250);
    lv_obj_set_style_bg_color(cancel, lv_color_hex(0x444444), 0);
    lv_obj_add_event_cb(cancel, ask_btn_event, LV_EVENT_CLICKED, (void *)(intptr_t)false);
    l = lv_label_create(cancel);
    lv_label_set_text(l, "Cancel");
    lv_obj_center(l);

    lv_obj_t *kb = lv_keyboard_create(o);
    lv_obj_set_size(kb, lv_pct(100), 420);
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_textarea(kb, s.ask_ta);
    lv_obj_add_event_cb(kb, ask_kb_event, LV_EVENT_ALL, NULL);
}

static void chip_clicked(lv_event_t *e)
{
    pr_mode_t m = (pr_mode_t)(intptr_t)lv_event_get_user_data(e);
    if (m == PR_MODE_ASK) {
        open_ask();
    } else {
        s.mode = m;
        lv_label_set_text(s.progress, m == PR_MODE_READ ? "Mode: read the text" : "Mode: describe the scene");
    }
    update_buttons();
}

static void capture_clicked(lv_event_t *e)
{
    start_capture(false);
}

static void sample_clicked(lv_event_t *e)
{
    pr_source_show_sample(!pr_source_showing_sample());
    update_buttons();
}

static void backend_clicked(lv_event_t *e)
{
    if (s.busy) {
        return;
    }
    s.cfg.backend = s.cfg.backend == PR_BACKEND_CLAUDE ? PR_BACKEND_HELPER : PR_BACKEND_CLAUDE;
    pr_settings_save("backend", s.cfg.backend == PR_BACKEND_HELPER ? "helper" : "claude");
    update_status();
    show_tab(false);
    show_setup_help();
}

static void tab_clicked(lv_event_t *e)
{
    show_tab((bool)(intptr_t)lv_event_get_user_data(e));
}

static void history_clicked(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    show_tab(false);
    show_history_entry(i);
}

static void every_500ms(lv_timer_t *t)
{
    update_status();
}

/* ---- start / stop ------------------------------------------------------------------------------ */

static lv_obj_t *row(lv_obj_t *parent, int h)
{
    lv_obj_t *r = lv_obj_create(parent);
    lv_obj_set_size(r, lv_pct(100), h);
    lv_obj_set_style_pad_all(r, 0, 0);
    lv_obj_set_style_pad_column(r, 10, 0);
    lv_obj_set_style_border_width(r, 0, 0);
    lv_obj_set_style_bg_opa(r, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(r, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    return r;
}

static lv_obj_t *button(lv_obj_t *parent, const char *text, int w, int h, lv_event_cb_t cb, void *user)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, user);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    return b;
}

static void photo_reader_start(lv_obj_t *screen)
{
    /* The mode and question are remembered from the last opening; the rest starts fresh. */
    pr_mode_t mode = s.mode;
    char question[sizeof(s.question)];
    strlcpy(question, s.question, sizeof(question));
    memset(&s, 0, sizeof(s));
    s.mode = mode;
    strlcpy(s.question, question, sizeof(s.question));
    s.session = (uint32_t)esp_log_timestamp();     /* differs from any earlier opening */
    s.alive = true;
    s.screen = screen;
    s.shown = -1;
    pr_settings_load(&s.cfg);
    ESP_LOGI(TAG, "start: backend %s, API key %s, helper %s", s_backends[s.cfg.backend]->name,
             s.cfg.api_key[0] ? "set" : "not set", s.cfg.helper_url[0] ? s.cfg.helper_url : "(none)");

    lv_obj_set_flex_flow(screen, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(screen, 8, 0);
    lv_obj_set_style_pad_row(screen, 8, 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_update_layout(screen);
    int H = lv_obj_get_height(screen);

    /* top: backend switch + Wi-Fi */
    lv_obj_t *top = row(screen, 60);
    s.backend_btn = button(top, "", 330, 56, backend_clicked, NULL);
    s.backend_lbl = lv_obj_get_child(s.backend_btn, 0);
    lv_obj_set_style_bg_color(s.backend_btn, lv_color_hex(0x37474f), 0);
    s.status = lv_label_create(top);
    lv_obj_set_flex_grow(s.status, 1);
    lv_obj_set_style_text_font(s.status, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_align(s.status, LV_TEXT_ALIGN_RIGHT, 0);

    /* main row: camera preview on the left (the picture is upright = portrait,
     * 9:16), mode chips and the Capture button on the right */
    int main_h = H >= 1250 ? 620 : 580;
    lv_obj_t *main_row = row(screen, main_h);
    lv_obj_set_flex_align(main_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    s.preview_box = lv_obj_create(main_row);
    lv_obj_set_size(s.preview_box, main_h * 9 / 16, main_h);
    lv_obj_set_style_pad_all(s.preview_box, 0, 0);
    lv_obj_set_style_border_width(s.preview_box, 0, 0);
    lv_obj_set_style_radius(s.preview_box, 0, 0);
    lv_obj_set_style_bg_color(s.preview_box, lv_color_black(), 0);
    lv_obj_remove_flag(s.preview_box, LV_OBJ_FLAG_SCROLLABLE);
    if (!pr_source_start(s.preview_box)) {
        s.no_cam_lbl = lv_label_create(s.preview_box);
        lv_obj_set_width(s.no_cam_lbl, lv_pct(90));
        lv_label_set_text(s.no_cam_lbl, "No camera found.\n\nCapture sends the built-in sample photo (a printed label).");
        lv_obj_set_style_text_align(s.no_cam_lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_center(s.no_cam_lbl);
    }

    lv_obj_t *col = lv_obj_create(main_row);
    lv_obj_set_height(col, main_h);
    lv_obj_set_flex_grow(col, 1);
    lv_obj_set_style_pad_all(col, 0, 0);
    lv_obj_set_style_pad_row(col, 12, 0);
    lv_obj_set_style_border_width(col, 0, 0);
    lv_obj_set_style_bg_opa(col, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    for (int i = 0; i < PR_MODE_COUNT; i++) {
        s.chip[i] = button(col, mode_title(i), lv_pct(100), 72, chip_clicked, (void *)(intptr_t)i);
        lv_obj_set_style_radius(s.chip[i], 36, 0);
        lv_obj_set_style_bg_color(s.chip[i], lv_color_hex(0x455a64), 0);
        lv_obj_set_style_bg_color(s.chip[i], lv_color_hex(0x00897b), LV_STATE_CHECKED);
    }
    if (pr_source_has_camera()) {
        s.sample_btn = button(col, "Sample", lv_pct(100), 64, sample_clicked, NULL);
        lv_obj_set_style_bg_color(s.sample_btn, lv_color_hex(0x37474f), 0);
    }
    s.capture_btn = button(col, "", lv_pct(100), 100, capture_clicked, NULL);
    lv_obj_set_flex_grow(s.capture_btn, 1);
    s.capture_lbl = lv_obj_get_child(s.capture_btn, 0);
    lv_obj_set_style_text_font(s.capture_lbl, &lv_font_montserrat_40, 0);
    lv_obj_set_style_text_align(s.capture_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_bg_color(s.capture_btn, lv_color_hex(0xe65100), 0);

    s.progress = lv_label_create(screen);
    lv_obj_set_width(s.progress, lv_pct(100));
    lv_label_set_long_mode(s.progress, LV_LABEL_LONG_MODE_DOTS);
    lv_label_set_text(s.progress, "");

    /* answer / history tabs */
    lv_obj_t *tabs = row(screen, 56);
    s.tab_answer = button(tabs, "Answer", 200, 52, tab_clicked, (void *)(intptr_t)false);
    s.tab_history = button(tabs, LV_SYMBOL_LIST " History", 220, 52, tab_clicked, (void *)(intptr_t)true);
    for (lv_obj_t *b = s.tab_answer; b; b = (b == s.tab_answer) ? s.tab_history : NULL) {
        lv_obj_set_style_bg_color(b, lv_color_hex(0x37474f), 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(0x1565c0), LV_STATE_CHECKED);
    }

    s.result_box = lv_obj_create(screen);
    lv_obj_set_width(s.result_box, lv_pct(100));
    lv_obj_set_flex_grow(s.result_box, 1);
    lv_obj_set_style_bg_color(s.result_box, lv_color_hex(0x10161c), 0);
    lv_obj_set_scroll_dir(s.result_box, LV_DIR_VER);
    s.result_lbl = lv_label_create(s.result_box);
    lv_obj_set_width(s.result_lbl, lv_pct(100));
    lv_label_set_long_mode(s.result_lbl, LV_LABEL_LONG_MODE_WRAP);

    s.history_box = lv_obj_create(screen);
    lv_obj_set_width(s.history_box, lv_pct(100));
    lv_obj_set_flex_grow(s.history_box, 1);
    lv_obj_set_flex_flow(s.history_box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_bg_color(s.history_box, lv_color_hex(0x10161c), 0);

    s.detail_lbl = lv_label_create(screen);
    lv_obj_set_width(s.detail_lbl, lv_pct(100));
    lv_label_set_long_mode(s.detail_lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(s.detail_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s.detail_lbl, lv_color_hex(0x90a4ae), 0);

    show_tab(false);
    show_setup_help();
    update_status();
    update_buttons();
    s.timer = lv_timer_create(every_500ms, 500, NULL);
}

static void photo_reader_stop(void)
{
    s_cancel = true;                /* a running request gives up at the next chunk */
    tab5_lock(-1);
    s.alive = false;                /* the worker no longer touches the screen */
    if (s.timer) {
        lv_timer_delete(s.timer);
        s.timer = NULL;
    }
    free_history();
    tab5_unlock();
    pr_source_stop();
    ESP_LOGI(TAG, "stop");
}

/* ---- remote commands (USB): settings and tests without touching the screen ------------------ */

static void apply_setting(const char *key, const char *value)
{
    esp_err_t err = pr_settings_save(key, value);
    if (err != ESP_OK) {
        tab5_remote_reply("error saving %s: %s", key, esp_err_to_name(err));
        return;
    }
    tab5_lock(-1);
    if (s.alive) {
        pr_settings_load(&s.cfg);
        update_status();
        if (!s.busy) {
            lv_label_set_text(s.progress, "");
            if (s.shown < 0) {
                show_setup_help();
            }
        }
    }
    tab5_unlock();
}

static void cmd_photo(const char *args)
{
    char buf[400];
    strlcpy(buf, args, sizeof(buf));
    char *argv[4];
    int argc = tab5_remote_split(buf, argv, 4);
    const char *sub = argc ? argv[0] : "status";

    if (!strcmp(sub, "status")) {
        pr_settings_t c;
        pr_settings_load(&c);
        tab5_remote_reply("backend %s", c.backend == PR_BACKEND_HELPER ? "helper" : "claude");
        tab5_remote_reply("api_key %s", c.api_key[0] ? "set" : "not set");   /* never the key itself */
        tab5_remote_reply("model %s", c.model);
        tab5_remote_reply("claude_url %s", c.claude_url);
        tab5_remote_reply("helper_url %s", c.helper_url[0] ? c.helper_url : "(none)");
        tab5_lock(-1);
        tab5_remote_reply("open %s, busy %s, mode %s, camera %s, answers %d", s.alive ? "yes" : "no",
                          s.busy ? "yes" : "no", pr_mode_name(s.mode),
                          s.alive ? (pr_source_has_camera() ? "yes" : "no (sample)") : "-", s.nhist);
        if (s.alive && s.nhist) {
            tab5_remote_reply("last %s %s", s.hist[0].ok ? "ok" : "error", s.hist[0].detail);
        }
        tab5_unlock();
    } else if (!strcmp(sub, "key") && argc >= 2) {
        bool clear = !strcmp(argv[1], "clear");
        apply_setting("api_key", clear ? "" : argv[1]);
        memset(buf, 0, sizeof(buf));                         /* do not leave the key around */
        tab5_remote_reply("api_key %s", clear ? "cleared" : "saved");
    } else if (!strcmp(sub, "backend") && argc >= 2 && (!strcmp(argv[1], "claude") || !strcmp(argv[1], "helper"))) {
        apply_setting("backend", argv[1]);
        tab5_remote_reply("backend %s", argv[1]);
    } else if (!strcmp(sub, "helper") && argc >= 2) {
        bool clear = !strcmp(argv[1], "clear");
        apply_setting("helper_url", clear ? "" : argv[1]);
        if (!clear) {
            apply_setting("backend", "helper");
        }
        tab5_remote_reply("helper_url %s%s", clear ? "cleared" : argv[1], clear ? "" : " (backend helper)");
    } else if (!strcmp(sub, "claude_url") && argc >= 2) {
        apply_setting("claude_url", strcmp(argv[1], "default") ? argv[1] : "");
        tab5_remote_reply("claude_url %s", strcmp(argv[1], "default") ? argv[1] : PR_DEFAULT_CLAUDE_URL);
    } else if (!strcmp(sub, "model") && argc >= 2) {
        apply_setting("model", strcmp(argv[1], "default") ? argv[1] : "");
        tab5_remote_reply("model %s", strcmp(argv[1], "default") ? argv[1] : PR_DEFAULT_MODEL);
    } else if (!strcmp(sub, "mode") && argc >= 2) {
        tab5_lock(-1);
        if (!strcmp(argv[1], "read")) {
            s.mode = PR_MODE_READ;
        } else if (!strcmp(argv[1], "describe")) {
            s.mode = PR_MODE_DESCRIBE;
        } else if (!strcmp(argv[1], "ask")) {
            s.mode = PR_MODE_ASK;
            if (argc >= 3) {
                strlcpy(s.question, argv[2], sizeof(s.question));
            }
        }
        if (s.alive) {
            update_buttons();
        }
        tab5_unlock();
        tab5_remote_reply("mode %s", pr_mode_name(s.mode));
    } else if (!strcmp(sub, "capture")) {
        bool sample = argc >= 2 && !strcmp(argv[1], "sample");
        tab5_lock(-1);
        const char *why = start_capture(sample);
        tab5_unlock();
        tab5_remote_reply(why ? "error %s" : "capturing", why);
    } else if (!strcmp(sub, "sample")) {
        bool on = !(argc >= 2 && !strcmp(argv[1], "off"));
        tab5_lock(-1);
        if (s.alive) {
            pr_source_show_sample(on);
            update_buttons();
        }
        tab5_unlock();
        tab5_remote_reply("sample %s", on ? "on" : "off");
    } else if (!strcmp(sub, "result")) {
        int i = argc >= 2 ? atoi(argv[1]) : 0;
        tab5_lock(-1);
        if (s.alive && i >= 0 && i < s.nhist && s.hist[i].raw) {
            tab5_remote_reply("%s %s", s.hist[i].ok ? "ok" : "error", s.hist[i].detail);
            /* one reply line per answer line, so it can be copied from the PC */
            for (const char *p = s.hist[i].raw; *p;) {
                const char *nl = strchr(p, '\n');
                int n = nl ? (int)(nl - p) : (int)strlen(p);
                /* reply lines are limited to ~250 bytes: long lines continue on "|+" lines */
                for (int off = 0; off == 0 || off < n; off += 200) {
                    int k = n - off > 200 ? 200 : n - off;
                    tab5_remote_reply("%s %.*s", off ? "|+" : "|", k, p + off);
                }
                p += n + (nl ? 1 : 0);
            }
        } else {
            tab5_remote_reply("error no answer %d (the demo must be open)", i);
        }
        tab5_unlock();
    } else {
        static const char *usage[] = {
            "photo status                       settings and state (never shows the key)",
            "photo key KEY | key clear          store / remove the Claude API key (set_key.py does this)",
            "photo backend claude|helper        where photos go",
            "photo helper http://PC:8642|clear  local helper address (also selects it)",
            "photo claude_url URL|default       e.g. the helper's Claude stand-in for tests",
            "photo model ID|default             Claude model (default " PR_DEFAULT_MODEL ")",
            "photo mode read|describe|ask \"Q\"   what to ask",
            "photo capture [sample]             take a photo and ask (demo must be open)",
            "photo sample on|off                show the built-in sample label in the preview",
            "photo result [N]                   print answer N (0 = newest) as text",
        };
        for (size_t i = 0; i < sizeof(usage) / sizeof(usage[0]); i++) {
            tab5_remote_reply("%s", usage[i]);
        }
    }
}

static void on_boot(void)
{
    s_queue = xQueueCreate(1, sizeof(pr_request_t));
    xTaskCreatePinnedToCoreWithCaps(worker_task, "photo_reader", 12 * 1024, NULL, 4, NULL, tskNO_AFFINITY,
                                    MALLOC_CAP_SPIRAM);
    tab5_remote_add_command("photo", "Photo Reader: status | key | backend | helper | capture | result ... (photo help)",
                            cmd_photo);
}

__attribute__((constructor)) static void photo_reader_register_boot(void)
{
    tab5_app_on_start(on_boot);
}

TAB5_DEMO(photo_reader,
          .title = "Photo Reader",
          .description = "Point, tap, get text back: read labels, describe, ask (Claude API).",
          .icon = LV_SYMBOL_FILE,
          .order = 140,
          .group = "Camera and AI",
          .start = photo_reader_start,
          .stop = photo_reader_stop);
