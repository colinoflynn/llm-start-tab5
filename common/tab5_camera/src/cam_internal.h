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
    uint32_t gain_updates;      /* runs that sent new white-balance gains to the ISP */
    uint32_t awb_counted;       /* white patches the AWB statistics found */
    float awb_rg, awb_bg;       /* raw R/G and B/G of those patches (before any gain) */
    float awb_g;                /* their mean raw green level */
    float ipa_red_gain, ipa_blue_gain;  /* last gains the IPA itself asked for */
    float red_gain, blue_gain;  /* last gains sent to the ISP (ours or the IPA's) */
    uint32_t exposure_us;       /* last exposure the IPA set */
    float sensor_gain;          /* last sensor gain the IPA set */
} cam_ipa_seen_t;
void cam_ipa_get_seen(cam_ipa_seen_t *out);

/* Our white balance and colour matrix (awb.c). */
typedef struct {
    bool have_patches;          /* this run has AWB statistics */
    uint32_t counted;
    float raw_rg, raw_bg;
    float sensor_gain;
} cam_awb_in_t;
/* Called with the IPA's answer; may replace gains / matrix and their flags. */
void cam_awb_apply(const cam_awb_in_t *in, uint32_t *flags, float *red_gain, float *blue_gain,
                   float ccm[3][3], bool init);
/* Processed-frame means (0..255) from the capture task, for the grey-world fallback. */
void cam_awb_feed_frame(float r, float g, float b);
typedef struct {
    bool own_awb, own_ccm;
    const char *source;         /* patch | grey | hold | default | ipa */
    float conf;                 /* 0..1 weight of the last patch estimate */
    float red_gain, blue_gain;  /* our current (smoothed) gains */
    float good_red, good_blue;  /* last gains from enough white patches */
    float target_red, target_blue;
    float sat;                  /* colour matrix saturation of our matrix (0 = grey world only) */
    uint32_t sends, ccm_sends;
    int64_t stream_t0_us, settled_us;   /* when our gains last settled (within 2 %) after a start */
} cam_awb_state_t;
void cam_awb_get(cam_awb_state_t *out);
void cam_awb_set_mode(int own_awb, int own_ccm);   /* -1 = unchanged */
void cam_awb_stream_start(void);
