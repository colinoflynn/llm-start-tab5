# tab5_audio: microphones and speaker in a few lines

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

Shared helper for every demo that listens or makes sound. Add `tab5_audio` to
your demo's `REQUIRES` and `#include "tab5_audio.h"`.

## The hardware (what the helper hides)

- Two microphones on an **ES7210** microphone chip (ADC), a mono speaker on an
  **ES8388** codec followed by an amplifier that the BSP switches on through the IO
  expander (pin "speaker enable"). Both chips share one I2S audio bus.
- The helper runs that bus at 48 kHz, 16-bit, and gives you the microphones as
  **one stream of 16-bit mono samples at 16 000 per second** (`TAB5_AUDIO_RATE`):
  the average of both microphones, with DC removed and filtered below ~7 kHz.
- Microphones and speaker work **at the same time** (that is how the loopback
  test below works).
- Levels are in **dBFS**: 0 dB is the loudest the microphones can record. Everyday
  sounds read -60 to -20 dB. Not calibrated sound pressure (dB SPL).

## Use it

```c
#include "tab5_audio.h"

void my_start(lv_obj_t *screen) {
    tab5_audio_start();                       // count me in (powers up on first user)
    tab5_audio_tone(880, 150, 50);            // beep: 880 Hz, 150 ms, 50 % level
}
void my_stop(void) {
    tab5_audio_stop();                        // count me out (powers down after last user)
}
```

Listen (from your own task, or a timer with timeout 0):

```c
tab5_audio_mic_t mic;
tab5_audio_mic_begin(&mic);                   // my own read position, starting now
int16_t buf[512];
int n = tab5_audio_mic_read(&mic, buf, 512, 100);   // waits up to 100 ms for 512 samples
float level = tab5_audio_rms_dbfs(buf, n);    // e.g. -42.0
```

Play:

| What | Call |
| --- | --- |
| A beep | `tab5_audio_tone(hz, ms, level0to100)` |
| A sweep / other wave / later start | `tab5_audio_tone_ex(&(tab5_tone_t){ .wave = TAB5_WAVE_SQUARE, .hz = 1800, .hz_end = 200, .ms = 250, .level = 40, .delay_ms = 0 })` |
| Your own samples | `tab5_audio_play_pcm(samples, frames, rate, channels, flags)` |
| A WAV in memory (e.g. `EMBED_FILES`) | `tab5_audio_play_wav(data, len, flags)` |
| A WAV file (SD card) | `tab5_audio_play_file("/sdcard/x.wav", flags)` |
| Stop one / all / ask | `tab5_audio_stop_sound(id)`, `tab5_audio_stop_all_sounds()`, `tab5_audio_is_playing(id)` |
| Volume (whole board, 0..100, default 60) | `tab5_audio_set_volume(v)` |
| Microphone gain (0..37.5 dB, default 30) | `tab5_audio_set_mic_gain(db)` |
| Spectrum / loudest pitch | `tab5_audio_spectrum(x, n, out_db)`, `tab5_audio_peak_hz(...)` |

Flags: `TAB5_AUDIO_LOOP` repeats; `TAB5_AUDIO_COPY` copies your data so you may
free it right away. Without COPY, keep the buffer alive until the sound ends or
you called `tab5_audio_stop_sound(id)` (after that call the helper no longer touches it).
Play functions return an id > 0, or a negative number (audio not started, 8
sounds already playing, bad data).

## Sharing rules (several demos / services at once)

- `start()`/`stop()` are counted: call each exactly once per user. The last
  `stop()` silences every sound and switches the amplifier off.
- Each reader has its own `tab5_audio_mic_t`: readers never steal samples from
  each other. The helper keeps the last ~2 s; a reader that lags more skips
  ahead (`mic.dropped` counts what it missed).
- Up to 8 sounds play at once, mixed; louder than full scale clips, so keep
  `level` around 30-60 when several sounds overlap.
- Volume and microphone gain are board-wide. `tab5_audio_stop_all_sounds()`
  stops everybody's sounds: prefer `tab5_audio_stop_sound(id)` for your own.
- Everything is safe to call from LVGL callbacks except `mic_read` with a
  timeout > 0 and `play_file` (it reads the file).
- The helper keeps ~130 KB of PSRAM for its buffers after first use (on purpose,
  so a late reader never touches freed memory) and creates the codec drivers
  once per boot (the BSP has no "delete" for them).

## Testing without touching the board (remote command `audio`)

```
python tools/tab5.py audio status                 # running?, levels per microphone, clipping
python tools/tab5.py audio inject tone 1000 50    # microphones replaced by a 1 kHz sine at 50 %
python tools/tab5.py audio inject noise 20        # ... white noise at 20 %
python tools/tab5.py audio inject wav claps       # ... built-in clip: 3 hand claps every 2.5 s
python tools/tab5.py audio inject wav chirp       # ... built-in clip: sweep 100 Hz -> 6 kHz
python tools/tab5.py audio inject wav /sdcard/x.wav
python tools/tab5.py audio inject silence
python tools/tab5.py audio real                   # back to the real microphones
python tools/tab5.py audio tone 440 300 40        # play a tone on the speaker
python tools/tab5.py audio test 1000 800 50       # loopback: play 1 kHz, measure it with the mics
python tools/tab5.py audio volume 40              # speaker volume
```

Injection replaces what every reader gets until `audio real` (the real
microphones keep running: `audio status` shows both). Demos should show
"TEST INPUT" while `tab5_audio_is_injected()` is true.

`audio test` proves both ends at once: it plays a sine on the speaker and
reports the level and frequency the real microphones measured, e.g.
`loopback: HEARD (tone +77.4 dB above before, frequency error -0.0 Hz)`.
