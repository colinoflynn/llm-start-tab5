/*
 * Tab5 camera helper: the one way every demo uses the camera.
 *
 *   tab5_camera_start(NULL);                       // in start(): camera on (shared, counted)
 *   lv_obj_t *pv = tab5_camera_preview_create(screen, 720, 900, NULL);   // live picture
 *   ...
 *   tab5_camera_preview_delete(pv);                // in stop(), before tab5_camera_stop()
 *   tab5_camera_stop();
 *
 * Your own processing (from YOUR task, never from an LVGL callback):
 *
 *   tab5_cam_frame_t f = {0};
 *   while (running) {
 *       if (tab5_camera_get_frame(&f, f.seq, 500) != ESP_OK) continue;  // waits for a NEWER frame
 *       ... read f.pixels (RGB565, f.width x f.height, f.stride pixels per row) ...
 *       tab5_camera_release_frame(&f);             // keeps f.seq for the next call
 *   }
 *
 * The camera (SmartSens SC202CS, 1280x720 or 1600x1200, 30 fps) is mounted
 * sideways relative to the portrait screen; frames come in the sensor's own
 * landscape orientation. The preview rotates them for you
 * (tab5_camera_set_orientation()). Detection code can work on frames as they are.
 *
 * Testing with nobody in front of the camera: `python tools/camera.py inject
 * picture.jpg` replaces the sensor's frames with that picture (same path, same
 * pacing, every consumer sees it) until `python tools/camera.py real`.
 * `camera.py grab` saves what the camera sees right now. See README.md.
 *
 * Build options: the camera driver lines are in the repo's sdkconfig.defaults
 * (every project gets them; nothing to add in a demo).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- start / stop ----------------------------------------------------------- */

typedef enum {
    TAB5_CAM_MODE_1280x720 = 0,   /* default: 30 fps, 1.8 MB per frame */
    TAB5_CAM_MODE_1600x1200,      /* full sensor, 4:3, 30 fps from the sensor (preview ~9 fps) */
    TAB5_CAM_MODE_1600x900,       /* 16:9, 30 fps */
} tab5_cam_mode_t;

typedef struct {
    tab5_cam_mode_t mode;
    int buffers;                  /* frame buffers in PSRAM, 0 = default (3). More = consumers
                                     can hold frames longer without slowing the camera */
} tab5_camera_config_t;

#define TAB5_CAMERA_CONFIG_DEFAULT() { .mode = TAB5_CAM_MODE_1280x720, .buffers = 0 }

/* Switch the camera on (cfg NULL = defaults) or add one more user if it is on.
 * Counted: every successful start needs one stop. If it is already running in
 * another mode, it keeps that mode (check tab5_camera_get_status()); to change
 * mode, the last user must stop first. Takes ~100-300 ms the first time.
 * Errors: ESP_ERR_NOT_FOUND no camera sensor answered, ESP_ERR_NO_MEM. */
esp_err_t tab5_camera_start(const tab5_camera_config_t *cfg);
/* Drop one user. At zero the stream stops and all frame buffers are freed
 * (waits until every frame was released, max ~1 s). */
void tab5_camera_stop(void);
bool tab5_camera_running(void);

/* Auto exposure needs ~1-1.5 s after the stream starts before brightness is
 * stable. True once that time has passed (motion detectors: ignore frames before). */
bool tab5_camera_settled(void);

/* ---- frames ----------------------------------------------------------------- */

typedef struct {
    const uint16_t *pixels;       /* RGB565 little-endian (same layout as the screen), PSRAM, READ ONLY:
                                     the same buffer goes to every consumer */
    int width, height;            /* e.g. 1280 x 720 */
    int stride;                   /* pixels per row (= width today; use it anyway) */
    int64_t timestamp_us;         /* esp_timer_get_time() when the frame arrived */
    uint32_t seq;                 /* frame counter, starts at 1; pass it back to get the next frame */
    bool injected;                /* true: a test picture from `camera.py inject`, not the sensor */
    void *_slot;                  /* internal */
} tab5_cam_frame_t;

/* Get the newest frame with seq > after_seq (pass 0 the first time, then the
 * previous f->seq). Waits up to timeout_ms (< 0 = forever) for one to arrive.
 * Returns ESP_OK (then you MUST call tab5_camera_release_frame), ESP_ERR_TIMEOUT,
 * or ESP_ERR_INVALID_STATE (camera not started). The CPU cache is already
 * synced: read f->pixels directly. Hold a frame only as long as you need it:
 * the camera has a few buffers and stalls if they are all held. */
esp_err_t tab5_camera_get_frame(tab5_cam_frame_t *f, uint32_t after_seq, int timeout_ms);
void tab5_camera_release_frame(tab5_cam_frame_t *f);   /* keeps f->seq, clears f->pixels */

typedef struct {
    bool running;
    int users;
    int width, height;            /* frame size */
    float fps;                    /* frames delivered per second (last ~2 s) */
    int mean_luma;                /* average brightness 0..255 of the latest frame (sampled) */
    bool injected;                /* test picture active */
    bool settled;
    uint32_t frames;              /* delivered since start */
    float preview_fps;            /* the most active preview's frame rate, 0 if none */
    uint32_t starts, start_fails; /* stream starts since boot, and how many failed */
    const char *last_error_step;  /* driver call that failed last (start or stop), NULL = none */
    esp_err_t last_error;
} tab5_camera_status_t;
void tab5_camera_get_status(tab5_camera_status_t *st);

/* ---- orientation (one setting for the whole firmware) -------------------------- */

/* How the preview turns the sensor image to show it upright on the portrait
 * screen: rotation counter-clockwise in degrees (0/90/180/270) and mirroring
 * (mirror_x = flip left-right, like a selfie mirror). Defaults come from
 * menuconfig (CONFIG_TAB5_CAMERA_ROTATION, CONFIG_TAB5_CAMERA_MIRROR_X/Y);
 * this call changes them at run time (also: `cam orient` remote command). */
void tab5_camera_set_orientation(int rotation, bool mirror_x, bool mirror_y);
void tab5_camera_get_orientation(int *rotation, bool *mirror_x, bool *mirror_y);

/* ---- live preview ----------------------------------------------------------- */

/* Called from the preview task for every shown frame, after the camera picture
 * was rotated into `px` and before it is shown: draw boxes, text, heat maps,
 * effects straight into the pixels (RGB565). `px` is w x h, `stride` pixels per
 * row. Do NOT call LVGL here (lock not held), do not write files (the preview
 * task's stack is in PSRAM, flash writes need an internal stack). Keep it fast.
 * `src` is the camera frame it came from (still held during the call), so you
 * can also compute from the full-resolution frame. */
typedef void (*tab5_cam_overlay_fn)(uint16_t *px, int w, int h, int stride,
                                     const tab5_cam_frame_t *src, void *user);

typedef struct {
    tab5_cam_overlay_fn overlay;  /* optional */
    void *user;
    bool fill;                    /* true: fill the whole rectangle (crops edges); false: fit
                                     (whole picture visible, black bars) */
    int max_fps;                  /* 0 = as fast as possible */
} tab5_cam_preview_config_t;

/* Create a live camera picture as an LVGL object (an lv_image) of w x h pixels
 * under `parent`. Call with the display lock held (e.g. in start()). Needs the
 * camera started. You can put LVGL widgets on top of it (labels, buttons:
 * create them as children of the returned object or as later siblings).
 * Measured on the bench board (1280x720 camera): see README.md. */
lv_obj_t *tab5_camera_preview_create(lv_obj_t *parent, int w, int h, const tab5_cam_preview_config_t *cfg);
/* Stop and free a preview. Call WITHOUT the display lock (e.g. in stop()),
 * before tab5_camera_stop(). Safe with NULL. Waits for its task to end. */
void tab5_camera_preview_delete(lv_obj_t *preview);
/* Freeze (true) / resume the picture (e.g. after taking a photo). */
void tab5_camera_preview_pause(lv_obj_t *preview, bool pause);
/* Change the overlay function at run time (thread-safe). */
void tab5_camera_preview_set_overlay(lv_obj_t *preview, tab5_cam_overlay_fn fn, void *user);
/* Frames per second the preview showed in the last ~2 s. */
float tab5_camera_preview_fps(lv_obj_t *preview);

/* Coordinate mapping between camera frame pixels and preview pixels (both
 * relative to their own top-left corner), with the current orientation.
 * Use it to draw a box found in the frame, or to turn a finger position on
 * the preview into frame coordinates. Returns false if outside. */
bool tab5_camera_preview_frame_to_view(lv_obj_t *preview, int fx, int fy, int *vx, int *vy);
bool tab5_camera_preview_view_to_frame(lv_obj_t *preview, int vx, int vy, int *fx, int *fy);

/* ---- image helpers ------------------------------------------------------------ */

/* Small greyscale copy of a frame: hardware scaler (PPA, ~45 ms for a 1280x720
 * frame whatever the output size) + software grey (~6 ms at 320x180).
 * Any size works (see tab5_camera_ppa about 1/16 steps: e.g. 224x224 is a
 * slightly cropped, stretched copy).
 * out: out_w * out_h bytes (0 = black, 255 = white). Aspect is not kept
 * unless you choose out_w/out_h with the same ratio (160x90, 320x180, 640x360).
 * Thread-safe. (This chip revision's PPA cannot output grey itself.) */
esp_err_t tab5_camera_grey_small(const tab5_cam_frame_t *f, int out_w, int out_h, uint8_t *out);
/* Full-resolution grey of a rectangle of the frame, software only
 * (~100 ms for the whole 1280x720 frame, proportionally less for a band).
 * out: w * h bytes. Barcode readers want this (scaling blurs thin bars). */
esp_err_t tab5_camera_grey_crop(const tab5_cam_frame_t *f, int x, int y, int w, int h, uint8_t *out);
/* Plain helper: RGB565 pixels -> grey bytes. */
void tab5_camera_rgb565_to_grey(const uint16_t *src, int w, int h, int stride, uint8_t *dst);

/* Hardware JPEG encode of RGB565 pixels (~35 ms for 1280x720). quality 1..100
 * (80 is a good default). *out is allocated (free() it), *out_len its size.
 * upright = rotate/mirror like the preview first (the photo looks like the
 * screen, minus selfie mirroring: only rotation is applied). */
esp_err_t tab5_camera_jpeg_encode(const tab5_cam_frame_t *f, int quality, bool upright,
                                  uint8_t **out, size_t *out_len);
/* Same for any RGB565 buffer (e.g. a preview with an overlay drawn in). */
esp_err_t tab5_camera_jpeg_encode_pixels(const uint16_t *px, int w, int h, int stride, int quality,
                                         uint8_t **out, size_t *out_len);
/* Encode and write to a file (e.g. "/sdcard/photos/IMG_0001.jpg"; the folder
 * must exist, see tab5_storage_mkdirs()). Slow-ish (file write): your task, not LVGL. */
esp_err_t tab5_camera_save_jpeg(const tab5_cam_frame_t *f, const char *path, int quality, bool upright);

/* Hardware JPEG decode to RGB565 (baseline JPEG; progressive is not supported
 * by the hardware). *out allocated in PSRAM (free() it), tight stride. */
esp_err_t tab5_camera_jpeg_decode(const uint8_t *jpg, size_t len, uint16_t **out, int *w, int *h);

/* Hardware scale/rotate/mirror (PPA) of RGB565 pixels. rotation counter-clockwise.
 * dst must be allocated with tab5_camera_alloc(). Output size dst_w x dst_h is
 * after rotation; the picture is stretched to fill it. The hardware scales in
 * steps of 1/16: when dst/src is not such a step, the factor is rounded up and
 * the source is cropped (centred) by a few % so dst is still completely filled.
 * Exact sizes from 1280x720: 640x360, 320x180, 160x90, 720x1280 (rotated). */
esp_err_t tab5_camera_ppa(const uint16_t *src, int src_w, int src_h, uint16_t *dst, int dst_w, int dst_h,
                          int rotation, bool mirror_x, bool mirror_y);
/* PSRAM buffer suitably aligned for the hardware blocks (PPA, JPEG). free() it. */
void *tab5_camera_alloc(size_t bytes);

/* Simple drawing into RGB565 pixels (for overlays). Colours: tab5_cam_rgb(r,g,b). */
static inline uint16_t tab5_cam_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}
void tab5_cam_draw_rect(uint16_t *px, int w, int h, int stride, int x, int y, int rw, int rh,
                        uint16_t color, int thickness);
void tab5_cam_fill_rect(uint16_t *px, int w, int h, int stride, int x, int y, int rw, int rh,
                        uint16_t color, int alpha /* 0..255 */);

/* ---- test pictures (also reachable from the PC: tools/camera.py) ------------------ */

/* Use this JPEG instead of the sensor until tab5_camera_inject_clear(). Works
 * before the camera starts too (it is applied when it starts). upright = the
 * picture is as it should look ON SCREEN (it is turned back into sensor
 * orientation); false = it is a raw sensor-orientation frame (e.g. from a grab). */
esp_err_t tab5_camera_inject_jpeg(const uint8_t *jpg, size_t len, bool upright);
void tab5_camera_inject_clear(void);
bool tab5_camera_injected(void);

#ifdef __cplusplus
}
#endif
