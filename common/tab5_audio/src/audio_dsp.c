/*
 * Small signal tools: level in dBFS, spectrum (FFT), peak frequency, WAV parsing.
 * Plain C, no extra library, fast enough for a 4096-point spectrum many times a
 * second on the ESP32-P4.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "tab5_audio.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

float tab5_audio_rms_dbfs(const int16_t *x, int n)
{
    if (n <= 0) {
        return -90.0f;
    }
    double acc = 0;
    for (int i = 0; i < n; i++) {
        acc += (double)x[i] * x[i];
    }
    double rms = sqrt(acc / n) / 32768.0;
    /* +3 dB so that a full-scale sine (rms 0.707) reads 0 dBFS */
    float db = rms > 1e-5 ? (float)(20.0 * log10(rms) + 3.0103) : -90.0f;
    return db < -90.0f ? -90.0f : db;
}

float tab5_audio_peak_dbfs(const int16_t *x, int n)
{
    int peak = 0;
    for (int i = 0; i < n; i++) {
        int a = x[i] < 0 ? -x[i] : x[i];
        if (a > peak) {
            peak = a;
        }
    }
    float db = peak > 0 ? 20.0f * log10f(peak / 32768.0f) : -90.0f;
    return db < -90.0f ? -90.0f : db;
}

/* In-place iterative radix-2 complex FFT; re/im of length n (power of two). */
static void fft(float *re, float *im, int n)
{
    for (int i = 1, j = 0; i < n; i++) {           /* bit reversal */
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) {
            j ^= bit;
        }
        j ^= bit;
        if (i < j) {
            float t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (int len = 2; len <= n; len <<= 1) {
        double ang = -2.0 * M_PI / len;
        float wr = (float)cos(ang), wi = (float)sin(ang);
        for (int i = 0; i < n; i += len) {
            float cr = 1.0f, ci = 0.0f;
            for (int k = 0; k < len / 2; k++) {
                int a = i + k, b = i + k + len / 2;
                float tr = re[b] * cr - im[b] * ci;
                float ti = re[b] * ci + im[b] * cr;
                re[b] = re[a] - tr;
                im[b] = im[a] - ti;
                re[a] += tr;
                im[a] += ti;
                float ncr = cr * wr - ci * wi;
                ci = cr * wi + ci * wr;
                cr = ncr;
            }
        }
    }
}

esp_err_t tab5_audio_spectrum(const int16_t *x, int n, float *out_db)
{
    if (n < 64 || n > 4096 || (n & (n - 1)) || !x || !out_db) {
        return ESP_ERR_INVALID_ARG;
    }
    float *re = heap_caps_malloc(n * 2 * sizeof(float), n >= 1024 ? MALLOC_CAP_SPIRAM : MALLOC_CAP_DEFAULT);
    if (!re) {
        return ESP_ERR_NO_MEM;
    }
    float *im = re + n;
    for (int i = 0; i < n; i++) {
        float w = 0.5f - 0.5f * cosf(2.0f * (float)M_PI * i / (n - 1));   /* Hann */
        re[i] = x[i] / 32768.0f * w;
        im[i] = 0.0f;
    }
    fft(re, im, n);
    /* Hann window has coherent gain 0.5; a sine of amplitude A gives |X| = A*n/4 */
    const float scale = 4.0f / n;
    for (int k = 0; k < n / 2; k++) {
        float m = sqrtf(re[k] * re[k] + im[k] * im[k]) * scale;
        float db = m > 3e-5f ? 20.0f * log10f(m) : -90.0f;
        out_db[k] = db < -90.0f ? -90.0f : db;
    }
    free(re);
    return ESP_OK;
}

float tab5_audio_peak_hz(const float *spec, int n, int rate, float min_hz, float *db)
{
    int bins = n / 2;
    int k0 = (int)(min_hz * n / rate) + 1;
    if (k0 < 1) {
        k0 = 1;
    }
    int best = k0;
    for (int k = k0; k < bins - 1; k++) {
        if (spec[k] > spec[best]) {
            best = k;
        }
    }
    float off = 0;
    if (best > 0 && best < bins - 1) {           /* parabolic interpolation on dB */
        float a = spec[best - 1], b = spec[best], c = spec[best + 1];
        float d = a - 2 * b + c;
        if (d < 0) {
            off = 0.5f * (a - c) / d;
        }
    }
    if (db) {
        *db = spec[best];
    }
    return (best + off) * rate / (float)n;
}

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16(const uint8_t *p) { return p[0] | p[1] << 8; }

esp_err_t tab5_audio_wav_parse(const void *wav, size_t len, tab5_wav_info_t *info)
{
    const uint8_t *p = wav;
    if (!p || len < 44 || memcmp(p, "RIFF", 4) || memcmp(p + 8, "WAVE", 4)) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(info, 0, sizeof(*info));
    size_t off = 12;
    bool fmt_ok = false;
    while (off + 8 <= len) {
        uint32_t sz = rd32(p + off + 4);
        const uint8_t *c = p + off + 8;
        if (!memcmp(p + off, "fmt ", 4) && sz >= 16 && off + 8 + 16 <= len) {
            uint16_t fmt = rd16(c);
            info->channels = rd16(c + 2);
            info->rate = (int)rd32(c + 4);
            info->bits = rd16(c + 14);
            fmt_ok = (fmt == 1 || fmt == 0xFFFE) && (info->bits == 8 || info->bits == 16) &&
                     (info->channels == 1 || info->channels == 2) && info->rate >= 4000 && info->rate <= 48000;
        } else if (!memcmp(p + off, "data", 4)) {
            if (!fmt_ok) {
                return ESP_ERR_NOT_SUPPORTED;
            }
            size_t avail = len - (off + 8);
            if (sz > avail) {
                sz = avail;       /* truncated file / streaming header: use what is there */
            }
            info->data = c;
            info->frames = sz / (info->channels * info->bits / 8);
            return info->frames ? ESP_OK : ESP_ERR_INVALID_SIZE;
        }
        off += 8 + sz + (sz & 1);
    }
    return fmt_ok ? ESP_ERR_INVALID_SIZE : ESP_ERR_NOT_SUPPORTED;
}

static void wr32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static void wr16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }

void tab5_audio_wav_header(uint8_t h[44], size_t samples, int rate)
{
    uint32_t data = samples * 2;
    memcpy(h, "RIFF", 4); wr32(h + 4, 36 + data); memcpy(h + 8, "WAVEfmt ", 8);
    wr32(h + 16, 16); wr16(h + 20, 1); wr16(h + 22, 1); wr32(h + 24, rate);
    wr32(h + 28, rate * 2); wr16(h + 32, 2); wr16(h + 34, 16);
    memcpy(h + 36, "data", 4); wr32(h + 40, data);
}
