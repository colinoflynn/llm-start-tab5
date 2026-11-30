/*
 * tab5_audio: microphones and speaker in a few lines.
 *
 *   tab5_audio_start();                         // in your demo's start()
 *   tab5_audio_tone(880, 150, 50);              // beep: 880 Hz, 150 ms, half level
 *
 *   tab5_audio_mic_t mic;
 *   tab5_audio_mic_begin(&mic);                 // "listen from now on"
 *   int16_t buf[512];
 *   int n = tab5_audio_mic_read(&mic, buf, 512, 100);   // 16 kHz mono samples
 *
 *   tab5_audio_stop();                          // in your demo's stop()
 *
 * Hardware (M5Stack Tab5): two microphones on an ES7210 ADC and a mono speaker on
 * an ES8388 codec + amplifier, sharing one I2S bus. The helper runs that bus at
 * 48 kHz in one background task, mixes everything that plays, and hands out the
 * microphones as ONE stream of 16-bit mono samples at TAB5_AUDIO_RATE (16 kHz):
 * the average of both microphones, low-passed (~7 kHz) and with the DC offset
 * removed. Microphone and speaker work at the same time.
 *
 * Shared use: start/stop are reference-counted, so several users (a demo, a
 * background alarm) can each call start() and stop() once. Every user reads the
 * microphones with its own tab5_audio_mic_t and nobody steals samples from
 * anybody. Sounds from different users are mixed (up to TAB5_AUDIO_MAX_SOUNDS at
 * once). The volume is one setting for the whole board.
 *
 * All functions are safe to call from any task, including LVGL callbacks
 * (none of them blocks, except tab5_audio_mic_read with a timeout > 0 and
 * tab5_audio_play_file, which reads the file).
 *
 * Testing without a person at the board: the remote command `audio` (see README)
 * can replace the microphones by a test tone, noise, a WAV or silence, and
 * play-and-measure a tone (speaker -> microphone loopback).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Microphone samples per second (what tab5_audio_mic_read delivers). */
#define TAB5_AUDIO_RATE 16000
/* How much microphone audio the helper keeps (per reader you may lag this much). */
#define TAB5_AUDIO_MIC_BUFFER_MS 2000
/* Sounds that can play at the same time. */
#define TAB5_AUDIO_MAX_SOUNDS 8

/* ---- start / stop ---------------------------------------------------------- */

/* Power up microphones, speaker and the audio task (first call), or just count
 * one more user. Takes ~50 ms the first time. Returns ESP_OK or an error from the
 * codec drivers. Every successful start() needs exactly one stop(). */
esp_err_t tab5_audio_start(void);
/* Speaker only (games, beeps): does not need the microphone chip, so it works
 * even if that one does not answer. Counts as a user like start(); stop with
 * tab5_audio_stop(). A later tab5_audio_start() adds the microphones. */
esp_err_t tab5_audio_start_speaker(void);
/* Are the microphones running (false while speaker-only)? */
bool tab5_audio_mic_ok(void);
/* One user less. When the last user stops: all sounds stop, the speaker
 * amplifier is switched off, microphone readers get nothing more. */
void tab5_audio_stop(void);
bool tab5_audio_running(void);

/* ---- microphones ------------------------------------------------------------ */

/* A reader: remembers how far you have read. One per task/user. */
typedef struct {
    uint32_t pos;        /* sample number to read next (internal) */
    uint32_t dropped;    /* samples you missed because you read too slowly */
} tab5_audio_mic_t;

/* Start reading at "now" (older samples are skipped). */
void tab5_audio_mic_begin(tab5_audio_mic_t *m);
/* Copy up to `max` new samples into buf. Waits up to timeout_ms for `max`
 * samples to be there (0 = do not wait: return what is there now).
 * Returns the number of samples copied (0..max). Samples are signed 16-bit,
 * TAB5_AUDIO_RATE per second, full scale +-32767. */
int tab5_audio_mic_read(tab5_audio_mic_t *m, int16_t *buf, int max, int timeout_ms);
/* Samples waiting for this reader. */
int tab5_audio_mic_available(const tab5_audio_mic_t *m);

/* Microphone amplifier gain in dB, 0..37.5 (default 30). Board-wide. */
void tab5_audio_set_mic_gain(float db);
float tab5_audio_get_mic_gain(void);

/* True while the microphones are replaced by a test signal (remote command
 * `audio inject ...`). Show it on screen so nobody is fooled by a test signal. */
bool tab5_audio_is_injected(void);
/* Short description of the injected signal, e.g. "tone 1000 Hz 50%", or "" */
const char *tab5_audio_injected_name(void);

/* ---- playing sounds ------------------------------------------------------- */

/* Speaker volume 0..100 (0 = mute, 100 = loudest, about 0.5 dB per step).
 * Board-wide; default 60. Kept while stopped. */
void tab5_audio_set_volume(int volume);
int tab5_audio_get_volume(void);

/* Flags for the play functions */
#define TAB5_AUDIO_LOOP  (1 << 0)   /* repeat until tab5_audio_stop_sound() */
#define TAB5_AUDIO_COPY  (1 << 1)   /* copy the data: you may free yours right away */

/* Every play function returns a sound id (> 0), or a negative number on error
 * (audio not started, too many sounds playing, bad data). */

/* Play 16-bit PCM samples (`frames` per channel, 1 or 2 channels interleaved,
 * any rate 4000..48000). Without TAB5_AUDIO_COPY the buffer must stay valid
 * until the sound has finished or you called tab5_audio_stop_sound(). */
int tab5_audio_play_pcm(const int16_t *samples, size_t frames, int rate, int channels, int flags);
/* Play a WAV file that is in memory (PCM 8/16 bit, mono/stereo, any rate),
 * e.g. one compiled in with EMBED_FILES. Same lifetime rule as play_pcm
 * (8-bit WAVs are always copied). */
int tab5_audio_play_wav(const void *wav, size_t len, int flags);
/* Load a WAV file (e.g. "/sdcard/x.wav") into PSRAM and play it; the memory is
 * freed when it ends. Reads the whole file: do not call from an LVGL callback
 * for big files. */
int tab5_audio_play_file(const char *path, int flags);

/* Tones (synthesised, nothing to load). */
typedef enum {
    TAB5_WAVE_SINE, TAB5_WAVE_SQUARE, TAB5_WAVE_TRIANGLE, TAB5_WAVE_SAW, TAB5_WAVE_NOISE,
} tab5_wave_t;

typedef struct {
    tab5_wave_t wave;
    float hz;            /* start frequency */
    float hz_end;        /* end frequency (0 = same as hz): slides make sirens, lasers... */
    int ms;              /* duration */
    int level;           /* 0..100 % of full scale (before the volume) */
    int delay_ms;        /* start this long from now: queue up melodies */
    int attack_ms;       /* fade in (0 = 5 ms) */
    int release_ms;      /* fade out (0 = 20 ms, or less for short tones) */
} tab5_tone_t;

/* A sine beep. level 0..100. */
int tab5_audio_tone(float hz, int ms, int level);
int tab5_audio_tone_ex(const tab5_tone_t *tone);

/* Stop one sound now. When this returns the helper no longer touches its data. */
void tab5_audio_stop_sound(int id);
/* Stop every sound (everybody's). */
void tab5_audio_stop_all_sounds(void);
bool tab5_audio_is_playing(int id);
/* How many sounds are playing (or waiting for their delay). */
int tab5_audio_sounds_playing(void);

/* ---- small signal tools ------------------------------------------------------ */

/* Level of a block of samples in dB relative to full scale (dBFS):
 * 0 dB = the loudest possible, -90 dB = silence. Not a calibrated sound level
 * (dB SPL); good for "louder/quieter". */
float tab5_audio_rms_dbfs(const int16_t *x, int n);
float tab5_audio_peak_dbfs(const int16_t *x, int n);

/* Spectrum of n samples (n = power of two, 64..4096; Hann window).
 * Writes n/2 values to out_db: bin k is frequency k * rate / n, in dBFS
 * (a full-scale sine reads about 0 dB). Allocates n*8 bytes temporarily.
 * Returns ESP_ERR_INVALID_ARG for a bad n, ESP_ERR_NO_MEM. */
esp_err_t tab5_audio_spectrum(const int16_t *x, int n, float *out_db);
/* Loudest frequency in a spectrum from tab5_audio_spectrum (interpolated), Hz,
 * ignoring bins below min_hz. *db gets its level (may be NULL). */
float tab5_audio_peak_hz(const float *spec_db, int n, int rate, float min_hz, float *db);

/* ---- WAV parsing (used inside; handy for your own files) --------------------- */
typedef struct {
    const uint8_t *data;   /* first sample */
    size_t frames;
    int rate, channels, bits;
} tab5_wav_info_t;
esp_err_t tab5_audio_wav_parse(const void *wav, size_t len, tab5_wav_info_t *info);
/* Make a WAV (16-bit mono) header for `samples` samples at `rate`: 44 bytes. */
void tab5_audio_wav_header(uint8_t out[44], size_t samples, int rate);

#ifdef __cplusplus
}
#endif
