/*
 * Keep the ISP colour matrix (CCM) inside what the hardware accepts, so white
 * balance is really applied on ESP32-P4 below v3.0.
 *
 * The problem: on P4 < v3.0 the ISP has no white-balance gain stage, so
 * esp_video multiplies the auto-white-balance gains into the colour matrix:
 * applied = CCM(colour temperature) x diag(red_gain, 1, blue_gain). A CCM entry
 * must stay within +-4.0 there (2 integer bits). With the SC202CS tuning that
 * esp_cam_sensor ships, the product is above 4.0 for almost every light except
 * ~3800-4600 K (indoor ~3000 K: blue entry ~6; daylight: red entry ~4.1-4.8).
 * esp_isp_ccm_configure() then refuses the whole matrix ("ISP_CCM: Matrix[2][2]
 * value 6.2 is out of range"), the ISP keeps the identity or an old matrix, and
 * the picture shows the sensor's raw green cast.
 *
 * The cure (no managed component is edited): the linker sends esp_video's calls
 * of esp_isp_ccm_configure() here first (-Wl,--wrap, see CMakeLists.txt). A
 * matrix that fits goes through unchanged. One that does not is brought into
 * range without losing white balance:
 *   1. The raw colour the matrix maps to grey is w = F^-1 (1,1,1); the pure
 *      white-balance matrix D = diag(1/w) maps it to grey too. Blending
 *      E = D + a (F - D) keeps grey grey for any a: only colour saturation
 *      (the CCM's colour correction) is reduced as a goes down from 1.
 *   2. Scaling E by s < 1 keeps every colour exactly, only darker (auto
 *      exposure measures before the CCM, so it does not make up for it).
 * Both are mixed: up to CONFIG_TAB5_CAMERA_CCM_MIN_SCALE percent of brightness
 * is given up first, the rest of the reduction is done with saturation. With
 * the default 80 %: daylight keeps full colour (s 0.82-0.97), ~3000 K indoor
 * light gets a 0.8 / s 0.8, warm 2300 K bulbs mostly white balance only.
 *
 * On P4 v3.x the ISP has its own gain stage and a +-16 range: the matrix
 * always fits and this code only counts calls.
 */
#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "driver/isp_ccm.h"
#include "hal/isp_ll.h"
#include "sdkconfig.h"
#include "cam_internal.h"

static const char *TAG = "tab5_ccm";

#define LIMIT ((float)(1 << ISP_LL_CCM_MATRIX_INT_BITS) * 0.995f)   /* a little below the edge */

esp_err_t __real_esp_isp_ccm_configure(isp_proc_handle_t proc, const esp_isp_ccm_config_t *cfg);

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static cam_ccm_stats_t s_st = {
#if CONFIG_TAB5_CAMERA_CCM_FIT
    .fit_on = true,
#endif
    .min_scale_pct = CONFIG_TAB5_CAMERA_CCM_MIN_SCALE,
    .alpha = 1.0f,
    .scale = 1.0f,
};
static bool s_logged;

static float max_abs(const float m[3][3])
{
    float mx = 0;
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            mx = fmaxf(mx, fabsf(m[i][j]));
        }
    }
    return mx;
}

/* w = F^-1 (1,1,1): the raw colour that F turns into grey. false if F is singular. */
static bool neutral_of(const float F[3][3], float w[3])
{
    float a = F[0][0], b = F[0][1], c = F[0][2];
    float d = F[1][0], e = F[1][1], f = F[1][2];
    float g = F[2][0], h = F[2][1], i = F[2][2];
    float A = e * i - f * h, B = f * g - d * i, C = d * h - e * g;
    float det = a * A + b * B + c * C;
    if (fabsf(det) < 1e-6f) {
        return false;
    }
    /* rows of the inverse, each summed (inverse times (1,1,1)) */
    w[0] = (A + (c * h - b * i) + (b * f - c * e)) / det;
    w[1] = (B + (a * i - c * g) + (c * d - a * f)) / det;
    w[2] = (C + (b * g - a * h) + (a * e - b * d)) / det;
    return true;
}

/* Bring F into +-limit; returns blend a and scale s used (out = s * (D + a (F - D))). */
static void fit(const float F[3][3], float out[3][3], float limit, float min_scale, float *pa, float *ps)
{
    float D[3][3] = { 0 };
    float w[3];
    float a = 1.0f;
    bool have_d = neutral_of(F, w) && w[0] > 0.05f && w[1] > 0.05f && w[2] > 0.05f;
    if (have_d) {
        for (int k = 0; k < 3; k++) {
            D[k][k] = 1.0f / w[k];
        }
        /* largest a with every |entry| <= limit / min_scale (the rest is done by scaling) */
        float t = min_scale > 0.01f ? limit / min_scale : INFINITY;
        if (max_abs(D) >= t) {
            a = 0.0f;
        } else {
            for (int i = 0; i < 3; i++) {
                for (int j = 0; j < 3; j++) {
                    float f = F[i][j], d = D[i][j];
                    if (f > t) {
                        a = fminf(a, (t - d) / (f - d));
                    } else if (f < -t) {
                        a = fminf(a, (-t - d) / (f - d));
                    }
                }
            }
            a = fmaxf(a, 0.0f);
        }
    }
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            out[i][j] = have_d ? D[i][j] + a * (F[i][j] - D[i][j]) : F[i][j];
        }
    }
    float mx = max_abs(out);
    float s = mx > limit ? limit / mx : 1.0f;
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            out[i][j] = fmaxf(-limit, fminf(limit, out[i][j] * s));   /* rounding guard */
        }
    }
    *pa = have_d ? a : 1.0f;
    *ps = s;
}

esp_err_t __wrap_esp_isp_ccm_configure(isp_proc_handle_t proc, const esp_isp_ccm_config_t *cfg)
{
    if (!cfg) {
        return __real_esp_isp_ccm_configure(proc, cfg);
    }
    taskENTER_CRITICAL(&s_mux);
    bool on = s_st.fit_on;
    float min_scale = s_st.min_scale_pct / 100.0f;
    taskEXIT_CRITICAL(&s_mux);

    float limit = LIMIT;
    float in_max = max_abs(cfg->matrix);
    esp_isp_ccm_config_t c = *cfg;
    float a = 1.0f, s = 1.0f;
    bool over = in_max > (float)(1 << ISP_LL_CCM_MATRIX_INT_BITS);
    if (on && in_max > limit) {
        fit(cfg->matrix, c.matrix, limit, min_scale, &a, &s);
    }
    esp_err_t err = __real_esp_isp_ccm_configure(proc, &c);

    taskENTER_CRITICAL(&s_mux);
    s_st.calls++;
    if (over) {
        s_st.over++;
    }
    if (on && in_max > limit) {
        s_st.fitted++;
    }
    if (err != ESP_OK) {
        s_st.rejected++;
    } else {
        memcpy(s_st.applied, c.matrix, sizeof(s_st.applied));
        s_st.alpha = a;
        s_st.scale = s;
    }
    s_st.last_err = err;
    memcpy(s_st.requested, cfg->matrix, sizeof(s_st.requested));
    s_st.requested_max = in_max;
    if (in_max > s_st.worst_max) {
        s_st.worst_max = in_max;
    }
    taskEXIT_CRITICAL(&s_mux);

    if (on && in_max > limit && !s_logged) {
        s_logged = true;
        ESP_LOGI(TAG, "colour matrix entry %.2f is beyond the ISP limit %.1f: fitted (saturation %.2f, brightness %.2f); "
                 "`cam stats` shows more", in_max, (double)(1 << ISP_LL_CCM_MATRIX_INT_BITS), a, s);
    }
    return err;
}

void cam_ccm_get_stats(cam_ccm_stats_t *out)
{
    taskENTER_CRITICAL(&s_mux);
    *out = s_st;
    taskEXIT_CRITICAL(&s_mux);
    out->limit = (float)(1 << ISP_LL_CCM_MATRIX_INT_BITS);
}

void cam_ccm_set(bool fit_on, int min_scale_pct)
{
    if (min_scale_pct < 0) {
        min_scale_pct = 0;
    }
    if (min_scale_pct > 100) {
        min_scale_pct = 100;
    }
    taskENTER_CRITICAL(&s_mux);
    s_st.fit_on = fit_on;
    s_st.min_scale_pct = min_scale_pct;
    taskEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "colour matrix fitting %s, min brightness %d %%", fit_on ? "on" : "off (driver default)", min_scale_pct);
}

void cam_ccm_reset_counts(void)
{
    taskENTER_CRITICAL(&s_mux);
    s_st.calls = s_st.over = s_st.fitted = s_st.rejected = 0;
    s_st.worst_max = 0;
    taskEXIT_CRITICAL(&s_mux);
}

/* ---- what the auto white balance sees (for `cam stats`) -----------------------
 * esp_video's call of the IPA (esp_ipa_pipeline_process) also goes through here
 * (-Wl,--wrap, CMakeLists.txt). We only copy a few numbers: the AWB white-patch
 * statistics (count and raw R:G:B of the patches, measured before the colour
 * matrix) and the gains / exposure the IPA answers with. Nothing is changed. */
#include "esp_ipa.h"

esp_err_t __real_esp_ipa_pipeline_process(esp_ipa_pipeline_handle_t h, const esp_ipa_stats_t *stats,
                                          const esp_ipa_sensor_t *sensor, esp_ipa_metadata_t *md);

static cam_ipa_seen_t s_ipa;
static bool s_awb_patch;            /* test mode: gains straight from the white patches */
static float s_patch_r = 1.0f, s_patch_b = 1.0f;

esp_err_t __wrap_esp_ipa_pipeline_process(esp_ipa_pipeline_handle_t h, const esp_ipa_stats_t *stats,
                                          const esp_ipa_sensor_t *sensor, esp_ipa_metadata_t *md)
{
    esp_err_t err = __real_esp_ipa_pipeline_process(h, stats, sensor, md);
    taskENTER_CRITICAL(&s_mux);
    s_ipa.runs++;
    if (stats && (stats->flags & IPA_STATS_FLAGS_AWB)) {
        const esp_ipa_stats_awb_t *a = &stats->awb_stats[0];
        s_ipa.awb_counted = a->counted;
        s_ipa.awb_rg = a->sum_g ? (float)a->sum_r / a->sum_g : 0;
        s_ipa.awb_bg = a->sum_g ? (float)a->sum_b / a->sum_g : 0;
        s_ipa.awb_g = a->counted ? (float)a->sum_g / a->counted : 0;
    }
    if (md && s_awb_patch && stats && (stats->flags & IPA_STATS_FLAGS_AWB) && s_ipa.awb_counted >= 1200 &&
            s_ipa.awb_rg > 0.05f && s_ipa.awb_bg > 0.05f) {
        /* Test mode (`cam awb patch`): white balance = inverse of the white patches' raw
         * colour, instead of the IPA's estimate (which it moves onto the black-body
         * curve). Shows whether the rest of the chain (colour matrix + fitting) turns
         * that surface neutral. Smoothed, gains kept in 1..3.5. */
        float r = fminf(3.5f, fmaxf(1.0f, 1.0f / s_ipa.awb_rg));
        float b = fminf(3.5f, fmaxf(1.0f, 1.0f / s_ipa.awb_bg));
        s_patch_r += 0.2f * (r - s_patch_r);
        s_patch_b += 0.2f * (b - s_patch_b);
        md->red_gain = s_patch_r;
        md->blue_gain = s_patch_b;
        md->flags |= IPA_METADATA_FLAGS_RG | IPA_METADATA_FLAGS_BG;
    }
    if (md) {
        if (md->flags & IPA_METADATA_FLAGS_RG) {
            s_ipa.red_gain = md->red_gain;
            s_ipa.gain_updates++;
        }
        if (md->flags & IPA_METADATA_FLAGS_BG) {
            s_ipa.blue_gain = md->blue_gain;
        }
        if (md->flags & IPA_METADATA_FLAGS_ET) {
            s_ipa.exposure_us = md->exposure;
        }
        if (md->flags & IPA_METADATA_FLAGS_GN) {
            s_ipa.sensor_gain = md->gain;
        }
    }
    taskEXIT_CRITICAL(&s_mux);
    return err;
}

void cam_ipa_get_seen(cam_ipa_seen_t *out)
{
    taskENTER_CRITICAL(&s_mux);
    *out = s_ipa;
    taskEXIT_CRITICAL(&s_mux);
}

void cam_awb_set_patch(bool on)
{
    taskENTER_CRITICAL(&s_mux);
    s_awb_patch = on;
    taskEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "white balance from %s", on ? "the white patches directly (test mode)" : "the IPA (normal)");
}

bool cam_awb_get_patch(void)
{
    return s_awb_patch;
}
