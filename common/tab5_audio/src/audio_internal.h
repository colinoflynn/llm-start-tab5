/* Internal to tab5_audio: shared between the engine and the remote command. */
#pragma once
#include "tab5_audio.h"

#define AUDIO_I2S_RATE 48000

typedef enum { INJ_NONE, INJ_SILENCE, INJ_TONE, INJ_NOISE, INJ_WAV } inj_kind_t;

typedef struct {
    /* last 0.5 s window, real microphones (before any injection) */
    float mic_peak_db[2], mic_rms_db[2];
    /* last 0.5 s window, what readers get (injected or real) */
    float out_peak_db, out_rms_db;
    /* since the previous audio_stats_take() */
    uint32_t clipped[2];       /* real-mic samples at/near full scale, per microphone */
    float max_peak_db[2];
    uint32_t blocks;           /* 10 ms blocks processed since start */
    uint32_t io_errors;
} audio_stats_t;

void audio_stats_take(audio_stats_t *st, bool reset);
int audio_ref_count(void);

/* Injection (replaces the microphones for every reader until audio_inject_off) */
void audio_inject_tone(float hz, int level_pct);
void audio_inject_noise(int level_pct);
void audio_inject_silence(void);
/* takes ownership of buf (16 kHz mono, heap); looped */
void audio_inject_wav(int16_t *buf, size_t n, const char *name);
void audio_inject_off(void);

/* Reader of the real microphones, ignoring any injection */
void audio_real_begin(tab5_audio_mic_t *m);
int audio_real_read(tab5_audio_mic_t *m, int16_t *buf, int max, int timeout_ms);
