/*
 * Where the photo comes from: the camera (common/tab5_camera), with a live
 * preview. If no camera answers, a built-in sample photo (sample_label.jpg,
 * compiled into the firmware) is used instead, so the rest of the demo still
 * works. The "Sample" button shows the sample through the camera path
 * (tab5_camera_inject_jpeg), exactly like `python tools/camera.py inject`.
 */
#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "tab5_camera.h"
#include "pr_internal.h"

static const char *TAG = "photo_reader";

#define JPEG_QUALITY 75     /* text stays sharp; ~40-150 KB for a 720x1280 photo */

extern const uint8_t sample_jpg_start[] asm("_binary_sample_label_jpg_start");
extern const uint8_t sample_jpg_end[] asm("_binary_sample_label_jpg_end");

static struct {
    bool camera;            /* tab5_camera_start() succeeded: we hold one user */
    bool injected_by_us;    /* we put the sample in: take it out in stop() */
    lv_obj_t *preview;
} s_src;

bool pr_source_start(lv_obj_t *parent)
{
    memset(&s_src, 0, sizeof(s_src));
    esp_err_t err = tab5_camera_start(NULL);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "no camera (%s): using the built-in sample photo", esp_err_to_name(err));
        return false;
    }
    s_src.camera = true;
    lv_obj_update_layout(parent);
    tab5_cam_preview_config_t pc = { .fill = false };
    s_src.preview = tab5_camera_preview_create(parent, lv_obj_get_content_width(parent),
                                               lv_obj_get_content_height(parent), &pc);
    if (s_src.preview) {
        lv_obj_center(s_src.preview);
    }
    return true;
}

void pr_source_stop(void)
{
    if (s_src.preview) {
        tab5_camera_preview_delete(s_src.preview);
        s_src.preview = NULL;
    }
    if (s_src.injected_by_us) {
        tab5_camera_inject_clear();
        s_src.injected_by_us = false;
    }
    if (s_src.camera) {
        tab5_camera_stop();
        s_src.camera = false;
    }
}

bool pr_source_has_camera(void)
{
    return s_src.camera;
}

void pr_source_freeze(bool frozen)
{
    if (s_src.preview) {
        tab5_camera_preview_pause(s_src.preview, frozen);
    }
}

/* Show the sample label through the camera (true) or go back to the sensor. */
void pr_source_show_sample(bool on)
{
    if (on) {
        if (tab5_camera_inject_jpeg(sample_jpg_start, sample_jpg_end - sample_jpg_start, true) == ESP_OK) {
            s_src.injected_by_us = true;
        }
    } else if (s_src.injected_by_us) {
        tab5_camera_inject_clear();
        s_src.injected_by_us = false;
    }
}

bool pr_source_showing_sample(void)
{
    return s_src.injected_by_us && tab5_camera_injected();
}

esp_err_t pr_source_grab_jpeg(bool use_sample, uint8_t **jpeg, size_t *len, int *w, int *h)
{
    *jpeg = NULL;
    *len = 0;
    *w = *h = 0;
    if (!s_src.camera || use_sample) {
        size_t n = sample_jpg_end - sample_jpg_start;
        uint8_t *copy = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
        if (!copy) {
            return ESP_ERR_NO_MEM;
        }
        memcpy(copy, sample_jpg_start, n);
        *jpeg = copy;
        *len = n;
        *w = 720;
        *h = 1280;
        return ESP_OK;
    }
    tab5_cam_frame_t f = { 0 };
    esp_err_t err = tab5_camera_get_frame(&f, 0, 1500);
    if (err != ESP_OK) {
        return err;
    }
    err = tab5_camera_jpeg_encode(&f, JPEG_QUALITY, true, jpeg, len);
    int rot = 0;
    bool mx, my;
    tab5_camera_get_orientation(&rot, &mx, &my);
    bool turned = rot == 90 || rot == 270;     /* upright photo: width and height swap */
    *w = turned ? f.height : f.width;
    *h = turned ? f.width : f.height;
    tab5_camera_release_frame(&f);
    return err;
}
