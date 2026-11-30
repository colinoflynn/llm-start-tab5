/*
 * tab5_camera live preview: camera frame -> PPA (rotate + scale + mirror, one
 * hardware pass) -> one of two PSRAM buffers -> overlay callback -> shown by
 * an lv_canvas (LVGL copies it to the screen with the rest of the UI, so
 * widgets on top and the tour's Back bar just work).
 */
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_cache.h"
#include "driver/ppa.h"
#include "tab5.h"
#include "tab5_camera.h"
#include "cam_internal.h"

static const char *TAG = "tab5_camera";

typedef struct preview {
    struct preview *next;
    lv_obj_t *obj;
    int w, h;
    uint16_t *buf[2];
    size_t cap;
    int front;
    tab5_cam_preview_config_t cfg;
    ppa_client_handle_t ppa;
    TaskHandle_t task;
    SemaphoreHandle_t done;
    volatile bool stop, orphan, paused;
    /* geometry (valid for gw x gh frames and grot/gmx/gmy) */
    int gw, gh, grot;
    bool gmx, gmy, gvalid;
    float s;
    int cx, cy, cw, ch;   /* crop in rotated-frame coords */
    int ix, iy, iw, ih;   /* same crop in sensor coords (PPA input block) */
    int ox, oy, ow, oh;   /* output block in the view */
    /* stats */
    int64_t fps_t0;
    int fps_n;
    float fps;
} preview_t;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static preview_t *s_list;

float cam_preview_best_fps(void)
{
    float best = 0;
    taskENTER_CRITICAL(&s_mux);
    for (preview_t *p = s_list; p; p = p->next) {
        if (p->fps > best) {
            best = p->fps;
        }
    }
    taskEXIT_CRITICAL(&s_mux);
    return best;
}

static preview_t *find(lv_obj_t *obj, bool unlink)
{
    taskENTER_CRITICAL(&s_mux);
    preview_t **pp = &s_list, *p = NULL;
    while (*pp) {
        if ((*pp)->obj == obj && obj) {
            p = *pp;
            if (unlink) {
                *pp = p->next;
            }
            break;
        }
        pp = &(*pp)->next;
    }
    taskEXIT_CRITICAL(&s_mux);
    return p;
}

static void unlink_p(preview_t *p)
{
    taskENTER_CRITICAL(&s_mux);
    for (preview_t **pp = &s_list; *pp; pp = &(*pp)->next) {
        if (*pp == p) {
            *pp = p->next;
            break;
        }
    }
    taskEXIT_CRITICAL(&s_mux);
}

static void compute_geometry(preview_t *p, int fw, int fh)
{
    int rot;
    bool mx, my;
    tab5_camera_get_orientation(&rot, &mx, &my);
    bool swap = rot == 90 || rot == 270;
    int RW = swap ? fh : fw, RH = swap ? fw : fh;
    float sx = (float)p->w / RW, sy = (float)p->h / RH;
    float s;
    if (p->cfg.fill) {
        s = ceilf((sx > sy ? sx : sy) * 16.f) / 16.f;
    } else {
        s = floorf((sx < sy ? sx : sy) * 16.f) / 16.f;
    }
    if (s < 1.f / 16) {
        s = 1.f / 16;
    }
    int cw = RW, ch = RH;
    if (p->cfg.fill) {
        cw = (int)(p->w / s);
        ch = (int)(p->h / s);
        if (cw > RW) {
            cw = RW;
        }
        if (ch > RH) {
            ch = RH;
        }
    }
    cw &= ~1;
    ch &= ~1;
    int cx = ((RW - cw) / 2) & ~1, cy = ((RH - ch) / 2) & ~1;
    /* crop back into sensor coordinates: rotate the corners back */
    int irot = (360 - rot) % 360, ax, ay, bx, by;
    cam_rot_point(cx, cy, RW, RH, irot, &ax, &ay);
    cam_rot_point(cx + cw - 1, cy + ch - 1, RW, RH, irot, &bx, &by);
    p->ix = ax < bx ? ax : bx;
    p->iy = ay < by ? ay : by;
    p->iw = swap ? ch : cw;
    p->ih = swap ? cw : ch;
    int sfx = (int)s, sfr = (int)(s * 16) & 15;
    p->ow = sfx * cw + sfr * cw / 16;
    p->oh = sfx * ch + sfr * ch / 16;
    if (p->ow > p->w) {
        p->ow = p->w;
    }
    if (p->oh > p->h) {
        p->oh = p->h;
    }
    p->ox = (p->w - p->ow) / 2;
    p->oy = (p->h - p->oh) / 2;
    p->s = s;
    p->cx = cx;
    p->cy = cy;
    p->cw = cw;
    p->ch = ch;
    p->gw = fw;
    p->gh = fh;
    p->grot = rot;
    p->gmx = mx;
    p->gmy = my;
    p->gvalid = true;
    /* black bars around a "fit" picture */
    for (int i = 0; i < 2; i++) {
        memset(p->buf[i], 0, p->cap);
        esp_cache_msync(p->buf[i], p->cap, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    }
    ESP_LOGI(TAG, "preview %dx%d: frame %dx%d rot %d mirror %d/%d scale %.3f -> %dx%d at %d,%d",
             p->w, p->h, fw, fh, rot, mx, my, s, p->ow, p->oh, p->ox, p->oy);
}

static void preview_task(void *arg)
{
    preview_t *p = arg;
    tab5_cam_frame_t f = { 0 };
    int64_t last_show = 0;
    p->fps_t0 = esp_timer_get_time();
    while (!p->stop) {
        if (p->paused) {
            vTaskDelay(pdMS_TO_TICKS(30));
            continue;
        }
        esp_err_t e = tab5_camera_get_frame(&f, f.seq, 200);
        if (e == ESP_ERR_INVALID_STATE) {
            f.seq = 0;
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        if (e != ESP_OK) {
            continue;
        }
        int rot;
        bool mx, my;
        tab5_camera_get_orientation(&rot, &mx, &my);
        if (!p->gvalid || p->gw != f.width || p->gh != f.height || p->grot != rot || p->gmx != mx || p->gmy != my) {
            compute_geometry(p, f.width, f.height);
        }
        uint16_t *back = p->buf[p->front ^ 1];
        e = cam_ppa_block(p->ppa, f.pixels, f.width, f.height, p->ix, p->iy, p->iw, p->ih,
                          back, p->cap, p->w, p->h, p->ox, p->oy, p->s, p->grot, p->gmx, p->gmy);
        if (e != ESP_OK) {
            tab5_camera_release_frame(&f);
            ESP_LOGE(TAG, "preview PPA failed: %s", esp_err_to_name(e));
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        taskENTER_CRITICAL(&s_mux);
        tab5_cam_overlay_fn ov = p->cfg.overlay;
        void *user = p->cfg.user;
        taskEXIT_CRITICAL(&s_mux);
        if (ov) {
            ov(back, p->w, p->h, p->w, &f, user);
        }
        tab5_camera_release_frame(&f);
        if (p->stop) {
            break;
        }
        tab5_lock(-1);
        if (p->orphan) {
            tab5_unlock();
            break;
        }
        lv_canvas_set_buffer(p->obj, back, p->w, p->h, LV_COLOR_FORMAT_RGB565);
        lv_obj_invalidate(p->obj);
        tab5_unlock();
        p->front ^= 1;

        int64_t now = esp_timer_get_time();
        p->fps_n++;
        if (now - p->fps_t0 >= 2000000) {
            p->fps = p->fps_n * 1e6f / (float)(now - p->fps_t0);
            p->fps_t0 = now;
            p->fps_n = 0;
        }
        if (p->cfg.max_fps > 0) {
            int64_t period = 1000000 / p->cfg.max_fps;
            int64_t wait = last_show + period - now;
            if (wait > 1000) {
                vTaskDelay(pdMS_TO_TICKS(wait / 1000));
            }
        }
        last_show = esp_timer_get_time();
    }
    if (p->orphan) {
        /* the LVGL object was deleted without tab5_camera_preview_delete(): clean up here */
        unlink_p(p);
        ppa_unregister_client(p->ppa);
        free(p->buf[0]);
        free(p->buf[1]);
        vSemaphoreDelete(p->done);
        free(p);
        vTaskSuspend(NULL);   /* misuse path: its PSRAM stack (6 KB) stays allocated */
    }
    xSemaphoreGive(p->done);
    vTaskSuspend(NULL);   /* PSRAM stack: tab5_camera_preview_delete() deletes it with vTaskDeleteWithCaps() */
}

static void on_delete(lv_event_t *e)
{
    preview_t *p = lv_event_get_user_data(e);
    p->orphan = true;      /* lock held here: the task sees it before touching the object */
    p->obj = NULL;
    ESP_LOGW(TAG, "preview object deleted without tab5_camera_preview_delete(); cleaning up");
}

lv_obj_t *tab5_camera_preview_create(lv_obj_t *parent, int w, int h, const tab5_cam_preview_config_t *cfg)
{
    if (w < 16 || h < 16 || w > TAB5_SCREEN_W * 2 || h > TAB5_SCREEN_H * 2) {
        return NULL;
    }
    w &= ~1;
    preview_t *p = calloc(1, sizeof(*p));
    if (!p) {
        return NULL;
    }
    if (cfg) {
        p->cfg = *cfg;
    }
    p->w = w;
    p->h = h;
    p->cap = cam_align_up((size_t)w * h * 2);
    p->buf[0] = tab5_camera_alloc(p->cap);
    p->buf[1] = tab5_camera_alloc(p->cap);
    p->done = xSemaphoreCreateBinary();
    ppa_client_config_t pc = { .oper_type = PPA_OPERATION_SRM, .max_pending_trans_num = 1 };
    if (!p->buf[0] || !p->buf[1] || !p->done || ppa_register_client(&pc, &p->ppa) != ESP_OK) {
        ESP_LOGE(TAG, "preview: out of memory");
        goto fail;
    }
    tab5_lock(-1);
    p->obj = lv_canvas_create(parent);
    lv_canvas_set_buffer(p->obj, p->buf[0], w, h, LV_COLOR_FORMAT_RGB565);
    lv_obj_set_size(p->obj, w, h);
    lv_obj_add_event_cb(p->obj, on_delete, LV_EVENT_DELETE, p);
    tab5_unlock();
    taskENTER_CRITICAL(&s_mux);
    p->next = s_list;
    s_list = p;
    taskEXIT_CRITICAL(&s_mux);
    /* stack in PSRAM (internal RAM is scarce): overlay callbacks must not write to flash */
    if (xTaskCreatePinnedToCoreWithCaps(preview_task, "tab5_cam_pv", 6144, p, 4, &p->task, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
        unlink_p(p);
        tab5_lock(-1);
        lv_obj_remove_event_cb_with_user_data(p->obj, on_delete, p);
        lv_obj_delete(p->obj);
        tab5_unlock();
        goto fail;
    }
    return p->obj;
fail:
    if (p->ppa) {
        ppa_unregister_client(p->ppa);
    }
    free(p->buf[0]);
    free(p->buf[1]);
    if (p->done) {
        vSemaphoreDelete(p->done);
    }
    free(p);
    return NULL;
}

void tab5_camera_preview_delete(lv_obj_t *obj)
{
    preview_t *p = find(obj, true);
    if (!p) {
        return;
    }
    p->stop = true;
    xSemaphoreTake(p->done, portMAX_DELAY);
    vTaskDeleteWithCaps(p->task);
    tab5_lock(-1);
    if (!p->orphan && p->obj) {
        lv_obj_remove_event_cb_with_user_data(p->obj, on_delete, p);
        lv_obj_add_flag(p->obj, LV_OBJ_FLAG_HIDDEN);   /* never draw it again: buffers go away */
    }
    tab5_unlock();
    ppa_unregister_client(p->ppa);
    free(p->buf[0]);
    free(p->buf[1]);
    vSemaphoreDelete(p->done);
    free(p);
}

void tab5_camera_preview_pause(lv_obj_t *obj, bool pause)
{
    preview_t *p = find(obj, false);
    if (p) {
        p->paused = pause;
    }
}

void tab5_camera_preview_set_overlay(lv_obj_t *obj, tab5_cam_overlay_fn fn, void *user)
{
    preview_t *p = find(obj, false);
    if (p) {
        taskENTER_CRITICAL(&s_mux);
        p->cfg.overlay = fn;
        p->cfg.user = user;
        taskEXIT_CRITICAL(&s_mux);
    }
}

float tab5_camera_preview_fps(lv_obj_t *obj)
{
    preview_t *p = find(obj, false);
    return p ? p->fps : 0;
}

bool tab5_camera_preview_frame_to_view(lv_obj_t *obj, int fx, int fy, int *vx, int *vy)
{
    preview_t *p = find(obj, false);
    if (!p || !p->gvalid) {
        return false;
    }
    int rx, ry;
    cam_rot_point(fx, fy, p->gw, p->gh, p->grot, &rx, &ry);
    int x = (int)((rx - p->cx) * p->s), y = (int)((ry - p->cy) * p->s);
    if (p->gmx) {
        x = p->ow - 1 - x;
    }
    if (p->gmy) {
        y = p->oh - 1 - y;
    }
    *vx = p->ox + x;
    *vy = p->oy + y;
    return x >= 0 && y >= 0 && x < p->ow && y < p->oh;
}

bool tab5_camera_preview_view_to_frame(lv_obj_t *obj, int vx, int vy, int *fx, int *fy)
{
    preview_t *p = find(obj, false);
    if (!p || !p->gvalid) {
        return false;
    }
    int x = vx - p->ox, y = vy - p->oy;
    bool inside = x >= 0 && y >= 0 && x < p->ow && y < p->oh;
    if (p->gmx) {
        x = p->ow - 1 - x;
    }
    if (p->gmy) {
        y = p->oh - 1 - y;
    }
    int rx = p->cx + (int)(x / p->s), ry = p->cy + (int)(y / p->s);
    bool swap = p->grot == 90 || p->grot == 270;
    int RW = swap ? p->gh : p->gw, RH = swap ? p->gw : p->gh;
    if (rx < 0) {
        rx = 0;
    }
    if (ry < 0) {
        ry = 0;
    }
    if (rx >= RW) {
        rx = RW - 1;
    }
    if (ry >= RH) {
        ry = RH - 1;
    }
    cam_rot_point(rx, ry, RW, RH, (360 - p->grot) % 360, fx, fy);
    return inside;
}
