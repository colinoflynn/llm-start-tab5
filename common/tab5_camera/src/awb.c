/*
 * Our own white balance and colour matrix for the SC202CS on ESP32-P4 < v3.0.
 *
 * Why: Espressif's IPA picks white-balance gains by moving the measured colour
 * of the near-white areas onto its colour-temperature curve for this sensor.
 * On the Tab5's camera module the measured colour lies far from that curve
 * (bench: raw R/G 0.84, B/G 0.58; the IPA then chooses gains for ~2900 K), so
 * the IPA over-boosts blue: a "very blueish" picture in normal light (owner's
 * report) and on the bench. Its per-colour-temperature matrices are also very
 * strong (diagonal up to 2.6, before the gains), which at high sensor gain
 * turns noise and lens shading into cyan/magenta blotches.
 *
 * What we do instead (ccm_fit.c calls cam_awb_apply() right after every IPA run;
 * everything else the IPA does - exposure, gamma, sharpening, noise filter,
 * lens shading - stays):
 *
 * White balance (gains for red and blue; green = 1):
 *   1. "patch": the ISP's AWB statistics give the summed raw R, G, B of the
 *      near-white areas (window set by the IPA, measured before any gain). The
 *      gains that make them grey are G/R and G/B. Used when enough patches are
 *      found; the more patches, the faster we follow (confidence).
 *   2. "grey": too few white patches for a while: slowly nudge the gains so the
 *      processed picture averages to grey, but never more than 30 % away from
 *      the last good patch gains (a red wall must not become grey).
 *   3. "hold": keep the last gains; "default": nothing measured since boot yet.
 *   All gains stay inside a box of plausible light colours (raw R/G 0.36..1.0,
 *   B/G 0.30..0.85) and are smoothed (no flicker). New gains go to the ISP only
 *   when they changed by more than 0.3 % (plus once a second as a refresh).
 *
 * Colour matrix: one moderate matrix (the stock 5000 K one blended halfway
 * towards "no correction": M = I + s (M5000 - I)), s = 0.6 up to 4x sensor
 * gain, falling to 0.2 at 32x (dim light: less colour noise). Rows sum to 1, so
 * grey stays grey whatever s is. ccm_fit.c remains the safety net for the
 * +-4 limit.
 *
 * Default: ours on P4 < v3.0 (CONFIG_TAB5_CAMERA_OWN_AWB), the IPA's on v3.x
 * (real white-balance stage there; this was not tested on v3, so v3 keeps
 * Espressif's behaviour unless switched at run time). Run time:
 * `cam awb own|ipa`, `cam matrix own|ipa`.
 */
#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_ipa_types.h"
#include "sdkconfig.h"
#include "cam_internal.h"

static const char *TAG = "tab5_awb";

#define MIN_PATCHES     1200        /* as the IPA's own tuning (min_counted) */
#define FULL_PATCHES    7200        /* full confidence from here */
#define FOLLOW          0.08f       /* smoothing per IPA run (~30 runs/s) at full confidence */
#define GREY_AFTER      20          /* runs without enough patches before grey world starts */
#define GREY_STEP       0.03f
#define GREY_RANGE      1.3f        /* grey world stays within this factor of the last good gains */
#define SEND_DELTA      0.003f      /* relative change that is worth an ISP update */
#define REFRESH_RUNS    30
/* plausible raw colour of white light for this module: gains = 1 / these */
#define RG_MIN 0.36f
#define RG_MAX 1.00f
#define BG_MIN 0.30f
#define BG_MAX 0.85f
#define DEFAULT_RED  1.50f
#define DEFAULT_BLUE 1.80f

static const float k_m5000[3][3] = {   /* stock SC202CS matrix at 5040 K (esp_cam_sensor sc202cs_default.json) */
    { 2.0602f, -0.7833f, -0.2769f },
    { -0.4032f, 1.6290f, -0.2258f },
    { -0.3115f, -0.5079f, 1.8194f },
};

#if CONFIG_ESP32P4_REV_MIN_FULL >= 300 || !CONFIG_TAB5_CAMERA_OWN_AWB
#define OWN_DEFAULT false
#else
#define OWN_DEFAULT true
#endif

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static cam_awb_state_t s = {
    .own_awb = OWN_DEFAULT,
    .own_ccm = OWN_DEFAULT,
    .source = "default",
    .red_gain = DEFAULT_RED,
    .blue_gain = DEFAULT_BLUE,
    .target_red = DEFAULT_RED,
    .target_blue = DEFAULT_BLUE,
};
static bool s_have_good;
static int s_low_runs;
static int s_since_send = 1000, s_since_ccm = 1000;
static float s_sent_r, s_sent_b, s_sent_sat = -1;
static bool s_resend_ipa_gains, s_resend_ipa_ccm;
static float s_ipa_ccm[3][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } };
static bool s_have_ipa_ccm;
static float s_ipa_r = DEFAULT_RED, s_ipa_b = DEFAULT_BLUE;   /* the IPA's last own gains */
/* processed-frame means for grey world */
static float s_fr, s_fg, s_fb;
static int64_t s_frame_us;

static float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* move a towards b in the log domain by k (0..1) */
static float lmove(float a, float b, float k)
{
    return a * powf(b / a, k);
}

static float sat_for_gain(float g)
{
    if (g <= 4.0f) {
        return 0.6f;
    }
    float t = (log2f(g) - 2.0f) / 3.0f;   /* 4x -> 0, 32x -> 1 */
    float v = 0.6f - 0.4f * clampf(t, 0, 1);
    return roundf(v * 20.0f) / 20.0f;     /* 0.05 steps: fewer matrix updates */
}

void cam_awb_feed_frame(float r, float g, float b)
{
    taskENTER_CRITICAL(&s_mux);
    s_fr = r;
    s_fg = g;
    s_fb = b;
    s_frame_us = esp_timer_get_time();
    taskEXIT_CRITICAL(&s_mux);
}

void cam_awb_stream_start(void)
{
    taskENTER_CRITICAL(&s_mux);
    s.stream_t0_us = esp_timer_get_time();
    s.settled_us = 0;
    s_since_send = s_since_ccm = 1000;   /* refresh the ISP on the first run */
    taskEXIT_CRITICAL(&s_mux);
}

void cam_awb_apply(const cam_awb_in_t *in, uint32_t *flags, float *red_gain, float *blue_gain,
                   float ccm[3][3], bool init)
{
    taskENTER_CRITICAL(&s_mux);
    if (*flags & IPA_METADATA_FLAGS_CCM) {
        memcpy(s_ipa_ccm, ccm, sizeof(s_ipa_ccm));
        s_have_ipa_ccm = true;
    }
    float ipa_r = *red_gain, ipa_b = *blue_gain;
    bool ipa_sent_gains = (*flags & (IPA_METADATA_FLAGS_RG | IPA_METADATA_FLAGS_BG)) != 0;
    if (*flags & IPA_METADATA_FLAGS_RG) {
        s_ipa_r = ipa_r;
    }
    if (*flags & IPA_METADATA_FLAGS_BG) {
        s_ipa_b = ipa_b;
    }

    /* ---- white balance ---- */
    if (s.own_awb) {
        const char *src = s_have_good ? "hold" : "default";
        if (in->have_patches && in->counted >= MIN_PATCHES && in->raw_rg > 0.01f && in->raw_bg > 0.01f) {
            float tr = 1.0f / clampf(in->raw_rg, RG_MIN, RG_MAX);
            float tb = 1.0f / clampf(in->raw_bg, BG_MIN, BG_MAX);
            float conf = clampf((float)(in->counted - MIN_PATCHES) / (FULL_PATCHES - MIN_PATCHES), 0.1f, 1.0f);
            s.target_red = tr;
            s.target_blue = tb;
            s.conf = conf;
            if (!s_have_good) {
                s.red_gain = tr;          /* first measurement since boot: take it */
                s.blue_gain = tb;
            } else {
                s.red_gain = lmove(s.red_gain, tr, FOLLOW * conf);
                s.blue_gain = lmove(s.blue_gain, tb, FOLLOW * conf);
            }
            s_have_good = true;
            s.good_red = s.red_gain;
            s.good_blue = s.blue_gain;
            s_low_runs = 0;
            src = "patch";
        } else if (in->have_patches) {
            s_low_runs++;
            s.conf = 0;
            bool fresh = esp_timer_get_time() - s_frame_us < 300000 && s_fg > 15.0f && s_fg < 240.0f &&
                         s_fr > 1.0f && s_fb > 1.0f;
            if (s_low_runs > GREY_AFTER && fresh) {
                float ref_r = s_have_good ? s.good_red : DEFAULT_RED;
                float ref_b = s_have_good ? s.good_blue : DEFAULT_BLUE;
                /* processed values are after gamma (~1/2.2): linear ratio ~ ratio^2.2 */
                float nr = s.red_gain * powf(s_fg / s_fr, GREY_STEP * 2.2f);
                float nb = s.blue_gain * powf(s_fg / s_fb, GREY_STEP * 2.2f);
                s.red_gain = clampf(nr, ref_r / GREY_RANGE, ref_r * GREY_RANGE);
                s.blue_gain = clampf(nb, ref_b / GREY_RANGE, ref_b * GREY_RANGE);
                src = "grey";
            }
        }
        s.red_gain = clampf(s.red_gain, 1.0f / RG_MAX, 1.0f / RG_MIN);
        s.blue_gain = clampf(s.blue_gain, 1.0f / BG_MAX, 1.0f / BG_MIN);
        s.source = src;
        if (s.stream_t0_us && !s.settled_us && strcmp(src, "patch") == 0 &&
                fabsf(logf(s.red_gain / s.target_red)) < 0.02f && fabsf(logf(s.blue_gain / s.target_blue)) < 0.02f) {
            s.settled_us = esp_timer_get_time();
        }
        s_since_send++;
        bool changed = fabsf(logf(s.red_gain / (s_sent_r > 0 ? s_sent_r : 1))) > SEND_DELTA ||
                       fabsf(logf(s.blue_gain / (s_sent_b > 0 ? s_sent_b : 1))) > SEND_DELTA;
        if (init || changed || s_since_send >= REFRESH_RUNS) {
            *red_gain = s.red_gain;
            *blue_gain = s.blue_gain;
            *flags |= IPA_METADATA_FLAGS_RG | IPA_METADATA_FLAGS_BG;
            s_sent_r = s.red_gain;
            s_sent_b = s.blue_gain;
            s_since_send = 0;
            s.sends++;
        } else {
            *flags &= ~(IPA_METADATA_FLAGS_RG | IPA_METADATA_FLAGS_BG);
        }
    } else {
        s.source = "ipa";
        s.red_gain = s_ipa_r;
        s.blue_gain = s_ipa_b;
        if (s_resend_ipa_gains && !ipa_sent_gains) {
            *red_gain = s_ipa_r;             /* switched back: give the ISP the IPA's last gains */
            *blue_gain = s_ipa_b;
            *flags |= IPA_METADATA_FLAGS_RG | IPA_METADATA_FLAGS_BG;
        }
        s_resend_ipa_gains = false;
    }

    /* ---- colour matrix ---- */
    if (s.own_ccm) {
        float sat = sat_for_gain(in->sensor_gain > 0 ? in->sensor_gain : 1.0f);
        s_since_ccm++;
        if (init || sat != s_sent_sat || s_since_ccm >= REFRESH_RUNS) {
            for (int i = 0; i < 3; i++) {
                for (int j = 0; j < 3; j++) {
                    ccm[i][j] = (i == j ? 1.0f : 0.0f) + sat * (k_m5000[i][j] - (i == j ? 1.0f : 0.0f));
                }
            }
            *flags |= IPA_METADATA_FLAGS_CCM;
            s_sent_sat = sat;
            s_since_ccm = 0;
            s.ccm_sends++;
        } else {
            *flags &= ~IPA_METADATA_FLAGS_CCM;
        }
        s.sat = sat;
    } else {
        if (s_resend_ipa_ccm && s_have_ipa_ccm && !(*flags & IPA_METADATA_FLAGS_CCM)) {
            memcpy(ccm, s_ipa_ccm, sizeof(s_ipa_ccm));
            *flags |= IPA_METADATA_FLAGS_CCM;
        }
        s_resend_ipa_ccm = false;
        s_sent_sat = -1;
        s.sat = -1;
    }
    taskEXIT_CRITICAL(&s_mux);
}

void cam_awb_get(cam_awb_state_t *out)
{
    taskENTER_CRITICAL(&s_mux);
    *out = s;
    taskEXIT_CRITICAL(&s_mux);
}

void cam_awb_set_mode(int own_awb, int own_ccm)
{
    taskENTER_CRITICAL(&s_mux);
    if (own_awb >= 0) {
        if (s.own_awb && !own_awb) {
            s_resend_ipa_gains = true;
        }
        if (!s.own_awb && own_awb) {
            s_since_send = 1000;
        }
        s.own_awb = own_awb;
    }
    if (own_ccm >= 0) {
        if (s.own_ccm && !own_ccm) {
            s_resend_ipa_ccm = true;
        }
        if (!s.own_ccm && own_ccm) {
            s_sent_sat = -1;
        }
        s.own_ccm = own_ccm;
    }
    bool a = s.own_awb, c = s.own_ccm;
    taskEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "white balance: %s, colour matrix: %s", a ? "own" : "IPA", c ? "own" : "IPA");
}
