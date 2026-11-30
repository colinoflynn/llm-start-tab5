/*
 * sd_files: a file browser for the microSD card and the internal storage.
 *   - folders, file sizes, free space
 *   - view text files and pictures (PNG via LVGL's lodepng, JPEG via the
 *     ESP32-P4's hardware JPEG decoder), delete with a confirmation
 *   - "write a log line every second", with how to remove the card safely
 *
 * All file work happens in one worker task (an SD card can take a while to
 * answer); the touch handlers only post jobs to it. The worker updates the
 * screen between tab5_lock()/tab5_unlock().
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <dirent.h>
#include <errno.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "driver/jpeg_decode.h"
#include "libs/lodepng/lodepng.h"
#include "tab5.h"
#include "tab5_storage.h"

static const char *TAG = "sd_files";

#define MAX_ENTRIES   300
#define PATH_LEN      256
#define TEXT_MAX      (24 * 1024)
#define FILE_MAX      (12 * 1024 * 1024)       /* biggest picture file we try to show */
#define PIXELS_MAX    (16 * 1024 * 1024 / 4)   /* PNG: 16 MB of decoded RGBA */
#define JPEG_OUT_MAX  (24 * 1024 * 1024)       /* JPEG: decoded RGB565 bytes */
#define LOG_NAME      "sd_files_log.txt"

typedef enum { JOB_LIST, JOB_OPEN, JOB_DELETE, JOB_SD_MOUNT, JOB_SD_EJECT, JOB_LOG, JOB_QUIT } job_type_t;

typedef struct {
    job_type_t type;
    int arg;
    char path[PATH_LEN];
} job_t;

typedef struct {
    char name[96];
    bool dir;
    uint32_t size;
} entry_t;

static struct {
    /* UI */
    lv_obj_t *root;
    lv_obj_t *btn_sd, *btn_int, *space_lbl, *space_bar, *eject_btn, *eject_lbl;
    lv_obj_t *path_lbl, *list;
    lv_obj_t *log_sw, *log_lbl;
    lv_obj_t *viewer, *view_title, *view_body, *view_img, *view_del;
    lv_obj_t *confirm;
    lv_image_dsc_t img_dsc;
    uint16_t *img_px;            /* picture shown in the viewer (RGB565, PSRAM) */
    int view_w, view_h;          /* room for pictures */
    /* state */
    char cwd[PATH_LEN];
    char viewing[PATH_LEN];
    entry_t *entries;            /* PSRAM */
    int n_entries;
    bool have_sd;                /* we hold one SD reference */
    bool logging;
    int log_lines;
    char log_path[PATH_LEN];
    /* task */
    QueueHandle_t q;
    SemaphoreHandle_t done;
    jpeg_decoder_handle_t jpeg;
} s;

/* ---- small helpers ------------------------------------------------------------- */

static void post(job_type_t type, const char *path, int arg)
{
    job_t j = { .type = type, .arg = arg };
    if (path) {
        snprintf(j.path, sizeof(j.path), "%s", path);
    }
    xQueueSend(s.q, &j, 0);
}

static bool ends_with(const char *name, const char *ext)
{
    size_t n = strlen(name), e = strlen(ext);
    return n > e && strcasecmp(name + n - e, ext) == 0;
}

static int cmp_entry(const void *a, const void *b)
{
    const entry_t *x = a, *y = b;
    if (x->dir != y->dir) {
        return x->dir ? -1 : 1;
    }
    return strcasecmp(x->name, y->name);
}

static const char *icon_for(const entry_t *e)
{
    if (e->dir) {
        return LV_SYMBOL_DIRECTORY;
    }
    if (ends_with(e->name, ".png") || ends_with(e->name, ".jpg") || ends_with(e->name, ".jpeg")) {
        return LV_SYMBOL_IMAGE;
    }
    if (ends_with(e->name, ".wav") || ends_with(e->name, ".mp3")) {
        return LV_SYMBOL_AUDIO;
    }
    return LV_SYMBOL_FILE;
}

/* ---- screen updates (called by the worker with the lock held) -------------------- */

static void show_space(void)
{
    uint64_t total = 0, fr = 0;
    char a[16], b[16];
    bool on_sd = strncmp(s.cwd, TAB5_STORAGE_SD_PATH, strlen(TAB5_STORAGE_SD_PATH)) == 0;
    if (tab5_storage_space(s.cwd, &total, &fr) == ESP_OK && total) {
        tab5_storage_format_size(fr, a, sizeof(a));
        tab5_storage_format_size(total, b, sizeof(b));
        lv_label_set_text_fmt(s.space_lbl, "%s: %s free of %s", on_sd ? "SD card" : "Internal", a, b);
        lv_bar_set_value(s.space_bar, (int)((total - fr) * 1000 / total), LV_ANIM_OFF);
    } else {
        lv_label_set_text(s.space_lbl, on_sd ? "No SD card" : "Internal storage not ready");
        lv_bar_set_value(s.space_bar, 0, LV_ANIM_OFF);
    }
    /* storage choice buttons: the current one is highlighted */
    lv_obj_set_state(s.btn_sd, LV_STATE_CHECKED, on_sd);
    lv_obj_set_state(s.btn_int, LV_STATE_CHECKED, !on_sd);
    if (tab5_storage_sd_mounted()) {
        lv_label_set_text(s.eject_lbl, LV_SYMBOL_EJECT " Eject");
    } else {
        lv_label_set_text(s.eject_lbl, LV_SYMBOL_SD_CARD " Mount");
    }
}

static void entry_clicked(lv_event_t *e);

static void show_list(const char *error)
{
    lv_label_set_text(s.path_lbl, s.cwd);
    lv_obj_clean(s.list);
    if (error) {
        lv_obj_t *l = lv_label_create(s.list);
        lv_label_set_text(l, error);
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(l, lv_pct(100));
    } else if (s.n_entries == 0) {
        lv_list_add_text(s.list, "(empty folder)");
    }
    for (int i = 0; i < s.n_entries; i++) {
        entry_t *en = &s.entries[i];
        char txt[128];
        if (en->dir) {
            snprintf(txt, sizeof(txt), "%s/", en->name);
        } else {
            char sz[16];
            tab5_storage_format_size(en->size, sz, sizeof(sz));
            snprintf(txt, sizeof(txt), "%s   (%s)", en->name, sz);
        }
        lv_obj_t *b = lv_list_add_button(s.list, icon_for(en), txt);
        lv_obj_set_height(b, 64);
        lv_obj_add_event_cb(b, entry_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
    lv_obj_scroll_to_y(s.list, 0, LV_ANIM_OFF);
    show_space();
}

static void show_log_status(const char *msg)
{
    if (msg) {
        lv_label_set_text(s.log_lbl, msg);
    } else if (s.logging) {
        lv_label_set_text_fmt(s.log_lbl, "Writing to %s: %d lines so far", s.log_path, s.log_lines);
    } else {
        lv_label_set_text(s.log_lbl, "Off. Turn on to add one line per second to a log file.");
    }
    lv_obj_set_state(s.log_sw, LV_STATE_CHECKED, s.logging);
}

/* ---- viewer -------------------------------------------------------------------- */

static void viewer_free_image(void)
{
    if (s.view_img) {
        lv_image_set_src(s.view_img, NULL);
    }
    heap_caps_free(s.img_px);
    s.img_px = NULL;
}

static void viewer_close(void)
{
    viewer_free_image();
    lv_obj_add_flag(s.viewer, LV_OBJ_FLAG_HIDDEN);
    s.viewing[0] = 0;
}

/* Fit a w x h picture into the viewer; returns a new RGB565 buffer. get(x,y)
 * reads the source. Nearest-neighbour: fast and good enough for a preview. */
typedef uint16_t (*px_fn)(const void *src, int stride, int x, int y);

static uint16_t px_rgba(const void *src, int stride, int x, int y)
{
    const uint8_t *p = (const uint8_t *)src + (size_t)y * stride + x * 4;
    /* blend over dark grey so transparent parts are visible */
    int a = p[3], bg = 0x30;
    int r = (p[0] * a + bg * (255 - a)) / 255, g = (p[1] * a + bg * (255 - a)) / 255, b = (p[2] * a + bg * (255 - a)) / 255;
    return (uint16_t)(((r & 0xf8) << 8) | ((g & 0xfc) << 3) | (b >> 3));
}

static uint16_t px_565(const void *src, int stride, int x, int y)
{
    return *(const uint16_t *)((const uint8_t *)src + (size_t)y * stride + x * 2);
}

static uint16_t *fit(const void *src, int w, int h, int stride, px_fn get, int *ow, int *oh)
{
    float k = (float)s.view_w / w;
    if ((float)s.view_h / h < k) {
        k = (float)s.view_h / h;
    }
    if (k > 4) {
        k = 4;   /* tiny pictures: at most 4x */
    }
    int dw = (int)(w * k), dh = (int)(h * k);
    if (dw < 1) {
        dw = 1;
    }
    if (dh < 1) {
        dh = 1;
    }
    uint16_t *out = heap_caps_malloc((size_t)dw * dh * 2, MALLOC_CAP_SPIRAM);
    if (!out) {
        return NULL;
    }
    for (int y = 0; y < dh; y++) {
        int sy = (int)(y / k);
        for (int x = 0; x < dw; x++) {
            out[y * dw + x] = get(src, stride, (int)(x / k), sy);
        }
    }
    *ow = dw;
    *oh = dh;
    return out;
}

static uint8_t *read_all(const char *path, size_t max, size_t *len, char *err, size_t errlen)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        snprintf(err, errlen, "Cannot open: %s", strerror(errno));
        return NULL;
    }
    struct stat st;
    fstat(fileno(f), &st);
    if ((size_t)st.st_size > max) {
        fclose(f);
        snprintf(err, errlen, "Too big to show here (%u KB; limit %u KB).", (unsigned)(st.st_size / 1024),
                 (unsigned)(max / 1024));
        return NULL;
    }
    uint8_t *buf = heap_caps_malloc(st.st_size + 1, MALLOC_CAP_SPIRAM);
    if (!buf) {
        fclose(f);
        snprintf(err, errlen, "Not enough memory.");
        return NULL;
    }
    *len = fread(buf, 1, st.st_size, f);
    buf[*len] = 0;
    fclose(f);
    return buf;
}

/* returns an RGB565 preview or NULL with err filled in */
static uint16_t *decode_png(const uint8_t *data, size_t len, int *ow, int *oh, char *err, size_t errlen)
{
    if (len < 24 || memcmp(data, "\x89PNG", 4) != 0) {
        snprintf(err, errlen, "Not a PNG file.");
        return NULL;
    }
    uint32_t w = (data[16] << 24) | (data[17] << 16) | (data[18] << 8) | data[19];
    uint32_t h = (data[20] << 24) | (data[21] << 16) | (data[22] << 8) | data[23];
    if (!w || !h || (uint64_t)w * h > PIXELS_MAX) {
        snprintf(err, errlen, "PNG is %lu x %lu: too many pixels for the preview.", (unsigned long)w, (unsigned long)h);
        return NULL;
    }
    /* LVGL's copy of lodepng returns an lv_draw_buf_t (RGBA bytes in ->data),
     * not a plain pixel array like upstream lodepng */
    lv_draw_buf_t *rgba = NULL;
    unsigned uw, uh;
    unsigned e = lodepng_decode32((unsigned char **)&rgba, &uw, &uh, data, len);
    if (e || !rgba) {
        snprintf(err, errlen, "PNG decode error: %s", lodepng_error_text(e));
        if (rgba) {
            lv_draw_buf_destroy(rgba);
        }
        return NULL;
    }
    uint16_t *out = fit(rgba->data, uw, uh, rgba->header.stride, px_rgba, ow, oh);
    lv_draw_buf_destroy(rgba);
    if (!out) {
        snprintf(err, errlen, "Not enough memory.");
    }
    return out;
}

static uint16_t *decode_jpeg(const uint8_t *data, size_t len, int *ow, int *oh, char *err, size_t errlen)
{
    jpeg_decode_picture_info_t info;
    if (jpeg_decoder_get_info(data, len, &info) != ESP_OK || !info.width || !info.height) {
        snprintf(err, errlen, "Not a JPEG the hardware decoder understands\n(progressive JPEGs are not supported).");
        return NULL;
    }
    uint32_t pw = (info.width + 15) & ~15u, ph = (info.height + 15) & ~15u;
    if ((uint64_t)pw * ph * 2 > JPEG_OUT_MAX) {
        snprintf(err, errlen, "JPEG is %lu x %lu: too many pixels for the preview.", (unsigned long)info.width,
                 (unsigned long)info.height);
        return NULL;
    }
    if (!s.jpeg) {
        jpeg_decode_engine_cfg_t ec = { .timeout_ms = 3000 };
        if (jpeg_new_decoder_engine(&ec, &s.jpeg) != ESP_OK) {
            snprintf(err, errlen, "JPEG decoder not available.");
            return NULL;
        }
    }
    jpeg_decode_memory_alloc_cfg_t mc = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };
    size_t cap = 0;
    uint8_t *px = jpeg_alloc_decoder_mem((size_t)pw * ph * 2, &mc, &cap);
    if (!px) {
        snprintf(err, errlen, "Not enough memory.");
        return NULL;
    }
    jpeg_decode_cfg_t dc = {
        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,     /* = little-endian RGB565, like LVGL */
        .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
    };
    uint32_t got = 0;
    int64_t t0 = esp_timer_get_time();
    esp_err_t r = jpeg_decoder_process(s.jpeg, &dc, data, len, px, cap, &got);
    ESP_LOGI(TAG, "JPEG %lux%lu decoded by hardware in %d ms: %s", (unsigned long)info.width,
             (unsigned long)info.height, (int)((esp_timer_get_time() - t0) / 1000), esp_err_to_name(r));
    uint16_t *out = NULL;
    if (r == ESP_OK) {
        out = fit(px, info.width, info.height, pw * 2, px_565, ow, oh);
        if (!out) {
            snprintf(err, errlen, "Not enough memory.");
        }
    } else {
        snprintf(err, errlen, "JPEG decode failed (%s).", esp_err_to_name(r));
    }
    free(px);
    return out;
}

static void open_file(const char *path)
{
    char err[160] = "";
    const char *name = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
    bool is_png = ends_with(name, ".png");
    bool is_jpg = ends_with(name, ".jpg") || ends_with(name, ".jpeg");
    size_t len = 0;
    uint8_t *data = read_all(path, (is_png || is_jpg) ? FILE_MAX : TEXT_MAX, &len, err, sizeof(err));
    uint16_t *img = NULL;
    int w = 0, h = 0;
    bool binary = false;
    if (data && (is_png || is_jpg)) {
        int64_t t0 = esp_timer_get_time();
        img = is_png ? decode_png(data, len, &w, &h, err, sizeof(err)) : decode_jpeg(data, len, &w, &h, err, sizeof(err));
        ESP_LOGI(TAG, "picture %s: %s, %dx%d preview, %d ms", name, img ? "ok" : err, w, h,
                 (int)((esp_timer_get_time() - t0) / 1000));
    } else if (data) {
        /* text: show printable characters, count the rest */
        int odd = 0;
        for (size_t i = 0; i < len; i++) {
            uint8_t c = data[i];
            if (c < 32 && c != '\n' && c != '\r' && c != '\t') {
                odd++;
                data[i] = '.';
            }
        }
        binary = len && odd > (int)len / 20;
    }

    tab5_lock(-1);
    viewer_free_image();
    snprintf(s.viewing, sizeof(s.viewing), "%s", path);
    lv_label_set_text(s.view_title, name);
    lv_obj_remove_flag(s.viewer, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s.view_img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s.view_body, LV_OBJ_FLAG_HIDDEN);
    if (img) {
        s.img_px = img;
        memset(&s.img_dsc, 0, sizeof(s.img_dsc));
        s.img_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        s.img_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
        s.img_dsc.header.w = w;
        s.img_dsc.header.h = h;
        s.img_dsc.header.stride = w * 2;
        s.img_dsc.data_size = (uint32_t)w * h * 2;
        s.img_dsc.data = (const uint8_t *)img;
        lv_image_set_src(s.view_img, &s.img_dsc);
        lv_obj_remove_flag(s.view_img, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s.view_body, LV_OBJ_FLAG_HIDDEN);
    } else if (err[0]) {
        lv_label_set_text(s.view_body, err);
    } else if (binary) {
        char sz[16];
        tab5_storage_format_size(len, sz, sizeof(sz));
        lv_label_set_text_fmt(s.view_body, "%s of binary data (not text, not a PNG/JPEG picture).", sz);
    } else {
        lv_label_set_text(s.view_body, len ? (char *)data : "(empty file)");
    }
    lv_obj_scroll_to_y(lv_obj_get_parent(s.view_body), 0, LV_ANIM_OFF);
    tab5_unlock();
    heap_caps_free(data);
}

/* ---- worker -------------------------------------------------------------------- */

static void do_list(const char *path)
{
    char err[160];
    const char *error = NULL;
    snprintf(s.cwd, sizeof(s.cwd), "%s", path);
    s.n_entries = 0;
    bool sd = strncmp(path, TAB5_STORAGE_SD_PATH, strlen(TAB5_STORAGE_SD_PATH)) == 0;
    if (sd && !tab5_storage_sd_mounted()) {
        error = "No SD card mounted.\n\nInsert a FAT32-formatted microSD card and press Mount. "
                "Cards over 32 GB usually come as exFAT, which the Tab5 cannot read: reformat as FAT32 on a PC.";
    } else if (!sd) {
        tab5_storage_internal_mount();
    }
    DIR *d = error ? NULL : opendir(path);
    if (!error && !d) {
        snprintf(err, sizeof(err), "Cannot open %s: %s", path, strerror(errno));
        error = err;
    }
    if (d) {
        char *full = malloc(PATH_LEN + 100);
        struct dirent *e;
        while (full && (e = readdir(d)) != NULL && s.n_entries < MAX_ENTRIES) {
            entry_t *en = &s.entries[s.n_entries++];
            strlcpy(en->name, e->d_name, sizeof(en->name));   /* very long names are cut */
            snprintf(full, PATH_LEN + 100, "%s/%s", path, e->d_name);
            struct stat st = { 0 };
            stat(full, &st);
            en->dir = e->d_type == DT_DIR || S_ISDIR(st.st_mode);
            en->size = en->dir ? 0 : st.st_size;
        }
        closedir(d);
        free(full);
        qsort(s.entries, s.n_entries, sizeof(entry_t), cmp_entry);
    }
    ESP_LOGI(TAG, "list %s: %d entries%s", path, s.n_entries, error ? " (error)" : "");
    tab5_lock(-1);
    show_list(error);
    tab5_unlock();
}

static void log_line(void)
{
    char line[160];
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    char ts[32];
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &lt);
    snprintf(line, sizeof(line), "%s uptime=%llds free_internal=%u\n", ts, esp_timer_get_time() / 1000000,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    /* open, write, close: after every line the file is complete on the card */
    FILE *f = fopen(s.log_path, "a");
    bool ok = f && fputs(line, f) >= 0;
    if (f && fclose(f) != 0) {
        ok = false;
    }
    tab5_lock(-1);
    if (ok) {
        s.log_lines++;
        show_log_status(NULL);
    } else {
        s.logging = false;
        show_log_status("Writing failed (card removed or full?). Logging stopped.");
    }
    tab5_unlock();
}

static void set_logging(bool on)
{
    if (on && !s.logging) {
        const char *base = tab5_storage_best_path();
        if (!base) {
            tab5_lock(-1);
            show_log_status("No storage available.");
            tab5_unlock();
            return;
        }
        snprintf(s.log_path, sizeof(s.log_path), "%s/" LOG_NAME, base);
        s.logging = true;
        s.log_lines = 0;
        ESP_LOGI(TAG, "logging to %s", s.log_path);
    } else if (!on) {
        s.logging = false;
    }
    tab5_lock(-1);
    show_log_status(NULL);
    tab5_unlock();
}

static void worker(void *arg)
{
    /* first: is there a card? Show it if so, otherwise the internal storage */
    s.have_sd = tab5_storage_sd_mount() == ESP_OK;
    do_list(s.have_sd ? TAB5_STORAGE_SD_PATH : TAB5_STORAGE_INTERNAL_PATH);
    int64_t next_log = 0;
    job_t j;
    for (;;) {
        if (xQueueReceive(s.q, &j, pdMS_TO_TICKS(100))) {
            if (j.type == JOB_QUIT) {
                break;
            }
            switch (j.type) {
            case JOB_LIST:
                do_list(j.path);
                break;
            case JOB_OPEN:
                open_file(j.path);
                break;
            case JOB_DELETE: {
                struct stat st;
                int r = stat(j.path, &st) == 0 && S_ISDIR(st.st_mode) ? rmdir(j.path) : unlink(j.path);
                ESP_LOGI(TAG, "delete %s: %s", j.path, r == 0 ? "ok" : strerror(errno));
                if (strcmp(j.path, s.log_path) == 0) {
                    s.logging = false;
                }
                tab5_lock(-1);
                viewer_close();
                tab5_unlock();
                do_list(s.cwd);
                if (r != 0) {
                    tab5_lock(-1);
                    lv_label_set_text_fmt(s.path_lbl, "Could not delete: %s", strerror(errno));
                    tab5_unlock();
                }
                break;
            }
            case JOB_SD_MOUNT:
                if (!s.have_sd) {
                    s.have_sd = tab5_storage_sd_mount() == ESP_OK;
                }
                do_list(s.have_sd ? TAB5_STORAGE_SD_PATH : s.cwd);
                break;
            case JOB_SD_EJECT:
                if (s.logging && strncmp(s.log_path, TAB5_STORAGE_SD_PATH, 7) == 0) {
                    s.logging = false;    /* stop writing before letting go of the card */
                }
                if (s.have_sd) {
                    tab5_storage_sd_unmount();
                    s.have_sd = false;
                }
                do_list(TAB5_STORAGE_INTERNAL_PATH);
                tab5_lock(-1);
                show_log_status(tab5_storage_sd_mounted()
                                ? "Card released by this demo, but another demo still uses it: do not remove yet."
                                : "SD card unmounted: safe to remove.");
                tab5_unlock();
                break;
            case JOB_LOG:
                set_logging(j.arg);
                next_log = 0;
                break;
            default:
                break;
            }
        }
        if (s.logging && esp_timer_get_time() >= next_log) {
            next_log = esp_timer_get_time() + 1000000;
            log_line();
        }
    }
    if (s.jpeg) {
        jpeg_del_decoder_engine(s.jpeg);
        s.jpeg = NULL;
    }
    if (s.have_sd) {
        tab5_storage_sd_unmount();
        s.have_sd = false;
    }
    xSemaphoreGive(s.done);
    vTaskDelete(NULL);
}

/* ---- touch handlers (LVGL task: never block, just post) --------------------------- */

static void entry_clicked(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= s.n_entries) {
        return;
    }
    char path[PATH_LEN];
    strlcpy(path, s.cwd, sizeof(path));
    strlcat(path, "/", sizeof(path));
    strlcat(path, s.entries[i].name, sizeof(path));
    post(s.entries[i].dir ? JOB_LIST : JOB_OPEN, path, 0);
}

static void up_clicked(lv_event_t *e)
{
    char path[PATH_LEN];
    snprintf(path, sizeof(path), "%s", s.cwd);
    char *slash = strrchr(path, '/');
    if (slash && slash != path && strchr(path + 1, '/')) {   /* not above the mount point */
        *slash = 0;
        post(JOB_LIST, path, 0);
    }
}

static void storage_clicked(lv_event_t *e)
{
    bool sd = lv_event_get_user_data(e) != NULL;
    if (sd && !tab5_storage_sd_mounted()) {
        post(JOB_SD_MOUNT, NULL, 0);
    } else {
        post(JOB_LIST, sd ? TAB5_STORAGE_SD_PATH : TAB5_STORAGE_INTERNAL_PATH, 0);
    }
}

static void eject_clicked(lv_event_t *e)
{
    post(tab5_storage_sd_mounted() && s.have_sd ? JOB_SD_EJECT : JOB_SD_MOUNT, NULL, 0);
}

static void log_changed(lv_event_t *e)
{
    post(JOB_LOG, NULL, lv_obj_has_state(s.log_sw, LV_STATE_CHECKED));
}

static void close_clicked(lv_event_t *e)
{
    viewer_close();
}

static void confirm_clicked(lv_event_t *e)
{
    bool yes = lv_event_get_user_data(e) != NULL;
    if (yes && s.viewing[0]) {
        post(JOB_DELETE, s.viewing, 0);
    }
    lv_obj_delete_async(s.confirm);
    s.confirm = NULL;
}

static void delete_clicked(lv_event_t *e)
{
    if (s.confirm || !s.viewing[0]) {
        return;
    }
    /* a modal-looking box inside our own screen (so it is cleaned up with it) */
    s.confirm = lv_obj_create(s.root);
    lv_obj_set_size(s.confirm, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(s.confirm, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s.confirm, LV_OPA_70, 0);
    lv_obj_set_style_border_width(s.confirm, 0, 0);
    lv_obj_t *box = lv_obj_create(s.confirm);
    lv_obj_set_size(box, 600, 340);
    lv_obj_center(box);
    lv_obj_t *t = lv_label_create(box);
    lv_obj_set_width(t, lv_pct(100));
    lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
    lv_label_set_text_fmt(t, "Delete this file for good?\n\n%s", s.viewing);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_t *no = lv_button_create(box);
    lv_obj_set_size(no, 240, 80);
    lv_obj_align(no, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_add_event_cb(no, confirm_clicked, LV_EVENT_CLICKED, NULL);
    lv_label_set_text(lv_label_create(no), "Keep it");
    lv_obj_center(lv_obj_get_child(no, 0));
    lv_obj_t *yes = lv_button_create(box);
    lv_obj_set_size(yes, 240, 80);
    lv_obj_align(yes, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_set_style_bg_color(yes, lv_palette_main(LV_PALETTE_RED), 0);
    lv_obj_add_event_cb(yes, confirm_clicked, LV_EVENT_CLICKED, (void *)1);
    lv_label_set_text(lv_label_create(yes), LV_SYMBOL_TRASH " Delete");
    lv_obj_center(lv_obj_get_child(yes, 0));
}

/* ---- remote command for tests ------------------------------------------------------ */

static void cmd_sdfiles(const char *args)
{
    if (!s.q || !s.root) {
        tab5_remote_reply("error open the sd_files demo first (launch sd_files)");
        return;
    }
    char buf[300];
    snprintf(buf, sizeof(buf), "%s", args);
    char *argv[3];
    int argc = tab5_remote_split(buf, argv, 3);
    if (argc >= 2 && strcmp(argv[0], "open") == 0) {
        struct stat st;
        bool dir = stat(argv[1], &st) == 0 && S_ISDIR(st.st_mode);
        post(dir ? JOB_LIST : JOB_OPEN, argv[1], 0);
        tab5_remote_reply("%s %s", dir ? "listing" : "opening", argv[1]);
    } else if (argc >= 2 && strcmp(argv[0], "log") == 0) {
        post(JOB_LOG, NULL, strcmp(argv[1], "on") == 0);
        tab5_remote_reply("log %s", argv[1]);
    } else if (argc >= 1 && strcmp(argv[0], "close") == 0) {
        tab5_lock(-1);
        viewer_close();
        tab5_unlock();
        tab5_remote_reply("viewer closed");
    } else if (argc >= 1 && strcmp(argv[0], "eject") == 0) {
        post(JOB_SD_EJECT, NULL, 0);
        tab5_remote_reply("eject requested");
    } else if (argc >= 1 && strcmp(argv[0], "status") == 0) {
        tab5_remote_reply("cwd %s", s.cwd);
        tab5_remote_reply("entries %d", s.n_entries);
        tab5_remote_reply("viewing %s", s.viewing[0] ? s.viewing : "-");
        tab5_remote_reply("logging %d lines %d path %s", s.logging, s.log_lines, s.logging ? s.log_path : "-");
        tab5_remote_reply("sd_mounted %d users %d", tab5_storage_sd_mounted(), tab5_storage_sd_users());
    } else {
        tab5_remote_reply("error usage: sdfiles open PATH | close | log on|off | eject | status");
    }
}

/* ---- start / stop ------------------------------------------------------------------ */

static lv_obj_t *small_button(lv_obj_t *parent, const char *text, lv_event_cb_t cb, void *ud, int w)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, w, 70);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    return b;
}

static void sd_files_start(lv_obj_t *screen)
{
    memset(&s, 0, sizeof(s));
    s.entries = heap_caps_calloc(MAX_ENTRIES, sizeof(entry_t), MALLOC_CAP_SPIRAM);
    s.q = xQueueCreate(8, sizeof(job_t));
    s.done = xSemaphoreCreateBinary();

    lv_obj_update_layout(screen);
    int H = lv_obj_get_height(screen);
    s.root = screen;

    /* row 1: which storage, free space, eject */
    s.btn_sd = small_button(screen, LV_SYMBOL_SD_CARD " SD card", storage_clicked, (void *)1, 210);
    lv_obj_align(s.btn_sd, LV_ALIGN_TOP_LEFT, 10, 10);
    s.btn_int = small_button(screen, LV_SYMBOL_DRIVE " Internal", storage_clicked, NULL, 210);
    lv_obj_align(s.btn_int, LV_ALIGN_TOP_LEFT, 230, 10);
    s.eject_btn = small_button(screen, "", eject_clicked, NULL, 250);
    s.eject_lbl = lv_obj_get_child(s.eject_btn, 0);
    lv_obj_align(s.eject_btn, LV_ALIGN_TOP_RIGHT, -10, 10);
    lv_obj_set_style_bg_color(s.eject_btn, lv_palette_main(LV_PALETTE_ORANGE), 0);
    for (int i = 0; i < 2; i++) {
        lv_obj_t *b = i ? s.btn_int : s.btn_sd;
        lv_obj_set_style_bg_color(b, lv_palette_darken(LV_PALETTE_GREY, 3), 0);
        lv_obj_set_style_bg_color(b, lv_palette_main(LV_PALETTE_BLUE), LV_STATE_CHECKED);
    }

    s.space_lbl = lv_label_create(screen);
    lv_label_set_text(s.space_lbl, "Looking for an SD card...");
    lv_obj_align(s.space_lbl, LV_ALIGN_TOP_LEFT, 14, 92);
    s.space_bar = lv_bar_create(screen);
    lv_obj_set_size(s.space_bar, 692, 12);
    lv_bar_set_range(s.space_bar, 0, 1000);
    lv_obj_align(s.space_bar, LV_ALIGN_TOP_LEFT, 14, 128);

    /* row 2: up + path */
    lv_obj_t *up = small_button(screen, LV_SYMBOL_UP " Up", up_clicked, NULL, 130);
    lv_obj_align(up, LV_ALIGN_TOP_LEFT, 10, 152);
    s.path_lbl = lv_label_create(screen);
    lv_label_set_long_mode(s.path_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s.path_lbl, 550);
    lv_label_set_text(s.path_lbl, "");
    lv_obj_align(s.path_lbl, LV_ALIGN_TOP_LEFT, 156, 172);

    /* the logger panel at the bottom */
    const int log_h = 250;
    lv_obj_t *lp = lv_obj_create(screen);
    lv_obj_set_size(lp, 700, log_h);
    lv_obj_align(lp, LV_ALIGN_BOTTOM_MID, 0, -10);
    lv_obj_remove_flag(lp, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *lt = lv_label_create(lp);
    lv_label_set_text(lt, "Log a line every second");
    lv_obj_align(lt, LV_ALIGN_TOP_LEFT, 0, 4);
    s.log_sw = lv_switch_create(lp);
    lv_obj_set_size(s.log_sw, 100, 50);
    lv_obj_align(s.log_sw, LV_ALIGN_TOP_RIGHT, 0, 0);
    lv_obj_add_event_cb(s.log_sw, log_changed, LV_EVENT_VALUE_CHANGED, NULL);
    s.log_lbl = lv_label_create(lp);
    lv_obj_set_width(s.log_lbl, 660);
    lv_label_set_long_mode(s.log_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(s.log_lbl, lv_color_hex(0x69f0ae), 0);
    lv_obj_align(s.log_lbl, LV_ALIGN_TOP_LEFT, 0, 56);
    lv_obj_t *help = lv_label_create(lp);
    lv_obj_set_width(help, 660);
    lv_label_set_long_mode(help, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(help, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(help, lv_color_hex(0xb0bec5), 0);
    lv_label_set_text(help, "Each line is opened, written and closed, so the file is complete after every "
                            "second. To remove the card: switch logging off, press Eject, wait for \"safe to "
                            "remove\". Pulling it out mid-write can lose the file.");
    lv_obj_align(help, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    show_log_status(NULL);

    /* the file list fills the middle */
    s.list = lv_list_create(screen);
    int top = 232;
    lv_obj_set_size(s.list, 700, H - top - log_h - 30);
    lv_obj_align(s.list, LV_ALIGN_TOP_MID, 0, top);
    lv_list_add_text(s.list, "Loading...");

    /* the viewer covers everything when a file is open */
    s.viewer = lv_obj_create(screen);
    lv_obj_set_size(s.viewer, lv_pct(100), lv_pct(100));
    lv_obj_set_style_radius(s.viewer, 0, 0);
    lv_obj_set_style_border_width(s.viewer, 0, 0);
    lv_obj_set_style_pad_all(s.viewer, 0, 0);
    lv_obj_remove_flag(s.viewer, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s.viewer, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *cb = small_button(s.viewer, LV_SYMBOL_CLOSE " Close", close_clicked, NULL, 200);
    lv_obj_align(cb, LV_ALIGN_TOP_LEFT, 10, 10);
    s.view_del = small_button(s.viewer, LV_SYMBOL_TRASH " Delete", delete_clicked, NULL, 200);
    lv_obj_set_style_bg_color(s.view_del, lv_palette_main(LV_PALETTE_RED), 0);
    lv_obj_align(s.view_del, LV_ALIGN_TOP_RIGHT, -10, 10);
    s.view_title = lv_label_create(s.viewer);
    lv_label_set_long_mode(s.view_title, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s.view_title, 680);
    lv_obj_align(s.view_title, LV_ALIGN_TOP_LEFT, 20, 92);
    lv_obj_t *area = lv_obj_create(s.viewer);
    s.view_w = 700;
    s.view_h = H - 140;
    lv_obj_set_size(area, s.view_w, s.view_h);
    lv_obj_align(area, LV_ALIGN_TOP_MID, 0, 132);
    lv_obj_set_style_pad_all(area, 0, 0);
    lv_obj_set_style_border_width(area, 0, 0);
    lv_obj_set_style_bg_opa(area, LV_OPA_TRANSP, 0);
    s.view_body = lv_label_create(area);
    lv_obj_set_width(s.view_body, s.view_w - 20);
    lv_label_set_long_mode(s.view_body, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(s.view_body, &lv_font_montserrat_20, 0);
    lv_obj_set_pos(s.view_body, 10, 0);
    s.view_img = lv_image_create(area);
    lv_obj_align(s.view_img, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_add_flag(s.view_img, LV_OBJ_FLAG_HIDDEN);

    /* internal-RAM stack: a task whose stack is in PSRAM must not write to the
     * internal flash (/storage), the cache is off while flash is written */
    xTaskCreatePinnedToCore(worker, "sd_files", 6144, NULL, 2, NULL, 0);
}

static void sd_files_stop(void)
{
    job_t j = { .type = JOB_QUIT };
    xQueueSend(s.q, &j, portMAX_DELAY);
    xSemaphoreTake(s.done, portMAX_DELAY);      /* worker finished, card released */
    tab5_lock(-1);
    viewer_free_image();
    s.root = NULL;
    tab5_unlock();
    vQueueDelete(s.q);
    vSemaphoreDelete(s.done);
    s.q = NULL;
    heap_caps_free(s.entries);
    s.entries = NULL;
}

__attribute__((constructor)) static void sd_files_register_remote(void)
{
    tab5_remote_add_command("sdfiles", "open PATH | close | log on|off | eject | status (sd_files demo)", cmd_sdfiles);
}

TAB5_DEMO(sd_files,
          .title = "Files",
          .description = "Browse the SD card and internal storage, view text and pictures.",
          .icon = LV_SYMBOL_SD_CARD,
          .order = 500,
          .group = "Board and files",
          .start = sd_files_start,
          .stop = sd_files_stop);
