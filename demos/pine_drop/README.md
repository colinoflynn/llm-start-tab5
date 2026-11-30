# Pine Drop

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

A downhill skiing game for the Tab5. You ski down an endless slope that is
made up as you go. Tilt the tablet left and right to steer. Tip the top edge
away from you to tuck (go faster), or toward you to brake. Ski through the
slalom gates for points. Several clean gates in a row multiply the points (up
to x5). Hit the jumps for air time. Stay away from trees, rocks, logs and
stumps. Ice patches make steering slow. The slope gets steeper and busier the
further you go. You have three crashes, then the run ends. Your best score is
kept on the Tab5, so it survives a restart.

## How to play

1. Open **Pine Drop** from the tour menu. The title screen shows the game
   playing itself.
2. Tap. The game asks you to *hold the tablet the way you like to play, then tap*.
   Whatever angle you hold it at becomes "straight ahead". Lying flat on a
   table, upright, or tipped back on a sofa all work.
3. Steer by tilting. A finger also steers: put it down anywhere and drag
   left or right like a joystick (drag up to tuck, down to brake). Without a
   tilt sensor, the finger is how you steer.
4. **II** (top right) pauses the game. From the pause screen you can resume,
   recalibrate (take the way you hold it now as straight), switch the view
   (TOP: seen from above, BEHIND: a 3D view from behind the skier; the choice
   is remembered) or quit.

Score: 1 point per metre, 100 x combo per gate, and points for air time.

## What it shows

- **A full-screen game without a GPU.** The game draws each frame itself as a
  small 240 x 400 picture (a third of the screen size), 40 rows at a time, into
  a buffer in the chip's fast internal RAM. The ESP32-P4's **PPA** (a 2D
  copy/scale engine) then scales each strip up 3x into the display's frame
  buffer, while the CPU already draws the next strip. On the bench board this
  runs at a steady 57 frames per second, the panel's own refresh rate.
  Drawing the whole picture in PSRAM first was too slow: the slow part is
  memory traffic, not the CPU.
- **A software "3D" view** (`pd_3d.c`), the trick old racing games used: each
  screen row below the horizon is the snow at one distance, so the ground is
  just a row-by-row picture lookup; trees and flags are flat pictures scaled
  by distance and drawn far to near. Same world and rules as the top view, also
  57 frames per second (CPU about 9 ms per frame).
- **Tilt input that works at any angle**, from the IMU (`common/tab5_imu`).
- **Everything is generated**: the course (strips of slope with trees, gates,
  jumps), the pictures (trees, rocks, the jump, snow are drawn by code; the
  skier is pixel art typed in as text in `pd_art.c`), and the 5x7 pixel font.
- Sound effects through `common/tab5_audio` (a few synthesised tones; the
  speaker only, `tab5_audio_start_speaker()`). `game sound off` mutes them.
- Saving a value across restarts (best score in NVS, the Tab5's settings storage).

Hardware used: display, touch, IMU, speaker.

## Files

| File | What is in it |
| --- | --- |
| `pine_drop.c` | the game loop, frame timing, PPA output, input, menus, remote commands |
| `pd_world.c` | course generation, skier physics, rules, the autoplay bot, top view |
| `pd_3d.c` | the behind-the-skier view |
| `pd_gfx.c` | drawing (fills, sprites, lines, shadows) and the pixel font |
| `pd_art.c` | the pictures, made by code at start-up |
| `pd.h` | shared definitions |

## Testing without touching the board

The game adds a remote command `game` (through `tools/tab5.py`):

```
python tools/tab5.py launch pine_drop      # in the tour
python tools/tab5.py game autoplay on      # a bot skis (it also plays the title screen)
python tools/tab5.py game start            # start a run now (skips the calibrate screen)
                                           # runs driven by autoplay or 'game tilt' never save a best score
python tools/tab5.py game stats            # fps, frame times, score, crashes, input values
python tools/tab5.py game stats reset      # clear the frame-time statistics
python tools/tab5.py game tilt 0.5 1       # steer half right, full tuck (Y -1 = brake)
python tools/tab5.py game tilt off         # back to tilt / touch
python tools/tab5.py game pause | resume | title | calibrate
python tools/tab5.py game view 3d          # behind-the-skier view (2d = top view)
python tools/tab5.py game best reset       # forget the best score
python tools/tab5.py game bench            # time the parts of a frame
python tools/tab5.py game pace 0           # draw as fast as possible (to measure); "vsync" = default
```

To test the real tilt path, feed made-up sensor values to the IMU helper:

```
python tools/tab5.py imu inject 0 -0.71 0.71     # held at 45 degrees
python tools/tab5.py game calibrate               # this is now "straight"
python tools/tab5.py imu inject -0.3 -0.67 0.67  # right edge lowered: steers right
python tools/tab5.py game stats                  # "tilt-in" shows the steer/tuck it reads
python tools/tab5.py imu real
```

## Ideas to ask your Claude for next

- "Add a two-player ghost: record my best run and show it as a see-through skier."
- "Make a night mode with a headlamp cone of light around the skier."
- "Add coins to collect between the gates and a shop for new jacket colours."
- "Show a small map of the next 200 metres at the side of the screen."
- "Add a daily course: the same slope for everyone on the same date."

## Notes for whoever changes it

- The game writes into the display's frame buffer directly
  (`tab5_display_framebuffer()` in `tab5.h`). LVGL still owns the
  top bar. Do not add LVGL widgets on top of the game area: LVGL would draw
  them and the next game frame would paint over them. Draw everything into the
  game picture instead (see `draw_overlay()`).
- The display has one frame buffer that the panel reads all the time, so a
  fast scroll can show a faint horizontal "tear" line now and then (a second
  frame buffer would fix it; not done).
- One game frame per panel refresh: the game waits for the panel's vsync
  (`tab5_display_wait_vsync()`), so it runs at the panel's own rate (~57 Hz on
  the ST7121 panel, ~48 Hz on the ILI9881C one). `game pace HZ` uses a timer
  instead (`game pace vsync` goes back).
