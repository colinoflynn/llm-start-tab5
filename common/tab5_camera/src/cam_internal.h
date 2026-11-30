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

/* Colour matrix fitting (ccm_fit.c): esp_video's CCM updates pass through it. */
typedef struct {
    bool fit_on;                /* fitting active (else the driver's behaviour: reject) */
    int min_scale_pct;          /* brightness that may be given up before saturation */
    uint32_t calls;             /* CCM updates seen */
    uint32_t over;              /* ... with an entry beyond the hardware limit */
    uint32_t fitted;            /* ... changed by the fitting */
    uint32_t rejected;          /* ... refused by the driver (should stay 0 with fitting on) */
    esp_err_t last_err;
    float requested[3][3];      /* last matrix esp_video asked for (CCM x white-balance gains on P4 < v3) */
    float requested_max;
    float worst_max;            /* largest entry asked for since the counts were reset */
    float applied[3][3];        /* last matrix the ISP accepted */
    float alpha, scale;         /* saturation kept / brightness kept for the last accepted one */
    float limit;                /* hardware limit (4 on P4 < v3, 16 on v3) */
} cam_ccm_stats_t;
void cam_ccm_get_stats(cam_ccm_stats_t *out);
void cam_ccm_set(bool fit_on, int min_scale_pct);
void cam_ccm_reset_counts(void);

/* `cam stats` helpers (camera.c) */
int cam_sensor_ctrl(uint32_t id);
esp_err_t cam_isp_wb_ccm(float *red_gain, float *blue_gain, bool *wb_on, float ccm[3][3], bool *ccm_on);

/* What the IPA (auto exposure / white balance) saw and answered last (ccm_fit.c). */
typedef struct {
    uint32_t runs;              /* IPA runs (one per statistics frame) */
    uint32_t gain_updates;      /* runs that set new white-balance gains */
    uint32_t awb_counted;       /* white patches the AWB statistics found (IPA needs >= 1200) */
    float awb_rg, awb_bg;       /* raw R/G and B/G of those patches (before any gain) */
    float awb_g;                /* their mean raw green level */
    float red_gain, blue_gain;  /* last gains the IPA set */
    uint32_t exposure_us;       /* last exposure the IPA set */
    float sensor_gain;          /* last sensor gain the IPA set */
} cam_ipa_seen_t;
void cam_ipa_get_seen(cam_ipa_seen_t *out);
/* Test mode: white-balance gains straight from the AWB white patches (`cam awb patch`). */
void cam_awb_set_patch(bool on);
bool cam_awb_get_patch(void);
