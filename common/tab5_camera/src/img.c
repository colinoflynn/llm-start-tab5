/*
 * tab5_camera image helpers: hardware JPEG encode/decode, PPA scale/rotate,
 * greyscale, simple drawing.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_cache.h"
#include "driver/jpeg_encode.h"
#include "driver/jpeg_decode.h"
#include "driver/ppa.h"
#include "tab5_camera.h"
#include "cam_internal.h"

static const char *TAG = "tab5_camera";

static SemaphoreHandle_t s_ppa_mux, s_jpeg_mux, s_grey_mux;
static ppa_client_handle_t s_ppa;
static jpeg_encoder_handle_t s_enc;
static jpeg_decoder_handle_t s_dec;
static uint16_t *s_grey_tmp;
static size_t s_grey_cap;

static void init_mux(void)
{
    static portMUX_TYPE m = portMUX_INITIALIZER_UNLOCKED;
    if (s_ppa_mux) {
        return;
    }
    SemaphoreHandle_t a = xSemaphoreCreateMutex(), b = xSemaphoreCreateMutex(), c = xSemaphoreCreateMutex();
    taskENTER_CRITICAL(&m);
    if (!s_ppa_mux) {
        s_ppa_mux = a;
        s_jpeg_mux = b;
        s_grey_mux = c;
        a = NULL;
    }
    taskEXIT_CRITICAL(&m);
    if (a) {
        vSemaphoreDelete(a);
        vSemaphoreDelete(b);
        vSemaphoreDelete(c);
    }
}

/* ---- PPA ------------------------------------------------------------------------ */

static ppa_srm_rotation_angle_t ppa_angle(int rot)
{
    return rot == 90 ? PPA_SRM_ROTATION_ANGLE_90 : rot == 180 ? PPA_SRM_ROTATION_ANGLE_180 :
           rot == 270 ? PPA_SRM_ROTATION_ANGLE_270 : PPA_SRM_ROTATION_ANGLE_0;
}

esp_err_t cam_ppa_block(void *client,
                        const uint16_t *src, int src_w, int src_h,
                        int in_x, int in_y, int in_w, int in_h,
                        uint16_t *dst, size_t dst_cap, int dst_w, int dst_h,
                        int out_x, int out_y, float scale, int rot, bool mx, bool my)
{
    ppa_srm_oper_config_t c = {
        .in = { .buffer = src, .pic_w = src_w, .pic_h = src_h, .block_w = in_w, .block_h = in_h,
                .block_offset_x = in_x, .block_offset_y = in_y, .srm_cm = PPA_SRM_COLOR_MODE_RGB565 },
        .out = { .buffer = dst, .buffer_size = dst_cap, .pic_w = dst_w, .pic_h = dst_h,
                 .block_offset_x = out_x, .block_offset_y = out_y, .srm_cm = PPA_SRM_COLOR_MODE_RGB565 },
        .rotation_angle = ppa_angle(rot), .scale_x = scale, .scale_y = scale,
        .mirror_x = mx, .mirror_y = my, .mode = PPA_TRANS_MODE_BLOCKING,
    };
    if (client) {
        return ppa_do_scale_rotate_mirror((ppa_client_handle_t)client, &c);
    }
    init_mux();
    xSemaphoreTake(s_ppa_mux, portMAX_DELAY);
    esp_err_t e = ESP_OK;
    if (!s_ppa) {
        ppa_client_config_t pc = { .oper_type = PPA_OPERATION_SRM, .max_pending_trans_num = 1 };
        e = ppa_register_client(&pc, &s_ppa);
    }
    if (e == ESP_OK) {
        e = ppa_do_scale_rotate_mirror(s_ppa, &c);
    }
    xSemaphoreGive(s_ppa_mux);
    return e;
}

/* One axis of a PPA scale: the hardware scales in steps of 1/16, so round the
 * factor UP to the next step and crop the input (centred) so that the output
 * exactly covers `out` pixels. Crops at most a few % of the picture. */
static void fit_axis(int in, int out, float *scale, int *blk, int *off)
{
    float s = ceilf(16.f * out / in) / 16.f;
    if (s < 1.f / 16) {
        s = 1.f / 16;
    }
    int si = (int)s, sf = (int)(s * 16) & 15;
    int nb = (int)(out / s);
    if (nb > in) {
        nb = in;
    }
    while (nb < in && si * (nb + 1) + sf * (nb + 1) / 16 <= out) {
        nb++;
    }
    while (nb > 1 && si * nb + sf * nb / 16 > out) {
        nb--;
    }
    *scale = s;
    *blk = nb;
    *off = (in - nb) / 2;
}

#define CAM_PPA_PRIO 6   /* = the capture task (camera.c) */

static esp_err_t ppa_fit(ppa_client_handle_t own, const uint16_t *src, int src_w, int src_h, uint16_t *dst,
                         int dst_w, int dst_h, int rotation, bool mirror_x, bool mirror_y)
{
    init_mux();
    bool swap = rotation == 90 || rotation == 270;
    float sx, sy;
    int bw, bh, ox, oy;
    fit_axis(src_w, swap ? dst_h : dst_w, &sx, &bw, &ox);
    fit_axis(src_h, swap ? dst_w : dst_h, &sy, &bh, &oy);
    ppa_srm_oper_config_t c = {
        .in = { .buffer = src, .pic_w = src_w, .pic_h = src_h, .block_w = bw, .block_h = bh,
                .block_offset_x = ox, .block_offset_y = oy, .srm_cm = PPA_SRM_COLOR_MODE_RGB565 },
        .out = { .buffer = dst, .buffer_size = cam_align_up((size_t)dst_w * dst_h * 2), .pic_w = dst_w, .pic_h = dst_h,
                 .srm_cm = PPA_SRM_COLOR_MODE_RGB565 },
        .rotation_angle = ppa_angle(rotation), .scale_x = sx, .scale_y = sy,
        .mirror_x = mirror_x, .mirror_y = mirror_y, .mode = PPA_TRANS_MODE_BLOCKING,
    };
    /* The PPA driver makes a blocking caller wait for its engine semaphore,
     * which the camera tasks (priority 4-6) take again and again: a caller of
     * lower priority (the remote task: 2) can wait for minutes although its own
     * job finished long ago. So run this call at the camera's priority. */
    UBaseType_t prio = uxTaskPriorityGet(NULL);
    if (prio < CAM_PPA_PRIO) {
        vTaskPrioritySet(NULL, CAM_PPA_PRIO);
    }
    esp_err_t e = ESP_OK;
    if (own) {
        e = ppa_do_scale_rotate_mirror(own, &c);
    } else {
        xSemaphoreTake(s_ppa_mux, portMAX_DELAY);
        if (!s_ppa) {
            ppa_client_config_t pc = { .oper_type = PPA_OPERATION_SRM, .max_pending_trans_num = 1 };
            e = ppa_register_client(&pc, &s_ppa);
        }
        if (e == ESP_OK) {
            e = ppa_do_scale_rotate_mirror(s_ppa, &c);
        }
        xSemaphoreGive(s_ppa_mux);
    }
    if (prio < CAM_PPA_PRIO) {
        vTaskPrioritySet(NULL, prio);
    }
    return e;
}

esp_err_t tab5_camera_ppa(const uint16_t *src, int src_w, int src_h, uint16_t *dst, int dst_w, int dst_h,
                          int rotation, bool mirror_x, bool mirror_y)
{
    return ppa_fit(NULL, src, src_w, src_h, dst, dst_w, dst_h, rotation, mirror_x, mirror_y);
}

/* Same with a PPA client of its own (registered for this one call), so the
 * caller does not queue behind the shared client's lock either. */
esp_err_t cam_ppa_private(const uint16_t *src, int src_w, int src_h, uint16_t *dst, int dst_w, int dst_h,
                          int rotation, bool mirror_x, bool mirror_y)
{
    ppa_client_handle_t own = NULL;
    ppa_client_config_t pc = { .oper_type = PPA_OPERATION_SRM, .max_pending_trans_num = 1 };
    esp_err_t e = ppa_register_client(&pc, &own);
    if (e == ESP_OK) {
        e = ppa_fit(own, src, src_w, src_h, dst, dst_w, dst_h, rotation, mirror_x, mirror_y);
        ppa_unregister_client(own);
    }
    return e;
}

/* ---- JPEG ------------------------------------------------------------------------ */

static esp_err_t jpeg_engines(void)
{
    if (!s_enc) {
        jpeg_encode_engine_cfg_t ec = { .timeout_ms = 500 };
        ESP_RETURN_ON_ERROR(jpeg_new_encoder_engine(&ec, &s_enc), TAG, "JPEG encoder");
    }
    if (!s_dec) {
        jpeg_decode_engine_cfg_t dc = { .timeout_ms = 500 };
        ESP_RETURN_ON_ERROR(jpeg_new_decoder_engine(&dc, &s_dec), TAG, "JPEG decoder");
    }
    return ESP_OK;
}

esp_err_t tab5_camera_jpeg_encode_pixels(const uint16_t *px, int w, int h, int stride, int quality,
                                         uint8_t **out, size_t *out_len)
{
    init_mux();
    if (quality < 1) {
        quality = 1;
    }
    if (quality > 100) {
        quality = 100;
    }
    size_t raw = (size_t)w * h * 2;
    const uint16_t *in = px;
    uint16_t *tight = NULL;
    if (stride != w || ((uintptr_t)px % CAM_ALIGN) != 0) {
        tight = tab5_camera_alloc(raw);
        if (!tight) {
            return ESP_ERR_NO_MEM;
        }
        for (int y = 0; y < h; y++) {
            memcpy(tight + (size_t)y * w, px + (size_t)y * stride, (size_t)w * 2);
        }
        in = tight;
    }
    esp_cache_msync((void *)in, cam_align_up(raw), ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    jpeg_encode_cfg_t cfg = {
        .width = w, .height = h, .image_quality = quality,
        .src_type = JPEG_ENCODE_IN_FORMAT_RGB565, .sub_sample = JPEG_DOWN_SAMPLING_YUV420,
    };
    jpeg_encode_memory_alloc_cfg_t mc = { .buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER };
    size_t cap = 0;
    uint8_t *o = jpeg_alloc_encoder_mem(raw / 2 + 65536, &mc, &cap);
    if (!o) {
        free(tight);
        return ESP_ERR_NO_MEM;
    }
    uint32_t sz = 0;
    xSemaphoreTake(s_jpeg_mux, portMAX_DELAY);
    esp_err_t e = jpeg_engines();
    if (e == ESP_OK) {
        e = jpeg_encoder_process(s_enc, &cfg, (const uint8_t *)in, raw, o, cap, &sz);
    }
    xSemaphoreGive(s_jpeg_mux);
    free(tight);
    if (e != ESP_OK) {
        free(o);
        return e;
    }
    /* copy into an exactly-sized buffer: keeps several photos in memory cheap */
    uint8_t *r = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (r) {
        memcpy(r, o, sz);
        free(o);
        o = r;
    }
    *out = o;
    *out_len = sz;
    return ESP_OK;
}

esp_err_t tab5_camera_jpeg_encode(const tab5_cam_frame_t *f, int quality, bool upright, uint8_t **out, size_t *out_len)
{
    if (!f || !f->pixels) {
        return ESP_ERR_INVALID_ARG;
    }
    int rot = 0;
    if (upright) {
        tab5_camera_get_orientation(&rot, NULL, NULL);
    }
    if (rot == 0) {
        return tab5_camera_jpeg_encode_pixels(f->pixels, f->width, f->height, f->stride, quality, out, out_len);
    }
    bool swap = rot == 90 || rot == 270;
    int ow = swap ? f->height : f->width, oh = swap ? f->width : f->height;
    uint16_t *t = tab5_camera_alloc((size_t)ow * oh * 2);
    if (!t) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t e = tab5_camera_ppa(f->pixels, f->width, f->height, t, ow, oh, rot, false, false);
    if (e == ESP_OK) {
        esp_cache_msync(t, cam_align_up((size_t)ow * oh * 2), ESP_CACHE_MSYNC_FLAG_DIR_M2C);
        e = tab5_camera_jpeg_encode_pixels(t, ow, oh, ow, quality, out, out_len);
    }
    free(t);
    return e;
}

esp_err_t tab5_camera_save_jpeg(const tab5_cam_frame_t *f, const char *path, int quality, bool upright)
{
    uint8_t *j;
    size_t n;
    ESP_RETURN_ON_ERROR(tab5_camera_jpeg_encode(f, quality, upright, &j, &n), TAG, "encode");
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        free(j);
        ESP_LOGE(TAG, "cannot create %s", path);
        return ESP_FAIL;
    }
    size_t wr = fwrite(j, 1, n, fp);
    fclose(fp);
    free(j);
    return wr == n ? ESP_OK : ESP_FAIL;
}

esp_err_t tab5_camera_jpeg_decode(const uint8_t *jpg, size_t len, uint16_t **out, int *ow, int *oh)
{
    init_mux();
    jpeg_decode_picture_info_t info;
    ESP_RETURN_ON_ERROR(jpeg_decoder_get_info(jpg, len, &info), TAG, "not a JPEG?");
    int pad = (info.sample_method == JPEG_DOWN_SAMPLING_YUV444 || info.sample_method == JPEG_DOWN_SAMPLING_GRAY) ? 8 : 16;
    int pw = (info.width + pad - 1) / pad * pad;
    int ph = (info.height + pad - 1) / pad * pad;
    jpeg_decode_memory_alloc_cfg_t ic = { .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER };
    size_t icap = 0;
    uint8_t *in = jpeg_alloc_decoder_mem(len, &ic, &icap);
    if (!in) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(in, jpg, len);
    jpeg_decode_memory_alloc_cfg_t oc = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };
    size_t ocap = 0;
    uint8_t *o = jpeg_alloc_decoder_mem((size_t)pw * ph * 2, &oc, &ocap);
    if (!o) {
        free(in);
        return ESP_ERR_NO_MEM;
    }
    jpeg_decode_cfg_t dc = {
        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
        /* "BGR" element order = little-endian RGB565, the layout camera and screen use */
        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
        .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
    };
    uint32_t osz = 0;
    xSemaphoreTake(s_jpeg_mux, portMAX_DELAY);
    esp_err_t e = jpeg_engines();
    if (e == ESP_OK) {
        e = jpeg_decoder_process(s_dec, &dc, in, len, o, ocap, &osz);
    }
    xSemaphoreGive(s_jpeg_mux);
    free(in);
    if (e != ESP_OK) {
        free(o);
        return e;
    }
    esp_cache_msync(o, ocap, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    if (pw != (int)info.width) {
        for (int y = 1; y < (int)info.height; y++) {
            memmove(o + (size_t)y * info.width * 2, o + (size_t)y * pw * 2, info.width * 2);
        }
    }
    esp_cache_msync(o, ocap, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    *out = (uint16_t *)o;
    *ow = info.width;
    *oh = info.height;
    return ESP_OK;
}

/* ---- grey ------------------------------------------------------------------------- */

void tab5_camera_rgb565_to_grey(const uint16_t *src, int w, int h, int stride, uint8_t *dst)
{
    for (int y = 0; y < h; y++) {
        const uint16_t *s = src + (size_t)y * stride;
        uint8_t *d = dst + (size_t)y * w;
        for (int x = 0; x < w; x++) {
            uint16_t p = s[x];
            uint32_t r = (p >> 8) & 0xF8, g = (p >> 3) & 0xFC, b = (p << 3) & 0xF8;
            d[x] = (uint8_t)((r * 77 + g * 150 + b * 29) >> 8);
        }
    }
}

esp_err_t tab5_camera_grey_small(const tab5_cam_frame_t *f, int out_w, int out_h, uint8_t *out)
{
    if (!f || !f->pixels || out_w <= 0 || out_h <= 0 || out_w > f->width || out_h > f->height) {
        return ESP_ERR_INVALID_ARG;
    }
    init_mux();
    xSemaphoreTake(s_grey_mux, portMAX_DELAY);
    size_t need = cam_align_up((size_t)out_w * out_h * 2);
    if (need > s_grey_cap) {
        free(s_grey_tmp);
        s_grey_tmp = tab5_camera_alloc(need);
        s_grey_cap = s_grey_tmp ? need : 0;
    }
    esp_err_t e = s_grey_tmp ? ESP_OK : ESP_ERR_NO_MEM;
    if (e == ESP_OK) {
        e = tab5_camera_ppa(f->pixels, f->width, f->height, s_grey_tmp, out_w, out_h, 0, false, false);
    }
    if (e == ESP_OK) {
        esp_cache_msync(s_grey_tmp, need, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
        tab5_camera_rgb565_to_grey(s_grey_tmp, out_w, out_h, out_w, out);
    }
    xSemaphoreGive(s_grey_mux);
    return e;
}

esp_err_t tab5_camera_grey_crop(const tab5_cam_frame_t *f, int x, int y, int w, int h, uint8_t *out)
{
    if (!f || !f->pixels || x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > f->width || y + h > f->height) {
        return ESP_ERR_INVALID_ARG;
    }
    tab5_camera_rgb565_to_grey(f->pixels + (size_t)y * f->stride + x, w, h, f->stride, out);
    return ESP_OK;
}

/* ---- drawing ---------------------------------------------------------------------- */

void tab5_cam_fill_rect(uint16_t *px, int w, int h, int stride, int x, int y, int rw, int rh,
                        uint16_t color, int alpha)
{
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + rw > w ? w : x + rw, y1 = y + rh > h ? h : y + rh;
    if (x0 >= x1 || y0 >= y1 || alpha <= 0) {
        return;
    }
    if (alpha >= 255) {
        for (int yy = y0; yy < y1; yy++) {
            uint16_t *r = px + (size_t)yy * stride;
            for (int xx = x0; xx < x1; xx++) {
                r[xx] = color;
            }
        }
        return;
    }
    uint32_t cr = color >> 11, cg = (color >> 5) & 63, cb = color & 31, a = alpha, ia = 255 - alpha;
    for (int yy = y0; yy < y1; yy++) {
        uint16_t *r = px + (size_t)yy * stride;
        for (int xx = x0; xx < x1; xx++) {
            uint16_t p = r[xx];
            uint32_t pr = p >> 11, pg = (p >> 5) & 63, pb = p & 31;
            r[xx] = (uint16_t)((((pr * ia + cr * a) / 255) << 11) | (((pg * ia + cg * a) / 255) << 5) | ((pb * ia + cb * a) / 255));
        }
    }
}

void tab5_cam_draw_rect(uint16_t *px, int w, int h, int stride, int x, int y, int rw, int rh,
                        uint16_t color, int t)
{
    if (t < 1) {
        t = 1;
    }
    tab5_cam_fill_rect(px, w, h, stride, x, y, rw, t, color, 255);
    tab5_cam_fill_rect(px, w, h, stride, x, y + rh - t, rw, t, color, 255);
    tab5_cam_fill_rect(px, w, h, stride, x, y, t, rh, color, 255);
    tab5_cam_fill_rect(px, w, h, stride, x + rw - t, y, t, rh, color, 255);
}
