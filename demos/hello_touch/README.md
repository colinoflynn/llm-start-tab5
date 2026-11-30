# Hello Touch

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

**What it shows:** the smallest "it reacts to me" demo, and the shape every demo
has: `start()` builds the screen, `stop()` cleans up. Three buttons count presses
and pick the pen colour, a slider sets the screen brightness, and the drawing area
follows every finger at once (multi-touch, up to 5 fingers).

The code (`hello_touch.c`, ~200 lines) is the best first file to read: LVGL
buttons and a slider, a canvas in PSRAM, raw multi-touch with `tab5_touch_read()`,
and an `lv_timer` for regular updates.

## What to try
- Draw with several fingers at once: each finger gets its own trail.
- Drag the brightness slider; it goes back to the normal level when you leave.

## Hardware used
Screen, touch, backlight.

## Testing without touching the board
```
python tools/tab5.py launch hello_touch
python tools/touch.py tap 360 400                 # a tap where you see a button in a screenshot
python tools/touch.py drag 100 900 600 1100 --ms 400
python tools/screenshot.py -o hello.png
```

## Ideas to ask your Claude for next
- "Add an eraser button and a 'clear' button to Hello Touch."
- "Make the pen width follow how fast I move my finger."
- "Save the drawing as a PNG on the SD card (or /storage) when I press Save."
- "Turn the drawing area into a two-player air-hockey game."
