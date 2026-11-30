/*
 * tab5_audio engine.
 *
 * One task owns the I2S bus (48 kHz, 16 bit, 2 slots, shared by the ES7210
 * microphone ADC and the ES8388 speaker codec). Every 10 ms it:
 *   1. reads 480 stereo frames from the microphones (this call paces the loop),
 *   2. averages the two microphones, removes DC, low-passes and keeps every 3rd
 *      sample -> 160 samples at 16 kHz into the "real" ring buffer,
 *   3. puts the same samples (or an injected test signal) into the "out" ring
 *      buffer that tab5_audio_mic_read() serves,
 *   4. mixes all playing sounds into 480 frames and writes them to the speaker
 *      (silence when nothing plays: the I2S DMA would otherwise repeat old data).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "bsp/m5stack_tab5.h"
#include "esp_codec_dev.h"
#include "driver/i2c_master.h"
#include "tab5.h"
#include "audio_internal.h"

static const char *TAG = "tab5_audio";

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define BLOCK        480                       /* frames per 10 ms at 48 kHz */
#define DECIM        (AUDIO_I2S_RATE / TAB5_AUDIO_RATE)   /* 3 */
#define OUT_BLOCK    (BLOCK / DECIM)           /* 160 samples at 16 kHz */
#define RING         32768                     /* samples, power of two (~2 s) */
#define RING_MASK    (RING - 1)
#define FIR_TAPS     31
#define WINDOW_BLOCKS 50                       /* stats window 0.5 s */
#define CLIP_LEVEL   32000

typedef struct {
    int16_t *buf;
    volatile uint32_t wr;                      /* total samples written */
} ring_t;

typedef enum { V_FREE, V_PCM, V_TONE } vkind_t;

typedef struct {
    vkind_t kind;
    int id;
    /* PCM */
    const int16_t *pcm;
    void *owned;                               /* freed when the sound ends */
    uint32_t frames;
    uint8_t channels;
    bool loop;
    uint64_t pos;                              /* 32.16 fixed point, in frames */
    uint32_t step;                             /* 16.16 */
    /* tone */
    tab5_wave_t wave;
    float phase, f0, f1, amp;
    uint32_t n, total, delay, attack, release;
} voice_t;

static struct {
    SemaphoreHandle_t ref_mtx;                 /* start/stop */
    SemaphoreHandle_t mtx;                     /* voices, injection, stats */
    SemaphoreHandle_t done;                    /* task exited */
    int ref;
    volatile bool running, quit;
    esp_codec_dev_handle_t spk, mic;
    volatile bool mic_open;                    /* false: speaker-only (start_speaker, or no ES7210) */
    int volume;
    float gain_db;
    int16_t *rx, *tx;
    int32_t *mix;
    ring_t real, out;
    /* mic filter state */
    float fir[FIR_TAPS];
    float hist[FIR_TAPS];
    int hp, phase;
    float dc_x, dc_y;
    /* voices */
    voice_t v[TAB5_AUDIO_MAX_SOUNDS];
    int next_id;
    uint32_t rng;
    /* injection */
    inj_kind_t inj;
    float inj_hz, inj_amp, inj_phase;
    int16_t *inj_buf;
    size_t inj_n, inj_pos;
    char inj_name[48];
    /* stats */
    audio_stats_t st;
    int win_blocks;
    int win_peak[2], win_out_peak;
    double win_sq[2], win_out_sq;
} s = { .volume = 60, .gain_db = 30.0f };

static void lock(void) { xSemaphoreTake(s.mtx, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s.mtx); }

static uint32_t rnd(void)
{
    s.rng ^= s.rng << 13;
    s.rng ^= s.rng >> 17;
    s.rng ^= s.rng << 5;
    return s.rng;
}

static float db_of(double lin)
{
    return lin > 3.2e-5 ? (float)(20.0 * log10(lin)) : -90.0f;
}

/* ---------------------------------------------------------------- microphones */

static void ring_push(ring_t *r, const int16_t *x, int n)
{
    uint32_t w = r->wr;
    for (int i = 0; i < n; i++) {
        r->buf[(w + i) & RING_MASK] = x[i];
    }
    r->wr = w + n;                             /* publish after the data */
}

static void inject_block(int16_t *out, int n)
{
    switch (s.inj) {
    case INJ_SILENCE:
        memset(out, 0, n * 2);
        break;
    case INJ_TONE:
        for (int i = 0; i < n; i++) {
            out[i] = (int16_t)lrintf(s.inj_amp * sinf(2.0f * (float)M_PI * s.inj_phase));
            s.inj_phase += s.inj_hz / TAB5_AUDIO_RATE;
            if (s.inj_phase >= 1.0f) {
                s.inj_phase -= 1.0f;
            }
        }
        break;
    case INJ_NOISE:
        for (int i = 0; i < n; i++) {
            out[i] = (int16_t)(((int32_t)(rnd() & 0xFFFF) - 32768) * s.inj_amp / 32768.0f);
        }
        break;
    case INJ_WAV:
        for (int i = 0; i < n; i++) {
            out[i] = s.inj_buf[s.inj_pos++];
            if (s.inj_pos >= s.inj_n) {
                s.inj_pos = 0;
            }
        }
        break;
    default:
        break;
    }
}

static void process_mic(void)
{
    int16_t out[OUT_BLOCK];
    int o = 0;
    for (int i = 0; i < BLOCK; i++) {
        int l = s.rx[2 * i], r = s.rx[2 * i + 1];
        int al = l < 0 ? -l : l, ar = r < 0 ? -r : r;
        if (al > s.win_peak[0]) s.win_peak[0] = al;
        if (ar > s.win_peak[1]) s.win_peak[1] = ar;
        if (al >= CLIP_LEVEL) s.st.clipped[0]++;
        if (ar >= CLIP_LEVEL) s.st.clipped[1]++;
        s.win_sq[0] += (double)l * l;
        s.win_sq[1] += (double)r * r;

        float m = 0.5f * (l + r);
        float y = m - s.dc_x + 0.99738f * s.dc_y;      /* DC blocker, ~20 Hz */
        s.dc_x = m;
        s.dc_y = y;
        s.hist[s.hp] = y;
        s.hp = (s.hp + 1) % FIR_TAPS;
        if (++s.phase == DECIM) {
            s.phase = 0;
            float acc = 0;
            int k = s.hp;
            for (int j = 0; j < FIR_TAPS; j++) {
                acc += s.fir[j] * s.hist[k];
                k = (k + 1 == FIR_TAPS) ? 0 : k + 1;
            }
            int v = (int)lrintf(acc);
            out[o++] = v > 32767 ? 32767 : v < -32768 ? -32768 : v;
        }
    }
    ring_push(&s.real, out, OUT_BLOCK);

    lock();
    if (s.inj != INJ_NONE) {
        inject_block(out, OUT_BLOCK);
    }
    unlock();
    for (int i = 0; i < OUT_BLOCK; i++) {
        int a = out[i] < 0 ? -out[i] : out[i];
        if (a > s.win_out_peak) s.win_out_peak = a;
        s.win_out_sq += (double)out[i] * out[i];
    }
    ring_push(&s.out, out, OUT_BLOCK);

    s.st.blocks++;
    if (++s.win_blocks == WINDOW_BLOCKS) {
        lock();
        for (int c = 0; c < 2; c++) {
            s.st.mic_peak_db[c] = db_of(s.win_peak[c] / 32768.0);
            s.st.mic_rms_db[c] = db_of(sqrt(s.win_sq[c] / (BLOCK * WINDOW_BLOCKS)) / 32768.0) + 3.01f;
            if (s.st.mic_peak_db[c] > s.st.max_peak_db[c]) s.st.max_peak_db[c] = s.st.mic_peak_db[c];
            s.win_peak[c] = 0;
            s.win_sq[c] = 0;
        }
        s.st.out_peak_db = db_of(s.win_out_peak / 32768.0);
        s.st.out_rms_db = db_of(sqrt(s.win_out_sq / (OUT_BLOCK * WINDOW_BLOCKS)) / 32768.0) + 3.01f;
        s.win_out_peak = 0;
        s.win_out_sq = 0;
        s.win_blocks = 0;
        unlock();
    }
}

static void fir_design(void)
{
    const double fc = 7000.0 / AUDIO_I2S_RATE;    /* cutoff, cycles per sample */
    double sum = 0;
    for (int i = 0; i < FIR_TAPS; i++) {
        int k = i - FIR_TAPS / 2;
        double h = k == 0 ? 2 * fc : sin(2 * M_PI * fc * k) / (M_PI * k);
        double w = 0.42 - 0.5 * cos(2 * M_PI * i / (FIR_TAPS - 1)) + 0.08 * cos(4 * M_PI * i / (FIR_TAPS - 1));
        s.fir[i] = (float)(h * w);
        sum += s.fir[i];
    }
    for (int i = 0; i < FIR_TAPS; i++) {
        s.fir[i] /= (float)sum;
    }
}

/* ---------------------------------------------------------------- speaker */

static void voice_free(voice_t *v)
{
    free(v->owned);
    memset(v, 0, sizeof(*v));
}

static float wave_value(voice_t *v)
{
    float p = v->phase;
    switch (v->wave) {
    case TAB5_WAVE_SQUARE:   return p < 0.5f ? 0.7f : -0.7f;      /* square sounds louder: tame it */
    case TAB5_WAVE_TRIANGLE: return p < 0.5f ? 4 * p - 1 : 3 - 4 * p;
    case TAB5_WAVE_SAW:      return 0.8f * (2 * p - 1);
    case TAB5_WAVE_NOISE:    return ((int32_t)(rnd() & 0xFFFF) - 32768) / 32768.0f;
    default:                 return sinf(2.0f * (float)M_PI * p);
    }
}

static void mix_voice(voice_t *v)
{
    for (int i = 0; i < BLOCK && v->kind != V_FREE; i++) {
        if (v->kind == V_TONE) {
            if (v->delay) {
                v->delay--;
                continue;
            }
            float env = 1.0f;
            if (v->n < v->attack) {
                env = (float)v->n / v->attack;
            }
            uint32_t left = v->total - v->n;
            if (left < v->release) {
                env = fminf(env, (float)left / v->release);
            }
            float f = v->f0 + (v->f1 - v->f0) * ((float)v->n / v->total);
            s.mix[i] += (int32_t)(v->amp * env * wave_value(v));
            v->phase += f / AUDIO_I2S_RATE;
            if (v->phase >= 1.0f) {
                v->phase -= 1.0f;
            }
            if (++v->n >= v->total) {
                voice_free(v);
            }
        } else {
            uint32_t idx = (uint32_t)(v->pos >> 16);
            if (idx >= v->frames) {
                if (v->loop) {
                    v->pos -= (uint64_t)v->frames << 16;
                    idx = (uint32_t)(v->pos >> 16);
                } else {
                    voice_free(v);
                    break;
                }
            }
            uint32_t nx = idx + 1 < v->frames ? idx + 1 : (v->loop ? 0 : idx);
            int32_t a, b;
            if (v->channels == 2) {
                a = (v->pcm[2 * idx] + v->pcm[2 * idx + 1]) / 2;
                b = (v->pcm[2 * nx] + v->pcm[2 * nx + 1]) / 2;
            } else {
                a = v->pcm[idx];
                b = v->pcm[nx];
            }
            int32_t frac = (int32_t)(v->pos & 0xFFFF);
            s.mix[i] += a + (((b - a) * frac) >> 16);
            v->pos += v->step;
        }
    }
}

static void mix_block(void)
{
    memset(s.mix, 0, BLOCK * sizeof(int32_t));
    lock();
    for (int k = 0; k < TAB5_AUDIO_MAX_SOUNDS; k++) {
        if (s.v[k].kind != V_FREE) {
            mix_voice(&s.v[k]);
        }
    }
    unlock();
    for (int i = 0; i < BLOCK; i++) {
        int32_t x = s.mix[i];
        int16_t y = x > 32767 ? 32767 : x < -32768 ? -32768 : (int16_t)x;
        s.tx[2 * i] = y;
        s.tx[2 * i + 1] = y;
    }
}

/* ---------------------------------------------------------------- task */

static void audio_task(void *arg)
{
    while (!s.quit) {
        if (s.mic_open) {
            int r = esp_codec_dev_read(s.mic, s.rx, BLOCK * 4);
            if (r != ESP_CODEC_DEV_OK) {
                s.st.io_errors++;
                memset(s.rx, 0, BLOCK * 4);
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        } else {
            memset(s.rx, 0, BLOCK * 4);              /* speaker only: the write below paces the loop */
        }
        process_mic();
        mix_block();
        if (esp_codec_dev_write(s.spk, s.tx, BLOCK * 4) != ESP_CODEC_DEV_OK) {
            s.st.io_errors++;
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    xSemaphoreGive(s.done);
    vTaskDelete(NULL);
}

/* Same format both ways: the two codecs share one I2S clock. */
static esp_codec_dev_sample_info_t s_fs = {
    .bits_per_sample = 16, .channel = 2, .channel_mask = 0, .sample_rate = AUDIO_I2S_RATE,
};

/* The ES7210 microphone ADC (I2C 0x40) sometimes does not answer right after
 * power-up / while the touch chip is polled (seen when a game started audio at
 * boot: "ES7210 open fail", then a BSP assert). So: probe it first, with the
 * display lock held (the LVGL task polls touch on the same bus), and retry.
 * The BSP has no "delete" for codec devices: create them once per boot. */
static bool create_mic(int tries)
{
    for (int i = 0; i < tries && !s.mic; i++) {
        if (i) {
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        tab5_lock(-1);
        bool there = i2c_master_probe(bsp_i2c_get_handle(), 0x40, 50) == ESP_OK;
        if (there) {
            s.mic = bsp_audio_codec_microphone_init();
        }
        tab5_unlock();
        if (!s.mic) {
            ESP_LOGW(TAG, "microphone ADC (ES7210) %s, try %d of %d", there ? "init failed" : "not answering",
                     i + 1, tries);
        }
    }
    return s.mic != NULL;
}

static bool open_mic(int tries)
{
    if (!create_mic(tries)) {
        return false;
    }
    for (int i = 0; i < tries; i++) {
        if (i) {
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        tab5_lock(-1);
        int r = esp_codec_dev_open(s.mic, &s_fs);
        tab5_unlock();
        if (r == ESP_CODEC_DEV_OK) {
            esp_codec_dev_set_in_gain(s.mic, s.gain_db);
            s.mic_open = true;
            return true;
        }
        ESP_LOGW(TAG, "microphone open failed, try %d of %d", i + 1, tries);
    }
    return false;
}

static bool open_speaker(void)
{
    if (!s.spk) {
        tab5_lock(-1);
        s.spk = bsp_audio_codec_speaker_init();
        tab5_unlock();
        if (!s.spk) {
            ESP_LOGE(TAG, "speaker codec (ES8388) init failed");
            return false;
        }
    } else {
        bsp_feature_enable(BSP_FEATURE_SPEAKER, true);      /* amplifier on */
    }
    tab5_lock(-1);
    int r = esp_codec_dev_open(s.spk, &s_fs);
    tab5_unlock();
    if (r != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "speaker open failed");
        bsp_feature_enable(BSP_FEATURE_SPEAKER, false);
        return false;
    }
    esp_codec_dev_set_out_vol(s.spk, s.volume);
    return true;
}

static void close_devices(void)
{
    if (s.mic_open) {
        esp_codec_dev_close(s.mic);
        s.mic_open = false;
    }
    esp_codec_dev_close(s.spk);
    bsp_feature_enable(BSP_FEATURE_SPEAKER, false);      /* amplifier off */
}

static bool start_task(void)
{
    s.quit = false;
    if (xTaskCreatePinnedToCore(audio_task, "tab5_audio", 4096, NULL, 7, NULL, 1) != pdPASS) {
        return false;
    }
    s.running = true;
    return true;
}

static void stop_task(void)
{
    s.quit = true;
    xSemaphoreTake(s.done, portMAX_DELAY);
    s.running = false;
}

static esp_err_t start_common(bool need_mic)
{
    xSemaphoreTake(s.ref_mtx, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (s.ref > 0) {
        if (need_mic && !s.mic_open) {
            /* running speaker-only: add the microphones (task paused meanwhile) */
            stop_task();
            bool ok = open_mic(3);
            if (!start_task()) {
                err = ESP_ERR_NO_MEM;
            } else if (!ok) {
                err = ESP_ERR_NOT_FOUND;
            }
        }
        if (err == ESP_OK) {
            s.ref++;
        }
        xSemaphoreGive(s.ref_mtx);
        return err;
    }
    if (!s.real.buf) {
        /* Kept for the whole boot: a reader in another task may still look at
         * them right after the last stop(). 2 x 64 KB of PSRAM. */
        s.real.buf = heap_caps_calloc(RING, 2, MALLOC_CAP_SPIRAM);
        s.out.buf = heap_caps_calloc(RING, 2, MALLOC_CAP_SPIRAM);
        s.rx = heap_caps_malloc(BLOCK * 4, MALLOC_CAP_SPIRAM);
        s.tx = heap_caps_malloc(BLOCK * 4, MALLOC_CAP_SPIRAM);
        s.mix = heap_caps_malloc(BLOCK * 4, MALLOC_CAP_SPIRAM);
        fir_design();
        s.rng = esp_random() | 1;
    }
    if (!s.real.buf || !s.out.buf || !s.rx || !s.tx || !s.mix) {
        err = ESP_ERR_NO_MEM;
    } else if (!open_speaker()) {
        err = ESP_FAIL;
    } else if (!open_mic(need_mic ? 3 : 1) && need_mic) {
        ESP_LOGE(TAG, "microphones not available (ES7210 did not answer)");
        close_devices();
        err = ESP_ERR_NOT_FOUND;
    } else {
        memset(s.hist, 0, sizeof(s.hist));
        s.hp = s.phase = 0;
        s.dc_x = s.dc_y = 0;
        s.st.blocks = 0;
        if (!start_task()) {
            close_devices();
            err = ESP_ERR_NO_MEM;
        } else {
            s.ref = 1;
            ESP_LOGI(TAG, "started: %s, volume %d, mic gain %.1f dB",
                     s.mic_open ? "speaker + microphones (16 kHz mono)" : "speaker only", s.volume, s.gain_db);
        }
    }
    xSemaphoreGive(s.ref_mtx);
    return err;
}

esp_err_t tab5_audio_start(void)
{
    return start_common(true);
}

esp_err_t tab5_audio_start_speaker(void)
{
    return start_common(false);
}

void tab5_audio_stop(void)
{
    xSemaphoreTake(s.ref_mtx, portMAX_DELAY);
    if (s.ref > 0 && --s.ref == 0) {
        stop_task();
        lock();
        for (int k = 0; k < TAB5_AUDIO_MAX_SOUNDS; k++) {
            if (s.v[k].kind != V_FREE) {
                voice_free(&s.v[k]);
            }
        }
        unlock();
        close_devices();
        ESP_LOGI(TAG, "stopped");
    }
    xSemaphoreGive(s.ref_mtx);
}

bool tab5_audio_mic_ok(void) { return s.mic_open; }
bool tab5_audio_running(void) { return s.running; }
int audio_ref_count(void) { return s.ref; }

/* ---------------------------------------------------------------- readers */

static void ring_begin(ring_t *r, tab5_audio_mic_t *m)
{
    m->pos = r->wr;
    m->dropped = 0;
}

static int ring_read(ring_t *r, tab5_audio_mic_t *m, int16_t *buf, int max, int timeout_ms)
{
    if (max <= 0 || !r->buf) {
        return 0;
    }
    TickType_t t0 = xTaskGetTickCount();
    for (;;) {
        uint32_t avail = r->wr - m->pos;
        if (avail > RING - 4 * OUT_BLOCK) {               /* reader fell behind: skip ahead */
            uint32_t skip = avail - RING / 2;
            m->pos += skip;
            m->dropped += skip;
            avail = RING / 2;
        }
        if ((int)avail >= max || timeout_ms <= 0 ||
            (xTaskGetTickCount() - t0) >= pdMS_TO_TICKS(timeout_ms)) {
            int n = (int)avail < max ? (int)avail : max;
            for (int i = 0; i < n; i++) {
                buf[i] = r->buf[(m->pos + i) & RING_MASK];
            }
            m->pos += n;
            return n;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

void tab5_audio_mic_begin(tab5_audio_mic_t *m) { ring_begin(&s.out, m); }
int tab5_audio_mic_read(tab5_audio_mic_t *m, int16_t *buf, int max, int timeout_ms)
{
    return ring_read(&s.out, m, buf, max, timeout_ms);
}
int tab5_audio_mic_available(const tab5_audio_mic_t *m)
{
    uint32_t a = s.out.wr - m->pos;
    return a > RING ? RING / 2 : (int)a;
}
void audio_real_begin(tab5_audio_mic_t *m) { ring_begin(&s.real, m); }
int audio_real_read(tab5_audio_mic_t *m, int16_t *buf, int max, int timeout_ms)
{
    return ring_read(&s.real, m, buf, max, timeout_ms);
}

void tab5_audio_set_mic_gain(float db)
{
    s.gain_db = db < 0 ? 0 : db > 37.5f ? 37.5f : db;
    if (s.running && s.mic_open) {
        esp_codec_dev_set_in_gain(s.mic, s.gain_db);
    }
}
float tab5_audio_get_mic_gain(void) { return s.gain_db; }

/* ---------------------------------------------------------------- injection */

static void inj_clear(void)
{
    free(s.inj_buf);
    s.inj_buf = NULL;
    s.inj_n = s.inj_pos = 0;
    s.inj = INJ_NONE;
    s.inj_name[0] = 0;
}

void audio_inject_tone(float hz, int level)
{
    lock();
    inj_clear();
    s.inj = INJ_TONE;
    s.inj_hz = hz;
    s.inj_amp = 32767.0f * level / 100.0f;
    s.inj_phase = 0;
    snprintf(s.inj_name, sizeof(s.inj_name), "tone %.0f Hz %d%%", hz, level);
    unlock();
}

void audio_inject_noise(int level)
{
    lock();
    inj_clear();
    s.inj = INJ_NOISE;
    s.inj_amp = 32767.0f * level / 100.0f;
    snprintf(s.inj_name, sizeof(s.inj_name), "noise %d%%", level);
    unlock();
}

void audio_inject_silence(void)
{
    lock();
    inj_clear();
    s.inj = INJ_SILENCE;
    strcpy(s.inj_name, "silence");
    unlock();
}

void audio_inject_wav(int16_t *buf, size_t n, const char *name)
{
    lock();
    inj_clear();
    s.inj = INJ_WAV;
    s.inj_buf = buf;
    s.inj_n = n;
    snprintf(s.inj_name, sizeof(s.inj_name), "wav %s", name);
    unlock();
}

void audio_inject_off(void)
{
    lock();
    inj_clear();
    unlock();
}

bool tab5_audio_is_injected(void) { return s.inj != INJ_NONE; }
const char *tab5_audio_injected_name(void) { return s.inj_name; }

void audio_stats_take(audio_stats_t *st, bool reset)
{
    lock();
    *st = s.st;
    if (reset) {
        s.st.clipped[0] = s.st.clipped[1] = 0;
        s.st.max_peak_db[0] = s.st.max_peak_db[1] = -90.0f;
    }
    unlock();
}

/* ---------------------------------------------------------------- playing */

void tab5_audio_set_volume(int volume)
{
    s.volume = volume < 0 ? 0 : volume > 100 ? 100 : volume;
    if (s.running) {
        esp_codec_dev_set_out_vol(s.spk, s.volume);
    }
}
int tab5_audio_get_volume(void) { return s.volume; }

/* Find a free voice and give it an id; returns NULL if none. Lock held. */
static voice_t *voice_alloc(void)
{
    for (int k = 0; k < TAB5_AUDIO_MAX_SOUNDS; k++) {
        if (s.v[k].kind == V_FREE) {
            memset(&s.v[k], 0, sizeof(voice_t));
            if (++s.next_id <= 0) {
                s.next_id = 1;
            }
            s.v[k].id = s.next_id;
            return &s.v[k];
        }
    }
    return NULL;
}

int tab5_audio_play_pcm(const int16_t *samples, size_t frames, int rate, int channels, int flags)
{
    if (!s.running) {
        return -1;
    }
    if (!samples || !frames || rate < 4000 || rate > 48000 || channels < 1 || channels > 2) {
        return -2;
    }
    void *copy = NULL;
    if (flags & TAB5_AUDIO_COPY) {
        copy = heap_caps_malloc(frames * channels * 2, MALLOC_CAP_SPIRAM);
        if (!copy) {
            return -3;
        }
        memcpy(copy, samples, frames * channels * 2);
        samples = copy;
    }
    lock();
    voice_t *v = voice_alloc();
    int id = -4;
    if (v) {
        v->pcm = samples;
        v->owned = copy;
        v->frames = frames;
        v->channels = channels;
        v->loop = flags & TAB5_AUDIO_LOOP;
        v->step = (uint32_t)(((uint64_t)rate << 16) / AUDIO_I2S_RATE);
        v->kind = V_PCM;
        id = v->id;
    }
    unlock();
    if (id < 0) {
        free(copy);
    }
    return id;
}

int tab5_audio_play_wav(const void *wav, size_t len, int flags)
{
    tab5_wav_info_t w;
    if (tab5_audio_wav_parse(wav, len, &w) != ESP_OK) {
        return -2;
    }
    if (w.bits == 16) {
        return tab5_audio_play_pcm((const int16_t *)w.data, w.frames, w.rate, w.channels, flags);
    }
    size_t n = w.frames * w.channels;                   /* 8-bit unsigned -> 16-bit copy */
    int16_t *buf = heap_caps_malloc(n * 2, MALLOC_CAP_SPIRAM);
    if (!buf) {
        return -3;
    }
    for (size_t i = 0; i < n; i++) {
        buf[i] = (int16_t)((w.data[i] - 128) << 8);
    }
    int id = tab5_audio_play_pcm(buf, w.frames, w.rate, w.channels, flags & ~TAB5_AUDIO_COPY);
    if (id > 0) {
        lock();
        for (int k = 0; k < TAB5_AUDIO_MAX_SOUNDS; k++) {
            if (s.v[k].id == id && s.v[k].kind == V_PCM) {
                s.v[k].owned = buf;
                buf = NULL;
            }
        }
        unlock();
    }
    free(buf);                     /* NULL unless it ended already or failed */
    return id;
}

int tab5_audio_play_file(const char *path, int flags)
{
    if (!s.running) {
        return -1;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        return -5;
    }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *data = len > 44 ? heap_caps_malloc(len, MALLOC_CAP_SPIRAM) : NULL;
    if (!data || fread(data, 1, len, f) != (size_t)len) {
        fclose(f);
        free(data);
        return -3;
    }
    fclose(f);
    int id = tab5_audio_play_wav(data, len, flags & ~TAB5_AUDIO_COPY);
    if (id > 0) {
        lock();
        for (int k = 0; k < TAB5_AUDIO_MAX_SOUNDS; k++) {
            if (s.v[k].id == id && !s.v[k].owned) {
                s.v[k].owned = data;          /* the whole file; pcm points into it */
                data = NULL;
            }
        }
        unlock();
    }
    /* If 8-bit (already copied) or finished/failed: free the file buffer. If the
     * sound was so short it already ended we must not free while it plays: the
     * lock above guarantees it either still owns `data` or is finished. */
    free(data);
    return id;
}

int tab5_audio_tone_ex(const tab5_tone_t *t)
{
    if (!s.running) {
        return -1;
    }
    if (!t || t->hz <= 0 || t->hz > 20000 || t->ms <= 0) {
        return -2;
    }
    lock();
    voice_t *v = voice_alloc();
    int id = -4;
    if (v) {
        v->wave = t->wave;
        v->f0 = t->hz;
        v->f1 = t->hz_end > 0 ? t->hz_end : t->hz;
        int lvl = t->level < 0 ? 0 : t->level > 100 ? 100 : t->level;
        v->amp = 32767.0f * lvl / 100.0f;
        v->total = (uint32_t)t->ms * (AUDIO_I2S_RATE / 1000);
        v->delay = (uint32_t)(t->delay_ms > 0 ? t->delay_ms : 0) * (AUDIO_I2S_RATE / 1000);
        uint32_t att = (uint32_t)(t->attack_ms > 0 ? t->attack_ms : 5) * (AUDIO_I2S_RATE / 1000);
        uint32_t rel = (uint32_t)(t->release_ms > 0 ? t->release_ms : 20) * (AUDIO_I2S_RATE / 1000);
        if (att > v->total / 3) att = v->total / 3;
        if (rel > v->total / 3 && t->release_ms <= 0) rel = v->total / 3;
        if (rel > v->total) rel = v->total;
        v->attack = att ? att : 1;
        v->release = rel ? rel : 1;
        v->kind = V_TONE;
        id = v->id;
    }
    unlock();
    return id;
}

int tab5_audio_tone(float hz, int ms, int level)
{
    tab5_tone_t t = { .wave = TAB5_WAVE_SINE, .hz = hz, .ms = ms, .level = level };
    return tab5_audio_tone_ex(&t);
}

void tab5_audio_stop_sound(int id)
{
    if (id <= 0) {
        return;
    }
    lock();
    for (int k = 0; k < TAB5_AUDIO_MAX_SOUNDS; k++) {
        if (s.v[k].kind != V_FREE && s.v[k].id == id) {
            voice_free(&s.v[k]);
        }
    }
    unlock();
}

void tab5_audio_stop_all_sounds(void)
{
    lock();
    for (int k = 0; k < TAB5_AUDIO_MAX_SOUNDS; k++) {
        if (s.v[k].kind != V_FREE) {
            voice_free(&s.v[k]);
        }
    }
    unlock();
}

bool tab5_audio_is_playing(int id)
{
    bool r = false;
    lock();
    for (int k = 0; k < TAB5_AUDIO_MAX_SOUNDS; k++) {
        if (s.v[k].kind != V_FREE && s.v[k].id == id) {
            r = true;
        }
    }
    unlock();
    return r;
}

int tab5_audio_sounds_playing(void)
{
    int n = 0;
    lock();
    for (int k = 0; k < TAB5_AUDIO_MAX_SOUNDS; k++) {
        n += s.v[k].kind != V_FREE;
    }
    unlock();
    return n;
}

void audio_remote_register(void);

__attribute__((constructor)) static void tab5_audio_init(void)
{
    s.ref_mtx = xSemaphoreCreateMutex();
    s.mtx = xSemaphoreCreateMutex();
    s.done = xSemaphoreCreateBinary();
    s.st.max_peak_db[0] = s.st.max_peak_db[1] = -90.0f;
    s.st.mic_peak_db[0] = s.st.mic_peak_db[1] = s.st.mic_rms_db[0] = s.st.mic_rms_db[1] = -90.0f;
    s.st.out_peak_db = s.st.out_rms_db = -90.0f;
    audio_remote_register();
}
