/* Internal to tab5_camera. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "tab5_camera.h"

#define CAM_ALIGN 128   /* L2 cache line on this build (CONFIG_CACHE_L2_CACHE_LINE_128B) */

/* Rotate a point counter-clockwise by rot (0/90/180/270) inside a W x H picture. */
static inline void cam_rot_point(int x, int y, int W, int H, int rot, int *ox, int *oy)
{
    switch (rot) {
    case 90:  *ox = y;         *oy = W - 1 - x; break;
    case 180: *ox = W - 1 - x; *oy = H - 1 - y; break;
    case 270: *ox = H - 1 - y; *oy = x;         break;
    default:  *ox = x;         *oy = y;         break;
    }
}

/* Generic PPA scale/rotate/mirror on sub-blocks (one shared client unless ppa given). */
esp_err_t cam_ppa_block(void *ppa_client,
                        const uint16_t *src, int src_w, int src_h,
                        int in_x, int in_y, int in_w, int in_h,
                        uint16_t *dst, size_t dst_cap, int dst_w, int dst_h,
                        int out_x, int out_y, float scale, int rot, bool mx, bool my);
size_t cam_align_up(size_t n);

/* Preview registry (status fps). */
float cam_preview_best_fps(void);

esp_err_t cam_ppa_private(const uint16_t *src, int src_w, int src_h, uint16_t *dst, int dst_w, int dst_h,
                          int rotation, bool mirror_x, bool mirror_y);
