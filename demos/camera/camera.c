/*
 * Camera demo: live picture, take photos, look at them, try live effects.
 *
 * What it shows:
 *   - the live camera picture (common/tab5_camera does the hard parts: the
 *     hardware scaler turns and scales every frame into the screen area);
 *   - a shutter button: the frame is JPEG-encoded by the chip's hardware
 *     encoder and saved (microSD card if there is one, else internal flash);
 *   - a gallery of the last photos;
 *   - three live effects computed pixel by pixel on every frame (mirror, grey,
 *     edge detection) through the preview's overlay hook;
 *   - a resolution switch (1280x720, 1600x1200, 1600x900).
 *
 * Slow work (saving, switching resolution, opening a photo) runs in a worker
 * task; LVGL callbacks only send it a message.
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <dirent.h>
#include <stdarg.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "tab5.h"
#include "tab5_camera.h"
#include "src/misc/cache/instance/lv_image_cache.h"   /* lv_image_cache_drop() */

/* Storage: common/tab5_storage saves to /sdcard or /storage. If you build this
 * demo without it, set CAMERA_HAVE_STORAGE to 0: photos are then only kept in
 * memory (the gallery still works, they are lost when you leave the demo). */
#ifndef CAMERA_HAVE_STORAGE
#define CAMERA_HAVE_STORAGE 1
#endif
#if CAMERA_HAVE_STORAGE
#include "tab5_storage.h"
#endif

static const char *TAG = "camera";

#define BAR_H      240          /* controls under the picture */
#define N_SHOTS    6            /* photos kept for the gallery */
#define THUMB_W    180
#define THUMB_H    320          /* portrait thumbnails (9:16 like an upright 1280x720 frame) */
#define JPEG_Q     90

typedef enum { FX_NONE, FX_MIRROR, FX_GREY, FX_EDGES, FX_COUNT } effect_t;
static const char *k_fx_names[FX_COUNT] = { "No effect", "Mirror", "Grey", "Edges" };
static const char *k_mode_names[] = { "1280x720", "1600x1200", "1600x900" };

typedef enum { MSG_SHOT, MSG_MODE, MSG_VIEW, MSG_QUIT } msg_type_t;
typedef struct {
    msg_type_t type;
    int arg;
} msg_t;

typedef struct {
    uint8_t *jpg;               /* the photo (PSRAM) */
    size_t len;
    uint16_t *thumb;            /* THUMB_W x THUMB_H RGB565 for the gallery */
    lv_image_dsc_t dsc;
    char path[64];              /* where it was saved, "" = memory only */
} shot_t;

static struct {
    lv_obj_t *screen, *pv, *status, *info, *shutter, *gallery_btn, *gallery_img, *fx_btn, *fx_label;
    lv_obj_t *mode_btn, *mode_label, *flash, *gallery, *viewer, *viewer_img;
    lv_timer_t *timer;
    QueueHandle_t q;
    TaskHandle_t task;
    SemaphoreHandle_t done;
    bool cam;
    bool cam_failed;            /* the camera did not start: keep saying so */
    int mode;
    volatile effect_t fx;
    shot_t shots[N_SHOTS];       /* [0] = newest */
    int nshots;
    int next_num;
    const char *dir;             /* "/sdcard/camera" or "/storage/camera", NULL = no storage */
    bool sd;
    char msg[96];
    int64_t msg_until;
    int flash_ticks;
    uint16_t *view_px;           /* big view of a photo */
    lv_image_dsc_t view_dsc;
} s;

/* ---- live effects (preview task, every frame) ------------------------------------- */

static void fx_overlay(uint16_t *px, int w, int h, int stride, const tab5_cam_frame_t *src, void *user)
{
    switch (s.fx) {
    case FX_MIRROR:
        for (int y = 0; y < h; y++) {
            uint16_t *r = px + (size_t)y * stride;
            for (int a = 0, b = w - 1; a < b; a++, b--) {
                uint16_t t = r[a];
                r[a] = r[b];
                r[b] = t;
            }
        }
        break;
    case FX_GREY:
        for (int y = 0; y < h; y++) {
            uint16_t *r = px + (size_t)y * stride;
            for (int x = 0; x < w; x++) {
                uint16_t p = r[x];
                uint32_t g = (((p >> 8) & 0xF8) * 77 + ((p >> 3) & 0xFC) * 150 + ((p << 3) & 0xF8) * 29) >> 8;
                r[x] = (uint16_t)(((g & 0xF8) << 8) | ((g & 0xFC) << 3) | (g >> 3));
            }
        }
        break;
    case FX_EDGES: {
        /* Sobel filter on the green channel, three rows kept in a small ring */
        static uint8_t rows[3][TAB5_SCREEN_W * 2];
        if (w > (int)sizeof(rows[0])) {
            break;
        }
        for (int y = 0; y < h; y++) {
            uint8_t *dst = rows[y % 3];
            const uint16_t *r = px + (size_t)y * stride;
            for (int x = 0; x < w; x++) {
                dst[x] = (r[x] >> 5) & 0x3F;
            }
            if (y < 2) {
                continue;
            }
            const uint8_t *a = rows[(y - 2) % 3], *b = rows[(y - 1) % 3], *c = dst;
            uint16_t *out = px + (size_t)(y - 1) * stride;
            out[0] = out[w - 1] = 0;
            for (int x = 1; x < w - 1; x++) {
                int gx = (a[x + 1] + 2 * b[x + 1] + c[x + 1]) - (a[x - 1] + 2 * b[x - 1] + c[x - 1]);
                int gy = (c[x - 1] + 2 * c[x] + c[x + 1]) - (a[x - 1] + 2 * a[x] + a[x + 1]);
                int m = (gx < 0 ? -gx : gx) + (gy < 0 ? -gy : gy);
                m = m * 2;
                if (m > 63) {
                    m = 63;
                }
                out[x] = (uint16_t)(((m >> 1) << 11) | (m << 5) | (m >> 1));   /* white on black */
            }
        }
        memset(px, 0, (size_t)w * 2);
        memset(px + (size_t)(h - 1) * stride, 0, (size_t)w * 2);
        break;
    }
    default:
        break;
    }
}

/* ---- small helpers -------------------------------------------------------------- */

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    tab5_lock(-1);
    vsnprintf(s.msg, sizeof(s.msg), fmt, ap);
    s.msg_until = esp_timer_get_time() + 4000000;
    tab5_unlock();
    va_end(ap);
}

static void send(msg_type_t t, int arg)
{
    msg_t m = { t, arg };
    xQueueSend(s.q, &m, 0);
}

static void free_shot(shot_t *sh)
{
    free(sh->jpg);
    free(sh->thumb);
    memset(sh, 0, sizeof(*sh));
}

/* ---- worker task ------------------------------------------------------------------ */

static void find_storage(void)
{
#if CAMERA_HAVE_STORAGE
    s.sd = tab5_storage_sd_mount() == ESP_OK;
    const char *base = tab5_storage_best_path();
    if (base) {
        static char dir[32];
        snprintf(dir, sizeof(dir), "%s/camera", base);
        char probe[48];
        snprintf(probe, sizeof(probe), "%s/x", dir);
        tab5_storage_mkdirs(probe, true);
        s.dir = dir;
        /* continue numbering after the highest IMG_nnnn.JPG already there */
        DIR *d = opendir(dir);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d))) {
                int n;
                if (sscanf(e->d_name, "IMG_%d", &n) == 1 && n >= s.next_num) {
                    s.next_num = n + 1;
                }
            }
            closedir(d);
        }
    }
#endif
    if (s.next_num == 0) {
        s.next_num = 1;
    }
    ESP_LOGI(TAG, "photos go to %s", s.dir ? s.dir : "memory only (no storage)");
}

static void take_photo(void)
{
    tab5_cam_frame_t f = { 0 };
    if (tab5_camera_get_frame(&f, 0, 1000) != ESP_OK) {
        say("No camera picture");
        return;
    }
    int64_t t0 = esp_timer_get_time();
    shot_t sh = { 0 };
    esp_err_t e = tab5_camera_jpeg_encode(&f, JPEG_Q, true, &sh.jpg, &sh.len);
    int enc_ms = (int)((esp_timer_get_time() - t0) / 1000);
    /* thumbnail: same turn as the preview, scaled down by the hardware */
    int rot;
    tab5_camera_get_orientation(&rot, NULL, NULL);
    sh.thumb = tab5_camera_alloc(THUMB_W * THUMB_H * 2);
    if (sh.thumb) {
        bool swap = rot == 90 || rot == 270;
        int tw = swap ? THUMB_W : THUMB_H, th = swap ? THUMB_H : THUMB_W;   /* landscape thumb if no turn */
        tab5_camera_ppa(f.pixels, f.width, f.height, sh.thumb, tw, th, rot, false, false);
        sh.dsc = (lv_image_dsc_t) {
            .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565, .w = tw, .h = th, .stride = tw * 2 },
            .data = (const uint8_t *)sh.thumb, .data_size = tw * th * 2,
        };
    }
    bool injected = f.injected;
    tab5_camera_release_frame(&f);
    if (e != ESP_OK) {
        free_shot(&sh);
        say("JPEG encode failed");
        return;
    }
    int num = s.next_num++;
    if (s.dir) {
        snprintf(sh.path, sizeof(sh.path), "%s/IMG_%04d.JPG", s.dir, num);
        FILE *fp = fopen(sh.path, "wb");
        int64_t tw = esp_timer_get_time();
        size_t wr = fp ? fwrite(sh.jpg, 1, sh.len, fp) : 0;
        if (fp) {
            fclose(fp);
        }
        ESP_LOGI(TAG, "file write %d ms", (int)((esp_timer_get_time() - tw) / 1000));
        if (wr != sh.len) {
            ESP_LOGW(TAG, "saving %s failed", sh.path);
            sh.path[0] = 0;
        }
    }
    ESP_LOGI(TAG, "photo %d: %u bytes, encode %d ms, %s%s", num, (unsigned)sh.len, enc_ms,
             sh.path[0] ? sh.path : "memory only", injected ? " (test picture)" : "");
    tab5_lock(-1);
    free_shot(&s.shots[N_SHOTS - 1]);
    memmove(&s.shots[1], &s.shots[0], sizeof(shot_t) * (N_SHOTS - 1));
    s.shots[0] = sh;
    if (s.nshots < N_SHOTS) {
        s.nshots++;
    }
    if (sh.thumb) {
        lv_image_cache_drop(NULL);
        lv_image_set_src(s.gallery_img, &s.shots[0].dsc);
        lv_image_set_scale(s.gallery_img, 256 * 150 / (sh.dsc.header.h > sh.dsc.header.w ? sh.dsc.header.h : sh.dsc.header.w));
    }
    s.flash_ticks = 3;
    lv_obj_remove_flag(s.flash, LV_OBJ_FLAG_HIDDEN);
    tab5_unlock();
    if (sh.path[0]) {
        say("Saved %s (%u KB)", sh.path, (unsigned)(sh.len / 1024));
    } else {
        say("No storage: photo kept in memory only (%u KB)", (unsigned)(sh.len / 1024));
    }
}

static void switch_mode(int mode)
{
    tab5_cam_mode_t m = (tab5_cam_mode_t)mode;
    if (s.cam) {
        tab5_camera_stop();
        s.cam = false;
    }
    tab5_camera_config_t c = TAB5_CAMERA_CONFIG_DEFAULT();
    c.mode = m;
    esp_err_t e = tab5_camera_start(&c);
    if (e != ESP_OK) {
        say("Mode %s failed, back to 1280x720", k_mode_names[mode]);
        c.mode = TAB5_CAM_MODE_1280x720;
        mode = 0;
        e = tab5_camera_start(&c);
    }
    s.cam = e == ESP_OK;
    s.cam_failed = !s.cam;
    tab5_camera_status_t st;
    tab5_camera_get_status(&st);
    if (st.users > 1) {
        say("Camera is shared: stays at %dx%d", st.width, st.height);
    }
    s.mode = mode;
    tab5_lock(-1);
    lv_label_set_text(s.mode_label, k_mode_names[mode]);
    tab5_unlock();
}

static void open_viewer(int i)
{
    if (i < 0 || i >= s.nshots) {
        return;
    }
    uint16_t *px;
    int w, h;
    if (tab5_camera_jpeg_decode(s.shots[i].jpg, s.shots[i].len, &px, &w, &h) != ESP_OK) {
        say("Could not open the photo");
        return;
    }
    int vw = 720, vh = lv_obj_get_height(s.screen) - 120;
    /* fit, keep aspect */
    if ((long)w * vh > (long)h * vw) {
        vh = (int)((long)h * vw / w);
    } else {
        vw = (int)((long)w * vh / h);
    }
    vw &= ~1;
    uint16_t *v = tab5_camera_alloc((size_t)vw * vh * 2);
    if (!v || tab5_camera_ppa(px, w, h, v, vw, vh, 0, false, false) != ESP_OK) {
        free(px);
        free(v);
        say("Out of memory");
        return;
    }
    free(px);
    tab5_lock(-1);
    free(s.view_px);
    s.view_px = v;
    s.view_dsc = (lv_image_dsc_t) {
        .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565, .w = vw, .h = vh, .stride = vw * 2 },
        .data = (const uint8_t *)v, .data_size = (size_t)vw * vh * 2,
    };
    lv_image_cache_drop(NULL);
    lv_image_set_src(s.viewer_img, &s.view_dsc);
    lv_obj_remove_flag(s.viewer, LV_OBJ_FLAG_HIDDEN);
    tab5_unlock();
    if (s.shots[i].path[0]) {
        say("%s", s.shots[i].path);
    }
}

static void worker(void *arg)
{
    find_storage();
    switch_mode(0);
    if (!s.cam) {
        say("Camera not found");
    }
    msg_t m;
    while (xQueueReceive(s.q, &m, portMAX_DELAY) == pdTRUE && m.type != MSG_QUIT) {
        if (m.type == MSG_SHOT && s.cam) {
            take_photo();
        } else if (m.type == MSG_MODE) {
            switch_mode(m.arg);
        } else if (m.type == MSG_VIEW) {
            open_viewer(m.arg);
        }
    }
    xSemaphoreGive(s.done);
    vTaskDelete(NULL);
}

/* ---- UI ----------------------------------------------------------------------------- */

static void on_shutter(lv_event_t *e)
{
    snprintf(s.msg, sizeof(s.msg), "Taking photo...");
    s.msg_until = esp_timer_get_time() + 10000000;
    send(MSG_SHOT, 0);
}

static void on_fx(lv_event_t *e)
{
    s.fx = (effect_t)((s.fx + 1) % FX_COUNT);
    lv_label_set_text(s.fx_label, k_fx_names[s.fx]);
}

static void on_mode(lv_event_t *e)
{
    send(MSG_MODE, (s.mode + 1) % 3);
    lv_label_set_text(s.mode_label, "...");
}

static void on_thumb(lv_event_t *e)
{
    lv_obj_add_flag(s.gallery, LV_OBJ_FLAG_HIDDEN);
    send(MSG_VIEW, (int)(intptr_t)lv_event_get_user_data(e));
}

static void close_overlay(lv_event_t *e)
{
    lv_obj_add_flag((lv_obj_t *)lv_event_get_user_data(e), LV_OBJ_FLAG_HIDDEN);
}

static void on_gallery(lv_event_t *e)
{
    lv_obj_clean(s.gallery);
    lv_obj_t *title = lv_label_create(s.gallery);
    lv_label_set_text_fmt(title, s.nshots ? "Last %d photo(s): tap one to open" : "No photos yet", s.nshots);
    lv_obj_set_width(title, LV_PCT(100));
    lv_obj_t *grid = lv_obj_create(s.gallery);
    lv_obj_remove_style_all(grid);
    lv_obj_set_size(grid, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_gap(grid, 12, 0);
    for (int i = 0; i < s.nshots; i++) {
        if (!s.shots[i].thumb) {
            continue;
        }
        lv_obj_t *im = lv_image_create(grid);
        lv_image_set_src(im, &s.shots[i].dsc);
        lv_obj_add_flag(im, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(im, on_thumb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
    lv_obj_t *close = lv_button_create(s.gallery);
    lv_obj_set_size(close, 300, 90);
    lv_obj_t *cl = lv_label_create(close);
    lv_label_set_text(cl, LV_SYMBOL_CLOSE " Close");
    lv_obj_center(cl);
    lv_obj_add_event_cb(close, close_overlay, LV_EVENT_CLICKED, s.gallery);
    lv_obj_remove_flag(s.gallery, LV_OBJ_FLAG_HIDDEN);
}

static void tick(lv_timer_t *t)
{
    tab5_camera_status_t st;
    tab5_camera_get_status(&st);
    if (s.flash_ticks > 0 && --s.flash_ticks == 0) {
        lv_obj_add_flag(s.flash, LV_OBJ_FLAG_HIDDEN);
    }
    lv_label_set_text_fmt(s.status, "%dx%d  camera %.0f fps  screen %.0f fps%s", st.width, st.height,
                          (double)st.fps, (double)tab5_camera_preview_fps(s.pv),
                          st.injected ? "  TEST PICTURE" : "");
    if (esp_timer_get_time() < s.msg_until) {
        lv_label_set_text(s.info, s.msg);
    } else if (s.cam_failed) {
        lv_label_set_text(s.info, "Camera not found");
    } else {
        lv_label_set_text(s.info, s.dir ? "" : "No storage: photos stay in memory");
    }
}

static lv_obj_t *round_button(lv_obj_t *parent, int size, lv_event_cb_t cb)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, size, size);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    return b;
}

static void camera_start(lv_obj_t *screen)
{
    memset(&s, 0, sizeof(s));
    s.screen = screen;
    lv_obj_update_layout(screen);
    int H = lv_obj_get_height(screen);
    int pv_h = H - BAR_H;
    lv_obj_set_style_bg_color(screen, lv_color_black(), 0);

    tab5_cam_preview_config_t pc = { .overlay = fx_overlay, .fill = true };
    s.pv = tab5_camera_preview_create(screen, TAB5_SCREEN_W, pv_h, &pc);
    if (s.pv) {
        lv_obj_align(s.pv, LV_ALIGN_TOP_MID, 0, 0);
    }

    s.status = lv_label_create(screen);
    lv_obj_set_style_text_font(s.status, &lv_font_montserrat_20, 0);
    lv_obj_set_style_bg_opa(s.status, LV_OPA_50, 0);
    lv_obj_set_style_bg_color(s.status, lv_color_black(), 0);
    lv_obj_set_style_pad_all(s.status, 6, 0);
    lv_obj_align(s.status, LV_ALIGN_TOP_LEFT, 8, 8);
    lv_label_set_text(s.status, "starting camera...");

    s.info = lv_label_create(screen);
    lv_obj_set_width(s.info, 700);
    lv_obj_set_style_text_font(s.info, &lv_font_montserrat_20, 0);
    lv_label_set_long_mode(s.info, LV_LABEL_LONG_DOT);
    lv_obj_align(s.info, LV_ALIGN_TOP_MID, 0, pv_h + 8);
    lv_label_set_text(s.info, "");

    /* white flash when a photo is taken */
    s.flash = lv_obj_create(screen);
    lv_obj_remove_style_all(s.flash);
    lv_obj_set_size(s.flash, TAB5_SCREEN_W, pv_h);
    lv_obj_set_style_bg_color(s.flash, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s.flash, LV_OPA_70, 0);
    lv_obj_add_flag(s.flash, LV_OBJ_FLAG_HIDDEN);

    int by = pv_h + 50 + (BAR_H - 50) / 2;   /* centre line of the button row */
    s.shutter = round_button(screen, 150, on_shutter);
    lv_obj_set_style_bg_color(s.shutter, lv_color_white(), 0);
    lv_obj_set_style_border_color(s.shutter, lv_palette_main(LV_PALETTE_GREY), 0);
    lv_obj_set_style_border_width(s.shutter, 8, 0);
    lv_obj_align(s.shutter, LV_ALIGN_TOP_MID, 0, by - 75);

    s.gallery_btn = lv_button_create(screen);
    lv_obj_set_size(s.gallery_btn, 170, 150);
    lv_obj_align(s.gallery_btn, LV_ALIGN_TOP_LEFT, 20, by - 75);
    lv_obj_add_event_cb(s.gallery_btn, on_gallery, LV_EVENT_CLICKED, NULL);
    lv_obj_set_style_pad_all(s.gallery_btn, 0, 0);
    s.gallery_img = lv_image_create(s.gallery_btn);
    lv_obj_center(s.gallery_img);
    lv_obj_t *gl = lv_label_create(s.gallery_btn);
    lv_label_set_text(gl, LV_SYMBOL_IMAGE " Photos");
    lv_obj_align(gl, LV_ALIGN_BOTTOM_MID, 0, -6);

    s.fx_btn = lv_button_create(screen);
    lv_obj_set_size(s.fx_btn, 170, 70);
    lv_obj_align(s.fx_btn, LV_ALIGN_TOP_RIGHT, -20, by - 75);
    lv_obj_add_event_cb(s.fx_btn, on_fx, LV_EVENT_CLICKED, NULL);
    s.fx_label = lv_label_create(s.fx_btn);
    lv_label_set_text(s.fx_label, k_fx_names[0]);
    lv_obj_center(s.fx_label);

    s.mode_btn = lv_button_create(screen);
    lv_obj_set_size(s.mode_btn, 170, 70);
    lv_obj_align(s.mode_btn, LV_ALIGN_TOP_RIGHT, -20, by + 5);
    lv_obj_add_event_cb(s.mode_btn, on_mode, LV_EVENT_CLICKED, NULL);
    s.mode_label = lv_label_create(s.mode_btn);
    lv_label_set_text(s.mode_label, k_mode_names[0]);
    lv_obj_center(s.mode_label);

    /* gallery and photo viewer: full-screen panels, hidden until used */
    s.gallery = lv_obj_create(screen);
    lv_obj_set_size(s.gallery, TAB5_SCREEN_W, H);
    lv_obj_set_flex_flow(s.gallery, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(s.gallery, 16, 0);
    lv_obj_set_style_radius(s.gallery, 0, 0);
    lv_obj_add_flag(s.gallery, LV_OBJ_FLAG_HIDDEN);

    s.viewer = lv_obj_create(screen);
    lv_obj_set_size(s.viewer, TAB5_SCREEN_W, H);
    lv_obj_set_style_bg_color(s.viewer, lv_color_black(), 0);
    lv_obj_set_style_radius(s.viewer, 0, 0);
    lv_obj_set_style_pad_all(s.viewer, 0, 0);
    lv_obj_add_flag(s.viewer, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s.viewer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s.viewer, close_overlay, LV_EVENT_CLICKED, s.viewer);
    s.viewer_img = lv_image_create(s.viewer);
    lv_obj_align(s.viewer_img, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_t *vl = lv_label_create(s.viewer);
    lv_label_set_text(vl, "Tap to close");
    lv_obj_align(vl, LV_ALIGN_BOTTOM_MID, 0, -30);

    s.q = xQueueCreate(8, sizeof(msg_t));
    s.done = xSemaphoreCreateBinary();
    xTaskCreatePinnedToCore(worker, "camera_demo", 6144, NULL, 3, &s.task, 0);
    s.timer = lv_timer_create(tick, 500, NULL);
}

static void camera_stop(void)
{
    tab5_lock(-1);
    lv_timer_delete(s.timer);
    tab5_unlock();
    send(MSG_QUIT, 0);
    xSemaphoreTake(s.done, portMAX_DELAY);
    vQueueDelete(s.q);
    vSemaphoreDelete(s.done);
    tab5_camera_preview_delete(s.pv);
    if (s.cam) {
        tab5_camera_stop();
    }
    /* the image objects still point at these buffers, but the screen is no
     * longer drawn and is deleted right after this returns */
    for (int i = 0; i < N_SHOTS; i++) {
        free_shot(&s.shots[i]);
    }
    free(s.view_px);
    s.view_px = NULL;
#if CAMERA_HAVE_STORAGE
    if (s.sd) {
        tab5_storage_sd_unmount();
    }
#endif
    tab5_lock(-1);
    lv_image_cache_drop(NULL);
    tab5_unlock();
}

TAB5_DEMO(camera,
          .title = "Camera",
          .description = "Live picture, photos, gallery and live effects.",
          .icon = LV_SYMBOL_IMAGE,
          .order = 100,
          .group = "Camera and AI",
          .start = camera_start,
          .stop = camera_stop);
