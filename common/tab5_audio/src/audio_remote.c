/*
 * Remote command "audio" (USB remote-control service, see tools/tab5.py):
 * test the microphones and the speaker with nobody at the board.
 *
 *   audio status                    levels, clipping, injection, sounds playing
 *   audio inject tone HZ LEVEL      replace the microphones by a sine (LEVEL 0..100 %)
 *   audio inject noise LEVEL        ... by white noise
 *   audio inject wav claps|chirp    ... by a built-in test clip (looped)
 *   audio inject wav /sdcard/x.wav  ... by a WAV file (looped)
 *   audio inject silence            ... by silence
 *   audio real                      back to the real microphones
 *   audio tone HZ [MS] [LEVEL]      play a sine on the speaker
 *   audio test [HZ] [MS] [VOL]      play a tone and measure it with the real microphones
 *   audio volume [0..100]           speaker volume
 *   audio gain [0..37.5]            microphone gain in dB
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "tab5.h"
#include "audio_internal.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#define R TAB5_AUDIO_RATE

static int16_t *make_claps(size_t *n)
{
    /* three hand claps (sharp noise bursts) at 0.3, 0.8 and 1.3 s, then quiet: 2.5 s */
    *n = R * 5 / 2;
    int16_t *b = heap_caps_calloc(*n, 2, MALLOC_CAP_SPIRAM);
    if (!b) {
        return NULL;
    }
    uint32_t x = 0x12345678;
    const float at[3] = { 0.3f, 0.8f, 1.3f };
    for (int c = 0; c < 3; c++) {
        int s0 = (int)(at[c] * R);
        for (int i = 0; i < R / 10; i++) {               /* 100 ms tail */
            x ^= x << 13; x ^= x >> 17; x ^= x << 5;
            float noise = ((int32_t)(x & 0xFFFF) - 32768) / 32768.0f;
            float env = expf(-(float)i / (0.012f * R));  /* ~12 ms decay */
            b[s0 + i] = (int16_t)(26000.0f * env * noise);
        }
    }
    return b;
}

static int16_t *make_chirp(size_t *n)
{
    /* 2 s logarithmic sweep 100 Hz -> 6 kHz at half level, then 0.5 s quiet */
    *n = R * 5 / 2;
    int16_t *b = heap_caps_calloc(*n, 2, MALLOC_CAP_SPIRAM);
    if (!b) {
        return NULL;
    }
    double ph = 0;
    for (int i = 0; i < 2 * R; i++) {
        double f = 100.0 * pow(60.0, (double)i / (2 * R));
        ph += f / R;
        b[i] = (int16_t)(16000.0 * sin(2 * M_PI * ph));
    }
    return b;
}

static int16_t *load_wav16k(const char *path, size_t *n, char *err, size_t errlen)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        snprintf(err, errlen, "cannot open %s", path);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = len > 44 ? heap_caps_malloc(len, MALLOC_CAP_SPIRAM) : NULL;
    if (!d || fread(d, 1, len, f) != (size_t)len) {
        fclose(f);
        free(d);
        snprintf(err, errlen, "cannot read %s", path);
        return NULL;
    }
    fclose(f);
    tab5_wav_info_t w;
    int16_t *out = NULL;
    if (tab5_audio_wav_parse(d, len, &w) != ESP_OK) {
        snprintf(err, errlen, "not a PCM WAV (8/16 bit, mono/stereo)");
    } else {
        *n = (size_t)((uint64_t)w.frames * R / w.rate);
        out = *n ? heap_caps_malloc(*n * 2, MALLOC_CAP_SPIRAM) : NULL;
        for (size_t i = 0; out && i < *n; i++) {           /* nearest sample, mixed to mono */
            size_t k = (size_t)((uint64_t)i * w.rate / R);
            int32_t v = 0;
            for (int c = 0; c < w.channels; c++) {
                size_t j = k * w.channels + c;
                v += w.bits == 16 ? (int16_t)(w.data[2 * j] | w.data[2 * j + 1] << 8) : (w.data[j] - 128) << 8;
            }
            out[i] = (int16_t)(v / w.channels);
        }
        if (!out) {
            snprintf(err, errlen, "out of memory");
        }
    }
    free(d);
    return out;
}

static void cmd_status(void)
{
    audio_stats_t st;
    audio_stats_take(&st, true);
    tab5_remote_reply("running %s (users %d), %s, mic %d Hz mono, volume %d, mic gain %.1f dB",
                      tab5_audio_running() ? "yes" : "no", audio_ref_count(),
                      tab5_audio_mic_ok() ? "speaker+mics" : "speaker only", TAB5_AUDIO_RATE,
                      tab5_audio_get_volume(), tab5_audio_get_mic_gain());
    tab5_remote_reply("input: %s", tab5_audio_is_injected() ? tab5_audio_injected_name() : "real microphones");
    if (tab5_audio_running()) {
        tab5_remote_reply("real mic1: peak %.1f dBFS rms %.1f dBFS, max peak %.1f, clipped %lu",
                          st.mic_peak_db[0], st.mic_rms_db[0], st.max_peak_db[0], (unsigned long)st.clipped[0]);
        tab5_remote_reply("real mic2: peak %.1f dBFS rms %.1f dBFS, max peak %.1f, clipped %lu",
                          st.mic_peak_db[1], st.mic_rms_db[1], st.max_peak_db[1], (unsigned long)st.clipped[1]);
        tab5_remote_reply("delivered: peak %.1f dBFS rms %.1f dBFS (last 0.5 s)", st.out_peak_db, st.out_rms_db);
        tab5_remote_reply("blocks %lu, i/o errors %lu, sounds playing %d",
                          (unsigned long)st.blocks, (unsigned long)st.io_errors, tab5_audio_sounds_playing());
    }
}

/* Measure n samples of the real microphones: overall rms, loudest frequency,
 * level near `hz`. */
static bool measure(int16_t *buf, float *spec, int n, float hz, float *rms, float *pk_hz, float *pk_db, float *at_hz)
{
    tab5_audio_mic_t m;
    audio_real_begin(&m);
    if (audio_real_read(&m, buf, n, n * 1000 / R + 500) != n) {
        return false;
    }
    *rms = tab5_audio_rms_dbfs(buf, n);
    if (tab5_audio_spectrum(buf, n, spec) != ESP_OK) {
        return false;
    }
    *pk_hz = tab5_audio_peak_hz(spec, n, R, 80.0f, pk_db);
    int k = (int)lrintf(hz * n / R);
    float best = -90.0f;
    for (int j = k - 3; j <= k + 3; j++) {
        if (j > 0 && j < n / 2 && spec[j] > best) {
            best = spec[j];
        }
    }
    *at_hz = best;
    return true;
}

static void cmd_test(float hz, int ms, int vol)
{
    const int n = 4096;                          /* 256 ms */
    if (ms < 500) {
        ms = 500;
    }
    int16_t *buf = heap_caps_malloc(n * 2, MALLOC_CAP_SPIRAM);
    float *spec = heap_caps_malloc(n / 2 * sizeof(float), MALLOC_CAP_SPIRAM);
    if (!buf || !spec || tab5_audio_start() != ESP_OK) {
        tab5_remote_reply("error cannot start audio");
        free(buf);
        free(spec);
        return;
    }
    int old_vol = tab5_audio_get_volume();
    tab5_audio_set_volume(vol);
    vTaskDelay(pdMS_TO_TICKS(400));              /* codec start-up settles */
    float b_rms, b_hz, b_db, b_at, t_rms, t_hz, t_db, t_at;
    bool ok = measure(buf, spec, n, hz, &b_rms, &b_hz, &b_db, &b_at);
    int id = tab5_audio_tone(hz, ms, 50);
    vTaskDelay(pdMS_TO_TICKS(150));              /* output latency + fade-in */
    ok = ok && measure(buf, spec, n, hz, &t_rms, &t_hz, &t_db, &t_at);
    audio_stats_t st;
    audio_stats_take(&st, false);
    while (tab5_audio_is_playing(id)) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    tab5_audio_set_volume(old_vol);
    tab5_audio_stop();
    if (!ok) {
        tab5_remote_reply("error no microphone data");
    } else {
        tab5_remote_reply("played %.0f Hz sine, level 50%%, volume %d, %d ms", hz, vol, ms);
        tab5_remote_reply("before: rms %.1f dBFS, at %.0f Hz %.1f dBFS, loudest %.0f Hz (%.1f dBFS)", b_rms, hz, b_at, b_hz, b_db);
        tab5_remote_reply("during: rms %.1f dBFS, at %.0f Hz %.1f dBFS, loudest %.0f Hz (%.1f dBFS)", t_rms, hz, t_at, t_hz, t_db);
        tab5_remote_reply("mic1 rms %.1f dBFS, mic2 rms %.1f dBFS (0.5 s window), clipped %lu/%lu",
                          st.mic_rms_db[0], st.mic_rms_db[1], (unsigned long)st.clipped[0], (unsigned long)st.clipped[1]);
        bool heard = fabsf(t_hz - hz) < hz * 0.03f + 10 && t_at - b_at > 15.0f;
        tab5_remote_reply("loopback: %s (tone %+.1f dB above before, frequency error %+.1f Hz)",
                          heard ? "HEARD" : "NOT heard", t_at - b_at, t_hz - hz);
    }
    free(buf);
    free(spec);
}

static void cmd_audio(const char *args)
{
    char line[160];
    strlcpy(line, args, sizeof(line));
    char *av[6];
    int ac = tab5_remote_split(line, av, 6);
    if (ac == 0 || !strcmp(av[0], "status")) {
        cmd_status();
    } else if (!strcmp(av[0], "real")) {
        audio_inject_off();
        tab5_remote_reply("input: real microphones");
    } else if (!strcmp(av[0], "inject") && ac >= 2) {
        if (!strcmp(av[1], "tone") && ac >= 3) {
            float hz = atof(av[2]);
            int lvl = ac >= 4 ? atoi(av[3]) : 50;
            if (hz <= 0 || hz >= R / 2 || lvl < 0 || lvl > 100) {
                tab5_remote_reply("error HZ 1..7999, LEVEL 0..100");
                return;
            }
            audio_inject_tone(hz, lvl);
        } else if (!strcmp(av[1], "noise")) {
            int lvl = ac >= 3 ? atoi(av[2]) : 20;
            audio_inject_noise(lvl < 0 ? 0 : lvl > 100 ? 100 : lvl);
        } else if (!strcmp(av[1], "silence")) {
            audio_inject_silence();
        } else if (!strcmp(av[1], "wav") && ac >= 3) {
            size_t n = 0;
            int16_t *b;
            char err[80] = "out of memory";
            const char *name = av[2];
            if (!strncmp(name, "builtin:", 8)) {
                name += 8;
            }
            if (!strcmp(name, "claps")) {
                b = make_claps(&n);
            } else if (!strcmp(name, "chirp")) {
                b = make_chirp(&n);
            } else if (name[0] == '/') {
                b = load_wav16k(name, &n, err, sizeof(err));
            } else {
                tab5_remote_reply("error built-in clips: claps, chirp; or a file path starting with /");
                return;
            }
            if (!b) {
                tab5_remote_reply("error %s", err);
                return;
            }
            audio_inject_wav(b, n, name);
        } else {
            tab5_remote_reply("error inject tone HZ LEVEL | noise LEVEL | wav NAME|PATH | silence");
            return;
        }
        tab5_remote_reply("input: %s (until 'audio real')", tab5_audio_injected_name());
    } else if (!strcmp(av[0], "tone") && ac >= 2) {
        float hz = atof(av[1]);
        int ms = ac >= 3 ? atoi(av[2]) : 200;
        int lvl = ac >= 4 ? atoi(av[3]) : 50;
        if (ms > 5000) {
            ms = 5000;
        }
        if (tab5_audio_start() != ESP_OK) {
            tab5_remote_reply("error cannot start audio");
            return;
        }
        int id = tab5_audio_tone(hz, ms, lvl);
        while (id > 0 && tab5_audio_is_playing(id)) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        tab5_audio_stop();
        tab5_remote_reply(id > 0 ? "played %.0f Hz for %d ms" : "error bad tone %.0f Hz %d ms", hz, ms);
    } else if (!strcmp(av[0], "test")) {
        cmd_test(ac >= 2 ? atof(av[1]) : 1000.0f, ac >= 3 ? atoi(av[2]) : 800, ac >= 4 ? atoi(av[3]) : 50);
    } else if (!strcmp(av[0], "volume")) {
        if (ac >= 2) {
            tab5_audio_set_volume(atoi(av[1]));
        }
        tab5_remote_reply("volume %d", tab5_audio_get_volume());
    } else if (!strcmp(av[0], "gain")) {
        if (ac >= 2) {
            tab5_audio_set_mic_gain(atof(av[1]));
        }
        tab5_remote_reply("mic gain %.1f dB", tab5_audio_get_mic_gain());
    } else {
        tab5_remote_reply("error usage: audio status | inject tone HZ LEVEL | inject noise LEVEL | "
                          "inject wav claps|chirp|PATH | inject silence | real | tone HZ [MS] [LEVEL] | "
                          "test [HZ] [MS] [VOL] | volume [N] | gain [DB]");
    }
}

void audio_remote_register(void)
{
    tab5_remote_add_command("audio", "status | inject tone/noise/wav/silence | real | tone | test | volume | gain", cmd_audio);
}
