/*
 * Code Scanner: point the Tab5 camera at a QR code or a shop barcode.
 *
 * What happens:
 *   - live camera picture with a scanning frame (the "reticle");
 *   - a task reads codes inside that frame several times per second
 *     (zxing-cpp, see scan_decode.cpp), beeps and outlines a code it read;
 *   - the result card below says what the code means and offers an action:
 *       web address  -> shown large,
 *       Wi-Fi QR     -> "Join this network" button,
 *       product code -> looked up online (Open Food Facts): name, brand, picture;
 *   - a history list of the last reads (tap one to see its card again).
 *
 * How the scan loop is built (numbers measured on the Tab5, see README):
 * shop barcodes have thin bars, so they are read from the FULL-resolution
 * camera picture (no scaling, which would blur the bars), but only inside the
 * reticle to keep it fast. QR codes have big squares and are found just as
 * well at half resolution (4x fewer pixels); every 3rd scan uses full
 * resolution so small QR codes are not missed.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "tab5.h"
#include "misc/cache/instance/lv_image_cache.h"   /* lv_image_cache_drop */
#include "tab5_camera.h"
#include "tab5_audio.h"
#include "tab5_wifi.h"
#include "scan_decode.h"
#include "scan_content.h"
#include "scan_lookup.h"

static const char *TAG = "code_scanner";

#define HISTORY_MAX 20
#define RETICLE_W 600           /* scanning frame on the preview, pixels */
#define RETICLE_H 400
#define SAME_CODE_MS 3000       /* the same code again within this time: no new beep/entry */
#define HIGHLIGHT_MS 1500

typedef struct {
    char format[16];
    char text[SCAN_TEXT_MAX];
    content_t content;
    int64_t when_us;
    bool looked_up;             /* product: lookup done (or failed) */
    bool lookup_busy;
    product_t product;          /* product: result (image owned here) */
    char status[96];            /* action result line ("Joined", "not found", ...) */
} entry_t;

typedef enum { JOB_LOOKUP, JOB_JOIN } job_kind_t;
typedef struct {
    job_kind_t kind;
    int index;                  /* history index at the time of the request */
    uint32_t serial;            /* entry identity (indexes shift when new entries arrive) */
} job_t;

static struct {
    volatile bool stop;
    bool cam_ok, audio_ok;
    lv_obj_t *screen, *preview, *hint, *stats;
    lv_obj_t *card, *card_title, *card_text, *card_detail, *card_btn, *card_btn_label, *card_img;
    lv_obj_t *list;
    lv_image_dsc_t img_dsc;
    uint16_t *card_pix;         /* the card's copy of the product picture */
    lv_timer_t *timer;
    TaskHandle_t scan_task, work_task;
    SemaphoreHandle_t scan_done, work_done, mtx;
    QueueHandle_t jobs;
    portMUX_TYPE mux;
    /* reticle in preview coordinates, and the last code's outline (overlay) */
    int rx, ry, rw, rh;
    int hl_x[4], hl_y[4];
    int64_t hl_until;
    /* history, newest first */
    entry_t *hist[HISTORY_MAX];
    uint32_t serial[HISTORY_MAX];
    uint32_t next_serial;
    int nhist;
    int shown;                  /* history index on the card, -1 none */
    bool ui_dirty;              /* list/card need a refresh (set by tasks, done by the timer) */
    /* stats */
    int scans;
    float scans_per_s;
    int last_ms_grey, last_ms_decode;
    int64_t stats_t0;
    struct { uint32_t hash; int64_t us; } recent[6];   /* codes seen lately (no double entries) */
} s = {.mux = portMUX_INITIALIZER_UNLOCKED};

/* ---- overlay: drawn into every preview frame (preview task, no LVGL) -------- */

static void draw_corner_brackets(uint16_t *px, int w, int h, int stride, int x, int y, int rw, int rh, uint16_t c)
{
    const int L = 60, T = 6;
    tab5_cam_fill_rect(px, w, h, stride, x, y, L, T, c, 255);
    tab5_cam_fill_rect(px, w, h, stride, x, y, T, L, c, 255);
    tab5_cam_fill_rect(px, w, h, stride, x + rw - L, y, L, T, c, 255);
    tab5_cam_fill_rect(px, w, h, stride, x + rw - T, y, T, L, c, 255);
    tab5_cam_fill_rect(px, w, h, stride, x, y + rh - T, L, T, c, 255);
    tab5_cam_fill_rect(px, w, h, stride, x, y + rh - L, T, L, c, 255);
    tab5_cam_fill_rect(px, w, h, stride, x + rw - L, y + rh - T, L, T, c, 255);
    tab5_cam_fill_rect(px, w, h, stride, x + rw - T, y + rh - L, T, L, c, 255);
}

static void overlay(uint16_t *px, int w, int h, int stride, const tab5_cam_frame_t *src, void *user)
{
    int hx[4], hy[4];
    bool hl;
    taskENTER_CRITICAL(&s.mux);
    hl = esp_timer_get_time() < s.hl_until;
    memcpy(hx, s.hl_x, sizeof(hx));
    memcpy(hy, s.hl_y, sizeof(hy));
    taskEXIT_CRITICAL(&s.mux);
    uint16_t green = tab5_cam_rgb(40, 230, 90), white = tab5_cam_rgb(255, 255, 255);
    /* Keep this cheap: it runs for every preview frame on the preview task. (A
     * semi-transparent shade over the whole picture cost so much CPU that the
     * USB remote-control task starved and test-picture uploads timed out.) */
    draw_corner_brackets(px, w, h, stride, s.rx, s.ry, s.rw, s.rh, hl ? green : white);
    if (hl) {
        int x0 = hx[0], x1 = hx[0], y0 = hy[0], y1 = hy[0];
        for (int i = 1; i < 4; i++) {
            x0 = hx[i] < x0 ? hx[i] : x0;
            x1 = hx[i] > x1 ? hx[i] : x1;
            y0 = hy[i] < y0 ? hy[i] : y0;
            y1 = hy[i] > y1 ? hy[i] : y1;
        }
        tab5_cam_fill_rect(px, w, h, stride, x0 - 8, y0 - 8, x1 - x0 + 17, y1 - y0 + 17, green, 70);
        tab5_cam_draw_rect(px, w, h, stride, x0 - 8, y0 - 8, x1 - x0 + 17, y1 - y0 + 17, green, 5);
    }
}

/* ---- history -------------------------------------------------------------- */

static void entry_free(entry_t *e)
{
    if (e) {
        product_free(&e->product);
        free(e);
    }
}

/* Called with s.mtx held. Returns the new entry (index 0). */
static entry_t *history_add(const scan_result_t *r)
{
    entry_t *e = heap_caps_calloc(1, sizeof(entry_t), MALLOC_CAP_SPIRAM);
    if (!e)
        return NULL;
    strlcpy(e->format, r->format, sizeof(e->format));
    strlcpy(e->text, r->text, sizeof(e->text));
    content_parse(e->format, e->text, &e->content);
    e->when_us = esp_timer_get_time();
    if (s.nhist == HISTORY_MAX)
        entry_free(s.hist[--s.nhist]);
    memmove(&s.hist[1], &s.hist[0], s.nhist * sizeof(s.hist[0]));
    memmove(&s.serial[1], &s.serial[0], s.nhist * sizeof(s.serial[0]));
    s.hist[0] = e;
    s.serial[0] = ++s.next_serial;
    s.nhist++;
    /* a product we already looked up: copy the answer instead of asking again */
    if (e->content.kind == CONTENT_PRODUCT) {
        for (int i = 1; i < s.nhist; i++) {
            entry_t *o = s.hist[i];
            if (o->looked_up && !strcmp(o->content.product, e->content.product)) {
                e->product = o->product;
                e->product.image = NULL;
                if (o->product.image) {
                    size_t n = (size_t)o->product.image_w * o->product.image_h * 2;
                    e->product.image = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
                    if (e->product.image)
                        memcpy(e->product.image, o->product.image, n);
                }
                e->looked_up = true;
                break;
            }
        }
    }
    return e;
}

static int find_serial(uint32_t serial)
{
    for (int i = 0; i < s.nhist; i++)
        if (s.serial[i] == serial)
            return i;
    return -1;
}

/* ---- jobs that use the network (worker task) ------------------------------ */

static void queue_job(job_kind_t kind, int index)
{
    job_t j = {.kind = kind, .index = index, .serial = s.serial[index]};
    if (xQueueSend(s.jobs, &j, 0) != pdTRUE)
        ESP_LOGW(TAG, "busy, job dropped");
}

static void do_lookup(uint32_t serial)
{
    char gtin[16];
    xSemaphoreTake(s.mtx, portMAX_DELAY);
    int i = find_serial(serial);
    if (i < 0 || s.hist[i]->looked_up) {
        xSemaphoreGive(s.mtx);
        return;
    }
    strlcpy(gtin, s.hist[i]->content.product, sizeof(gtin));
    s.hist[i]->lookup_busy = true;
    strlcpy(s.hist[i]->status, "Looking it up online...", sizeof(s.hist[i]->status));
    s.ui_dirty = true;
    xSemaphoreGive(s.mtx);

    product_t p;
    esp_err_t err;
    if (tab5_wifi_connect(10000) != ESP_OK) {
        memset(&p, 0, sizeof(p));
        snprintf(p.error, sizeof(p.error), "no Wi-Fi (set it up in the Wi-Fi Clock demo)");
        err = ESP_FAIL;
    } else {
        err = lookup_product(gtin, &p);
    }
    ESP_LOGI(TAG, "lookup %s: %s found=%d name='%s' brand='%s' image=%dx%d %s", gtin, esp_err_to_name(err),
             p.found, p.name, p.brand, p.image_w, p.image_h, p.error);

    xSemaphoreTake(s.mtx, portMAX_DELAY);
    i = find_serial(serial);
    if (i < 0) {
        product_free(&p);
    } else {
        entry_t *e = s.hist[i];
        product_free(&e->product);
        e->product = p;
        e->lookup_busy = false;
        e->looked_up = err == ESP_OK;
        if (err != ESP_OK)
            snprintf(e->status, sizeof(e->status), "Lookup failed: %s", p.error);
        else if (!p.found)
            snprintf(e->status, sizeof(e->status), "Not in the Open Food Facts database");
        else
            e->status[0] = 0;
    }
    s.ui_dirty = true;
    xSemaphoreGive(s.mtx);
}

static void do_join_body(uint32_t serial)
{
    char ssid[33], pass[65];
    xSemaphoreTake(s.mtx, portMAX_DELAY);
    int i = find_serial(serial);
    if (i < 0) {
        xSemaphoreGive(s.mtx);
        return;
    }
    strlcpy(ssid, s.hist[i]->content.ssid, sizeof(ssid));
    strlcpy(pass, s.hist[i]->content.password, sizeof(pass));
    snprintf(s.hist[i]->status, sizeof(s.hist[i]->status), "Joining %s ...", ssid);
    s.ui_dirty = true;
    xSemaphoreGive(s.mtx);

    /* save=true: stored on the Tab5 only if the connection works */
    esp_err_t err = tab5_wifi_connect_to(ssid, pass, true, 20000);
    char ip[20] = "";
    if (err == ESP_OK)
        tab5_wifi_ip(ip, sizeof(ip));
    else
        tab5_wifi_connect(0);   /* go back to the saved network */
    ESP_LOGI(TAG, "join '%s': %s %s", ssid, esp_err_to_name(err), ip);

    xSemaphoreTake(s.mtx, portMAX_DELAY);
    i = find_serial(serial);
    if (i >= 0) {
        if (err == ESP_OK)
            snprintf(s.hist[i]->status, sizeof(s.hist[i]->status), "Connected, IP %s (saved)", ip);
        else
            snprintf(s.hist[i]->status, sizeof(s.hist[i]->status),
                     "Could not join: network not in range, or wrong password. Back on the saved network.");
    }
    s.ui_dirty = true;
    xSemaphoreGive(s.mtx);
}

/* Joining may save the network in flash (NVS). Flash writes need a task whose
 * stack is in internal RAM, so the join runs in its own small task. */
static SemaphoreHandle_t s_join_done;
static void join_task(void *arg)
{
    do_join_body((uint32_t)(uintptr_t)arg);
    xSemaphoreGive(s_join_done);
    vTaskDelete(NULL);
}

static void do_join(uint32_t serial)
{
    if (!s_join_done)
        s_join_done = xSemaphoreCreateBinary();
    if (xTaskCreate(join_task, "scan_join", 4096, (void *)(uintptr_t)serial, 2, NULL) == pdPASS)
        xSemaphoreTake(s_join_done, portMAX_DELAY);
}

static void work_task(void *arg)
{
    job_t j;
    while (!s.stop) {
        if (xQueueReceive(s.jobs, &j, pdMS_TO_TICKS(200)) != pdTRUE)
            continue;
        if (j.kind == JOB_LOOKUP)
            do_lookup(j.serial);
        else
            do_join(j.serial);
    }
    xSemaphoreGive(s.work_done);
    vTaskSuspend(NULL);   /* stop() deletes this task (its stack is in PSRAM) */
}

/* ---- a code was read --------------------------------------------------------- */

static void on_code(const scan_result_t *r, int crop_x, int crop_y)
{
    /* outline on the preview: crop -> camera frame -> preview coordinates */
    int vx[4], vy[4];
    bool ok = true;
    for (int i = 0; i < 4; i++)
        ok &= tab5_camera_preview_frame_to_view(s.preview, crop_x + r->x[i], crop_y + r->y[i], &vx[i], &vy[i]);
    taskENTER_CRITICAL(&s.mux);
    memcpy(s.hl_x, vx, sizeof(vx));
    memcpy(s.hl_y, vy, sizeof(vy));
    s.hl_until = esp_timer_get_time() + HIGHLIGHT_MS * 1000;
    taskEXIT_CRITICAL(&s.mux);
    (void)ok;

    /* A code that stays in view is read several times per second: it counts once,
     * and again only after it was out of view for SAME_CODE_MS. */
    int64_t now = esp_timer_get_time();
    uint32_t h = 2166136261u;                      /* FNV-1a hash of the text */
    for (const char *c = r->text; *c; c++)
        h = (h ^ (uint8_t)*c) * 16777619u;
    int slot = 0;
    bool repeat = false;
    for (int i = 0; i < 6; i++) {
        if (s.recent[i].hash == h && s.recent[i].us) {
            repeat = now - s.recent[i].us < SAME_CODE_MS * 1000;
            slot = i;
            break;
        }
        if (s.recent[i].us < s.recent[slot].us)
            slot = i;                              /* oldest: reused for a new code */
    }
    s.recent[slot].hash = h;
    s.recent[slot].us = now;
    if (repeat)
        return;

    ESP_LOGI(TAG, "read %s '%s'", r->format, r->text);
    if (s.audio_ok)
        tab5_audio_tone(1760, 90, 60);  /* beep */
    xSemaphoreTake(s.mtx, portMAX_DELAY);
    entry_t *e = history_add(r);
    s.shown = 0;
    s.ui_dirty = true;
    if (e && e->content.kind == CONTENT_PRODUCT && !e->looked_up)
        queue_job(JOB_LOOKUP, 0);
    xSemaphoreGive(s.mtx);
}

/* ---- scan task ----------------------------------------------------------------- */

static void scan_task(void *arg)
{
    tab5_cam_frame_t f = {0};
    uint8_t *grey = NULL;
    size_t grey_cap = 0;
    scan_result_t res[4];
    int n_iter = 0;
    s.stats_t0 = esp_timer_get_time();
    while (!s.stop) {
        if (tab5_camera_get_frame(&f, f.seq, 300) != ESP_OK)
            continue;
        /* reticle -> camera frame rectangle (the camera is mounted sideways) */
        int ax, ay, bx, by;
        bool okm = tab5_camera_preview_view_to_frame(s.preview, s.rx, s.ry, &ax, &ay);
        okm &= tab5_camera_preview_view_to_frame(s.preview, s.rx + s.rw - 1, s.ry + s.rh - 1, &bx, &by);
        if (!okm) {   /* preview geometry not known yet (first frames) */
            tab5_camera_release_frame(&f);
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        int x0 = ax < bx ? ax : bx, y0 = ay < by ? ay : by;
        int cw = abs(bx - ax) + 1, ch = abs(by - ay) + 1;
        if (x0 + cw > f.width)
            cw = f.width - x0;
        if (y0 + ch > f.height)
            ch = f.height - y0;
        if ((size_t)cw * ch > grey_cap) {
            free(grey);
            grey_cap = (size_t)cw * ch;
            grey = heap_caps_malloc(grey_cap, MALLOC_CAP_SPIRAM);
            if (!grey) {
                grey_cap = 0;
                tab5_camera_release_frame(&f);
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
        }
        int64_t t0 = esp_timer_get_time();
        tab5_camera_grey_crop(&f, x0, y0, cw, ch, grey);
        tab5_camera_release_frame(&f);
        int64_t t1 = esp_timer_get_time();
        int what = SCAN_1D | SCAN_1D_ROT | (n_iter % 3 == 2 ? SCAN_QR : SCAN_QR_HALF);
        int n = scan_decode(grey, cw, ch, cw, what, res, 4);
        int64_t t2 = esp_timer_get_time();
        n_iter++;
        s.last_ms_grey = (t1 - t0) / 1000;
        s.last_ms_decode = (t2 - t1) / 1000;
        for (int i = 0; i < n && !s.stop; i++)
            on_code(&res[i], x0, y0);
        s.scans++;
        int64_t dt = t2 - s.stats_t0;
        if (dt > 2000000) {
            s.scans_per_s = s.scans * 1e6f / dt;
            ESP_LOGI(TAG, "%.1f scans/s (crop %dx%d: grey %d ms, decode %d ms)", s.scans_per_s, cw, ch,
                     s.last_ms_grey, s.last_ms_decode);
            s.scans = 0;
            s.stats_t0 = t2;
        }
        vTaskDelay(1);   /* let lower-priority work and the idle task run */
    }
    free(grey);
    xSemaphoreGive(s.scan_done);
    vTaskSuspend(NULL);   /* stop() deletes this task (its stack is in PSRAM) */
}

/* ---- UI ------------------------------------------------------------------- */

static void show_entry(int idx);

static void card_btn_clicked(lv_event_t *e)
{
    xSemaphoreTake(s.mtx, portMAX_DELAY);
    if (s.shown >= 0 && s.shown < s.nhist) {
        entry_t *en = s.hist[s.shown];
        if (en->content.kind == CONTENT_WIFI)
            queue_job(JOB_JOIN, s.shown);
        else if (en->content.kind == CONTENT_PRODUCT && !en->lookup_busy) {
            en->looked_up = false;
            queue_job(JOB_LOOKUP, s.shown);
        }
    }
    xSemaphoreGive(s.mtx);
}

static void list_clicked(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    xSemaphoreTake(s.mtx, portMAX_DELAY);
    s.shown = idx;
    s.ui_dirty = true;
    xSemaphoreGive(s.mtx);
}

static const char *kind_symbol(content_kind_t k)
{
    switch (k) {
    case CONTENT_URL: return LV_SYMBOL_HOME;
    case CONTENT_WIFI: return LV_SYMBOL_WIFI;
    case CONTENT_PRODUCT: return LV_SYMBOL_LIST;
    default: return LV_SYMBOL_FILE;
    }
}

/* Lock + s.mtx held. */
static void show_entry(int idx)
{
    lv_obj_add_flag(s.card_btn, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s.card_img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_width(s.card_text, 680);
    lv_obj_set_width(s.card_detail, 680);
    if (idx < 0 || idx >= s.nhist) {
        lv_label_set_text(s.card_title, "Nothing read yet");
        lv_label_set_text(s.card_text, "Hold a QR code or a barcode inside the frame.");
        lv_obj_set_style_text_font(s.card_text, &lv_font_montserrat_24, 0);
        lv_label_set_text(s.card_detail, "Test codes: demos/code_scanner/samples");
        return;
    }
    entry_t *e = s.hist[idx];
    const content_t *c = &e->content;
    lv_label_set_text_fmt(s.card_title, "%s  %s  (%s)", kind_symbol(c->kind), content_kind_name(c->kind), e->format);
    const char *detail = e->status;
    switch (c->kind) {
    case CONTENT_URL:
        lv_obj_set_style_text_font(s.card_text, strlen(e->text) < 40 ? &lv_font_montserrat_40 : &lv_font_montserrat_28, 0);
        lv_label_set_text(s.card_text, e->text);
        if (!detail[0])
            detail = "A web address: open it on your phone or computer.";
        break;
    case CONTENT_WIFI:
        lv_obj_set_style_text_font(s.card_text, &lv_font_montserrat_40, 0);
        lv_label_set_text(s.card_text, c->ssid);
        lv_obj_set_width(s.card_text, 440);
        lv_label_set_text(s.card_btn_label, LV_SYMBOL_WIFI " Join this network");
        lv_obj_remove_flag(s.card_btn, LV_OBJ_FLAG_HIDDEN);
        if (!detail[0])
            detail = c->password[0] ? "Password included in the code." : "Open network (no password).";
        break;
    case CONTENT_PRODUCT: {
        const product_t *p = &e->product;
        lv_obj_set_style_text_font(s.card_text, &lv_font_montserrat_32, 0);
        if (e->looked_up && p->found) {
            lv_label_set_text_fmt(s.card_text, "%s", p->name[0] ? p->name : "(no name)");
            static char d[200];
            char grade[24] = "";
            if (p->nutriscore[0])
                snprintf(grade, sizeof(grade), "   Nutri-Score %c", toupper((unsigned char)p->nutriscore[0]));
            snprintf(d, sizeof(d), "%s%s%s%s\nbarcode %s", p->brand, p->brand[0] && p->quantity[0] ? ", " : "",
                     p->quantity, grade, c->product);
            detail = d;
            if (p->image) {
                /* the card keeps its own copy: the history entry may change or go away */
                size_t n = (size_t)p->image_w * p->image_h * 2;
                lv_image_set_src(s.card_img, NULL);
                lv_image_cache_drop(&s.img_dsc);
                free(s.card_pix);
                s.card_pix = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
                if (s.card_pix)
                    memcpy(s.card_pix, p->image, n);
                s.img_dsc = (lv_image_dsc_t){
                    .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565,
                               .w = p->image_w, .h = p->image_h, .stride = p->image_w * 2},
                    .data_size = n,
                    .data = (const uint8_t *)s.card_pix,
                };
                lv_image_set_src(s.card_img, &s.img_dsc);
                int big = p->image_w > p->image_h ? p->image_w : p->image_h;
                lv_image_set_scale(s.card_img, 160 * 256 / (big ? big : 1));
                lv_obj_remove_flag(s.card_img, LV_OBJ_FLAG_HIDDEN);
                lv_obj_set_width(s.card_text, 500);
                lv_obj_set_width(s.card_detail, 500);
            }
        } else {
            lv_label_set_text(s.card_text, c->product);
            if (!e->lookup_busy) {
                lv_label_set_text(s.card_btn_label, LV_SYMBOL_REFRESH " Look up");
                lv_obj_remove_flag(s.card_btn, LV_OBJ_FLAG_HIDDEN);
                lv_obj_set_width(s.card_text, 440);
            }
        }
        if (!detail[0])
            detail = "A shop product number.";
        break;
    }
    default:
        lv_obj_set_style_text_font(s.card_text, strlen(e->text) < 60 ? &lv_font_montserrat_32 : &lv_font_montserrat_24, 0);
        lv_label_set_text(s.card_text, e->text);
        if (!detail[0])
            detail = "";
        break;
    }
    lv_label_set_text(s.card_detail, detail);
}

/* Lock + s.mtx held. */
static void rebuild_list(void)
{
    lv_obj_clean(s.list);
    if (!s.nhist) {
        lv_obj_t *l = lv_label_create(s.list);
        lv_label_set_text(l, "History: empty");
        lv_obj_set_style_text_color(l, lv_color_hex(0x8a8a8a), 0);
        return;
    }
    for (int i = 0; i < s.nhist; i++) {
        entry_t *e = s.hist[i];
        char line[120];
        const char *what = e->content.kind == CONTENT_WIFI ? e->content.ssid
                           : (e->content.kind == CONTENT_PRODUCT && e->product.found) ? e->product.name : e->text;
        snprintf(line, sizeof(line), "%s  %.70s", e->format, what);
        lv_obj_t *b = lv_list_add_button(s.list, kind_symbol(e->content.kind), line);
        lv_obj_set_style_bg_color(b, lv_color_hex(i == s.shown ? 0x2a3f5a : 0x1e1e1e), 0);
        lv_obj_add_event_cb(b, list_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *lab = lv_obj_get_child(b, 1);
        if (lab)
            lv_label_set_long_mode(lab, LV_LABEL_LONG_MODE_DOTS);
    }
}

static void ui_timer(lv_timer_t *t)
{
    if (!s.cam_ok)
        return;
    lv_label_set_text_fmt(s.stats, "%.1f scans/s   preview %.0f fps%s", s.scans_per_s,
                          tab5_camera_preview_fps(s.preview), tab5_camera_injected() ? "   [TEST PICTURE]" : "");
    if (xSemaphoreTake(s.mtx, 0) != pdTRUE)
        return;
    if (s.ui_dirty) {
        s.ui_dirty = false;
        rebuild_list();
        show_entry(s.shown);
    }
    xSemaphoreGive(s.mtx);
}

static lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_label_set_text(l, "");
    return l;
}

/* ---- remote commands (testing without a person at the board) ---------------- */

static bool s_running;

static void cmd_scan(const char *args)
{
    char buf[SCAN_TEXT_MAX + 40];
    strlcpy(buf, args, sizeof(buf));
    char *av[4];
    int ac = tab5_remote_split(buf, av, 4);
    if (!s_running) {
        tab5_remote_reply("error code_scanner is not open (tab5.py launch code_scanner)");
        return;
    }
    if (ac == 0 || !strcmp(av[0], "status")) {
        tab5_remote_reply("scans_per_s %.1f", s.scans_per_s);
        tab5_remote_reply("ms_grey %d", s.last_ms_grey);
        tab5_remote_reply("ms_decode %d", s.last_ms_decode);
        tab5_remote_reply("history %d", s.nhist);
        tab5_remote_reply("injected %d", tab5_camera_injected());
    } else if (!strcmp(av[0], "history")) {
        xSemaphoreTake(s.mtx, portMAX_DELAY);
        for (int i = 0; i < s.nhist; i++) {
            entry_t *e = s.hist[i];
            tab5_remote_reply("%d %s %s \"%.150s\" %s%s%s", i, e->format, content_kind_name(e->content.kind), e->text,
                              e->product.found ? e->product.name : "", e->product.found ? " / " : "", e->status);
        }
        xSemaphoreGive(s.mtx);
    } else if (!strcmp(av[0], "result") && ac >= 3) {
        /* pretend the camera read this: scan result QRCode "WIFI:S:x;P:y;;" */
        scan_result_t r = {0};
        strlcpy(r.format, av[1], sizeof(r.format));
        strlcpy(r.text, av[2], sizeof(r.text));
        memset(s.recent, 0, sizeof(s.recent));
        on_code(&r, 0, 0);
        tab5_remote_reply("ok");
    } else if (!strcmp(av[0], "show") && ac >= 2) {
        xSemaphoreTake(s.mtx, portMAX_DELAY);
        s.shown = atoi(av[1]);
        s.ui_dirty = true;
        xSemaphoreGive(s.mtx);
        tab5_remote_reply("ok");
    } else if (!strcmp(av[0], "clear")) {
        xSemaphoreTake(s.mtx, portMAX_DELAY);
        memset(s.recent, 0, sizeof(s.recent));
        s.ui_dirty = true;
        xSemaphoreGive(s.mtx);
        tab5_remote_reply("ok (next read of the same code counts again)");
    } else {
        tab5_remote_reply("error usage: scan status | history | result FORMAT TEXT | show N | clear");
    }
}

/* Registered at boot, so the command also answers while the demo is closed. */
__attribute__((constructor)) static void register_remote_command(void)
{
    tab5_remote_add_command("scan", "code_scanner: status | history | result FORMAT TEXT | show N | clear", cmd_scan);
}

/* ---- start / stop ---------------------------------------------------------------- */

static void cs_start(lv_obj_t *screen)
{
    memset(&s, 0, sizeof(s));
    s.mux = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;
    s.shown = -1;
    s.screen = screen;
    lv_obj_update_layout(screen);
    int H = lv_obj_get_height(screen);
    int pv_h = H - 450;
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x101010), 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    esp_err_t err = tab5_camera_start(NULL);
    s.cam_ok = err == ESP_OK;
    if (!s.cam_ok) {
        lv_obj_t *l = label(screen, &lv_font_montserrat_28, 0xff8080);
        lv_label_set_text_fmt(l, "Camera did not start (%s)", esp_err_to_name(err));
        lv_obj_center(l);
        return;
    }
    s.audio_ok = tab5_audio_start() == ESP_OK;

    s.rw = RETICLE_W;
    s.rh = RETICLE_H < pv_h - 120 ? RETICLE_H : pv_h - 120;
    s.rx = (720 - s.rw) / 2;
    s.ry = (pv_h - s.rh) / 2;
    tab5_cam_preview_config_t pc = {.overlay = overlay, .fill = true, .max_fps = 15};   /* leave CPU for the rest */
    s.preview = tab5_camera_preview_create(screen, 720, pv_h, &pc);
    lv_obj_align(s.preview, LV_ALIGN_TOP_MID, 0, 0);

    s.hint = label(s.preview, &lv_font_montserrat_24, 0xffffff);
    lv_label_set_text(s.hint, "Hold a QR code or barcode inside the frame");
    lv_obj_align(s.hint, LV_ALIGN_TOP_MID, 0, 16);
    s.stats = label(s.preview, &lv_font_montserrat_20, 0xc0c0c0);
    lv_obj_align(s.stats, LV_ALIGN_BOTTOM_MID, 0, -12);

    /* result card */
    s.card = lv_obj_create(screen);
    lv_obj_set_size(s.card, 720, 250);
    lv_obj_align(s.card, LV_ALIGN_TOP_MID, 0, pv_h);
    lv_obj_set_style_radius(s.card, 0, 0);
    lv_obj_set_style_border_width(s.card, 0, 0);
    lv_obj_set_style_bg_color(s.card, lv_color_hex(0x1b2430), 0);
    lv_obj_set_style_pad_all(s.card, 16, 0);
    lv_obj_remove_flag(s.card, LV_OBJ_FLAG_SCROLLABLE);
    s.card_title = label(s.card, &lv_font_montserrat_20, 0x7fb3ff);
    lv_obj_align(s.card_title, LV_ALIGN_TOP_LEFT, 0, 0);
    s.card_text = label(s.card, &lv_font_montserrat_32, 0xffffff);
    lv_label_set_long_mode(s.card_text, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_size(s.card_text, 680, LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(s.card_text, 110, 0);
    lv_obj_align(s.card_text, LV_ALIGN_TOP_LEFT, 0, 34);
    s.card_detail = label(s.card, &lv_font_montserrat_20, 0xb8c4d0);
    lv_label_set_long_mode(s.card_detail, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_size(s.card_detail, 680, 60);
    lv_obj_align(s.card_detail, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    s.card_img = lv_image_create(s.card);
    lv_obj_set_size(s.card_img, 160, 160);
    lv_image_set_inner_align(s.card_img, LV_IMAGE_ALIGN_CENTER);
    lv_obj_align(s.card_img, LV_ALIGN_TOP_RIGHT, 0, 20);
    lv_obj_add_flag(s.card_img, LV_OBJ_FLAG_HIDDEN);
    s.card_btn = lv_button_create(s.card);
    lv_obj_set_size(s.card_btn, 230, 80);
    lv_obj_align(s.card_btn, LV_ALIGN_TOP_RIGHT, 0, 30);
    lv_obj_add_event_cb(s.card_btn, card_btn_clicked, LV_EVENT_CLICKED, NULL);
    s.card_btn_label = label(s.card_btn, &lv_font_montserrat_20, 0xffffff);
    lv_obj_center(s.card_btn_label);
    lv_obj_add_flag(s.card_btn, LV_OBJ_FLAG_HIDDEN);

    /* history */
    s.list = lv_list_create(screen);
    lv_obj_set_size(s.list, 720, H - pv_h - 250);
    lv_obj_align(s.list, LV_ALIGN_TOP_MID, 0, pv_h + 250);
    lv_obj_set_style_radius(s.list, 0, 0);
    lv_obj_set_style_border_width(s.list, 0, 0);
    lv_obj_set_style_bg_color(s.list, lv_color_hex(0x141414), 0);
    lv_obj_set_style_text_font(s.list, &lv_font_montserrat_20, 0);
    lv_obj_set_style_pad_row(s.list, 2, 0);

    s.mtx = xSemaphoreCreateMutex();
    s.scan_done = xSemaphoreCreateBinary();
    s.work_done = xSemaphoreCreateBinary();
    s.jobs = xQueueCreate(4, sizeof(job_t));
    rebuild_list();
    show_entry(-1);
    s.timer = lv_timer_create(ui_timer, 250, NULL);

    /* Stacks in PSRAM: internal RAM is scarce and Wi-Fi needs it. zxing wants a
     * deep stack, HTTPS (product lookup) a medium one. */
    xTaskCreatePinnedToCoreWithCaps(scan_task, "scan", 32 * 1024, NULL, 3, &s.scan_task, 1, MALLOC_CAP_SPIRAM);
    xTaskCreatePinnedToCoreWithCaps(work_task, "scan_work", 8 * 1024, NULL, 2, &s.work_task, tskNO_AFFINITY,
                                    MALLOC_CAP_SPIRAM);
    s_running = true;
}

static void cs_stop(void)
{
    s_running = false;
    if (s.cam_ok) {
        s.stop = true;
        tab5_lock(-1);
        lv_timer_delete(s.timer);
        tab5_unlock();
        xSemaphoreTake(s.scan_done, portMAX_DELAY);
        xSemaphoreTake(s.work_done, portMAX_DELAY);   /* at most one network request (<= 15 s) */
        vTaskDeleteWithCaps(s.scan_task);
        vTaskDeleteWithCaps(s.work_task);
        tab5_camera_preview_delete(s.preview);
        tab5_camera_stop();
        if (s.audio_ok)
            tab5_audio_stop();
        tab5_lock(-1);
        lv_image_set_src(s.card_img, NULL);           /* the picture is freed below */
        lv_image_cache_drop(&s.img_dsc);
        tab5_unlock();
        free(s.card_pix);
        for (int i = 0; i < s.nhist; i++)
            entry_free(s.hist[i]);
        vSemaphoreDelete(s.mtx);
        vSemaphoreDelete(s.scan_done);
        vSemaphoreDelete(s.work_done);
        vQueueDelete(s.jobs);
    }
}

TAB5_DEMO(code_scanner,
          .title = "Code Scanner",
          .description = "Read QR codes and barcodes: links, Wi-Fi, products.",
          .icon = LV_SYMBOL_LIST,
          .order = 110,
          .group = "Camera and AI",
          .start = cs_start,
          .stop = cs_stop);
