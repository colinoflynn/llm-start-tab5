# Voice Recorder

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

Record from the microphones, play it back on the speaker, and see the waveform.

- **Record** starts, **Stop** ends a recording (up to 30 s each). The waveform
  grows while you record.
- Tap a recording in the list to select it, **Play** to hear it (a yellow line
  follows the playback), **Delete** to remove it.
- With a **microSD card** in the slot, every recording is also saved as a WAV file
  in `/sdcard/REC/` (`REC001.WAV`, ...), and files already there appear in the
  list. Without a card the screen says so, and recordings are kept in memory only
  (lost when you leave the demo).

Format: 16 000 samples per second, 16-bit, mono (standard WAV: any computer plays it).

## Hardware used

Microphones and speaker through `common/tab5_audio`; the microSD slot through
`common/tab5_storage` (shared, reference-counted mount; released when you leave the demo).

## Testing without touching the board

```
python tools/tab5.py launch voice_recorder
python tools/tab5.py audio inject wav chirp     # a known signal instead of a voice
python tools/touch.py tap 126 504               # Record (check coordinates on a screenshot)
#   wait 3 s
python tools/touch.py tap 126 504               # Stop: waveform + a "REC001 3.0 s" entry
python tools/touch.py tap 359 504               # Play (speaker)
python tools/tab5.py audio real
```

The log says `voice_recorder: recorded REC001: ... samples` and, with a card,
`saved /sdcard/REC/REC001.WAV: ok`.

## Ideas to ask your Claude for next

- "Start recording by itself when someone speaks, and stop after 2 s of silence."
- "Play the selected recording at double speed / backwards / as a chipmunk."
- "Upload each new recording to my computer over Wi-Fi."
- "Show the spectrogram of the selected recording under the waveform."
