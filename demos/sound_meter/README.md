# Sound Meter

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

What the Tab5's microphones hear, live:

- **Level** in dB with a bar and a white **peak-hold** mark (the loudest moment of
  the last 2 s). The numbers are *relative*: 0 dB is the loudest sound the
  microphones can record, so a quiet room reads about -55 dB and talking close
  by -30 to -20 dB. It is not a calibrated sound-level meter (dB SPL).
- **Spectrum**: how loud each pitch is right now, low notes on the left, high on
  the right (log scale, 50 Hz to 8 kHz).
- **Spectrogram**: the spectrum over time, newest line on top (~17 s of history).
  Whistle and watch a bright line appear; speech shows as stripes.
- **Clap counter**: counts short, sharp sounds well above the background noise.

## Try

Clap (counter goes up), whistle a rising note, talk, play music from a phone.

## Hardware used

The two microphones (ES7210 microphone chip), through `common/tab5_audio`.

## Testing without touching the board

```
python tools/tab5.py launch sound_meter
python tools/tab5.py audio inject wav claps     # 3 claps every 2.5 s: the counter rises by 3
python tools/tab5.py audio inject tone 1000 30  # steady 1 kHz line, level about -13 dB
python tools/tab5.py audio inject wav chirp     # sweep 100 Hz -> 6 kHz: a curve in the spectrogram
python tools/tab5.py audio real                 # back to the microphones
python tools/screenshot.py -o meter.png
```

A red "TEST INPUT" label shows while a test signal replaces the microphones.

## Ideas to ask your Claude for next

- "Make the sound meter flash the screen red when it gets louder than -15 dB."
- "Show the note name (A4, C#5...) of the loudest pitch, like a guitar tuner."
- "Log the sound level once a minute to the SD card as CSV."
- "Count claps only in pairs and toggle the backlight on a double clap."
