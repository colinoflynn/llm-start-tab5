# Tone Pad

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

A touch piano and sound effects, to show off the speaker.

- **Piano**: C4 to F5 (one and a half octaves). Pick the sound colour: Sine (soft),
  Square (retro game), Triangle (flute-like), Saw (buzzy).
- **Sound effects**: Coin, Laser, Siren, Power-up, Boom, Fail, Alarm, Melody. Each is
  a few lines of `tab5_audio_tone_ex()` (a start and end pitch, a length, a delay):
  read `tone_pad.c` to make your own.
- **Volume** slider (the speaker volume for the whole Tab5) and **Silence**.
- The line at the bottom shows what the **microphones hear**: press a key and it
  shows that key's pitch (A4 = 440 Hz). That proves the speaker really plays.

The screen sees one finger at a time, so chords are not possible.

## Hardware used

Speaker (ES8388 codec + amplifier) and microphones, through `common/tab5_audio`.

## Testing without touching the board

```
python tools/tab5.py launch tone_pad
python tools/tab5.py audio test 440 800 50      # plays 440 Hz, measures it with the microphones
python tools/touch.py tap 330 600               # a white key (A4); see a screenshot for positions
python tools/screenshot.py -o pad.png           # bottom line: "Microphones hear: 440 Hz ..."
python tools/tab5.py audio inject tone 523 40   # the bottom line then reads 523 Hz [TEST INPUT]
python tools/tab5.py audio real
```

## Ideas to ask your Claude for next

- "Add a record button that remembers what I play and plays it back."
- "Make the keys light up while the Melody effect plays them."
- "Tilt the Tab5 to bend the pitch, using the IMU."
- "Add a drum pad: kick, snare and hi-hat made from noise and sine sweeps."
