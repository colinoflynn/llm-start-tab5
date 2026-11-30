# AI Detect

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

Small neural networks running **on the Tab5 itself** find people, faces or cats in
the camera picture and draw a box with a score around each one. Nothing is sent to
the internet; no cloud account needed.

- **Model picker**: Person / Face / Cat (Espressif's ready-made models).
- **Speed**: milliseconds per picture and pictures per second, live.
- **Counter**: how many are in view now, and how many *arrived* today (each time
  the number in view goes up, the difference is added; it restarts at midnight
  once the clock is set by Wi-Fi).
- **"Someone appeared" hook**: when the count goes from 0 to 1 or more (confirmed
  in 2 pictures in a row), an event line lights up on screen, the log prints
  `EVENT person appeared`, and, if you set one, a **webhook** (an HTTP POST with a
  small JSON message) goes to a web address of your choice:
  `{"event":"appeared","what":"person","count":1,"time":"21:14:03","device":"a1b2c3"}`.
  It re-arms after nothing was seen for 3 s.

## Try

Stand in front of the Tab5 (Person: whole body or upper body, 1-5 m away), look at
it from ~0.5-1.5 m (Face), or show it a cat (or a cat photo on a phone).
Switch models with the buttons under the picture.

## Speed and size (measured on the bench Tab5)

| | Person | Face | Cat |
|---|---|---|---|
| network alone, 360x640 picture, nothing else running | 59 ms | 61 ms | 59 ms |
| in this demo (camera + live preview share the memory bus) | 160-210 ms | 160-165 ms | ~200 ms |
| + turn/shrink the camera frame (hardware scaler) | ~95 ms | ~95 ms | ~95 ms |
| pictures per second in the demo | 3.2-3.8 | 3.8 | 3.4 |
| first picture after choosing a model (loads it) | +0.1-0.6 s | | |
| PSRAM while loaded | ~0.5-0.9 MB | | |

Flash: esp-dl library ~2.4 MB + models 0.44 / 0.56 / 0.58 MB (person / face / cat),
compiled into the firmware. Tested with photos: people (2 of 3 found in a crew photo, at
72-81 %), faces (3 of 3, 67-86 %), a cat (86 %). Small or blurred people far away (a
street scene) were not found.

## The models

| model | what it finds | from | licence |
|---|---|---|---|
| Person | `pedestrian_detect` 0.3.3, "pico" model, 224x224 input | Espressif, ESP Component Registry | MIT |
| Face | `human_face_detect` 0.5.2, **ESPDet-Pico 224 face model** | Espressif | MIT |
| Cat | `cat_detect` 0.3.1, ESPDet-Pico 224 cat model | Espressif | MIT |

On top of them: `esp-dl` 3.3.15, Espressif's neural-network library (MIT).
Versions are pinned in `idf_component.yml`.

Things learned the hard way (see also the repo's CLAUDE.md):
- `human_face_detect`'s *default* model (MSR+MNP) found **no** faces at all on the
  Tab5 in tests; this demo packs and uses the ESPDet-Pico face model instead
  (`sdkconfig.defaults`, `detect.cpp`).
- The camera is mounted sideways. The models were trained on upright pictures, so
  the frame is turned upright (and shrunk to 360x640) by the hardware scaler first.
- Inference runs in its own low-priority task with a short pause each round. A long
  model run in a busy loop starves the idle task and the task watchdog complains.
- Boxes are drawn with `tab5_cam_draw_rect()` in the preview. (If you draw into an
  esp-dl image with `dl::image::draw_hollow_rectangle()` instead: its colour is raw
  pixel bytes, red in RGB565 is `{0x00, 0xF8}`; `{255, 0, 0}` crashes it.)
- **Flash cost: ~4 MB** (esp-dl library ~2.4 MB, the three models 0.44 + 0.56 +
  0.58 MB). To leave a model out, turn off its `CONFIG_FLASH_...` line in
  `sdkconfig.defaults` (e.g. `# CONFIG_FLASH_ESPDET_PICO_224_224_CAT is not set`),
  delete the build folder and rebuild: its button disappears.

## Adding a model that finds 80 kinds of things (YOLO11n, COCO): do it yourself

Espressif's `coco_detect` component (YOLO11n, 80 everyday object classes: person,
car, dog, bottle, chair, ...) works on this board but is **not included**:

- **Licence**: the component code is MIT, but its weights were exported with
  Ultralytics' tools, and Ultralytics YOLO11 is AGPL-3.0 (or a paid licence). Whether
  that reaches the exported weights is unclear. Decide for yourself before you
  ship it in anything.
- **Speed on this board**: 0.6 s per picture at 320x320, 2.45 s at 640x640 (the
  small models above take ~0.1 s).
- **Size**: 2.99 MB per model file, would fit in the 12 MB app partition, but makes every
  build and flash slower (or give it its own partition).

To add it in your own copy: add `espressif/coco_detect: "==0.4.2"` to
`idf_component.yml`; in `sdkconfig.defaults` add
`CONFIG_COCO_DETECT_MODEL_IN_FLASH_PARTITION=y` and
`CONFIG_FLASH_COCO_DETECT_YOLO11N_320_S8_V1=y`; add a partition line
`coco_det, data, spiffs, , 0x300000` to `partitions.csv` (take the space from
`storage`; changing the partition table erases what is stored there); then in
`detect.cpp` create `new COCODetect(COCODetect::YOLO11N_320_S8_V1)` and use
`r.category` (0 = person ... 79, the COCO class list) as the label. Run it in the
inference task exactly like the others: at 0.6 s per picture the pause per round
matters even more.

## Hardware used

Camera (SC202CS, through `common/tab5_camera`), the P4's hardware scaler (PPA), Wi-Fi
only for the optional webhook.

## Testing without touching the board

Use test pictures (any photo with people, faces or cats; it must be a photo you may
use, e.g. CC0 from Wikimedia Commons):

```
python tools/tab5.py launch ai_detect
python tools/camera.py inject people.jpg        # the camera now "sees" this picture
python tools/tab5.py detect status               # model, ms per picture, count, boxes
python tools/tab5.py detect model face           # switch model (person | face | cat)
python tools/screenshot.py -o detect.png         # boxes on screen
python tools/camera.py real                      # back to the camera
```

| command (`python tools/tab5.py detect ...`) | what it does |
|---|---|
| `detect status` | model, ms per picture, pictures/s, count now/today, last event, boxes |
| `detect model person\|face\|cat` | switch model (same as the buttons) |
| `detect webhook URL` / `detect webhook off` | set (saved on the Tab5) or remove the webhook address |
| `detect reset` | count today = 0 |

Webhook test with a free request inspector: `detect webhook https://webhook.site/<your id>`,
inject a picture with a person, watch the POST arrive.

## Ideas to ask your Claude for next

- "Turn the screen on only while a face is in front of it, off after 30 s."
- "Count people walking past and post the hourly total to a Google Sheet."
- "When a cat appears, take a photo (JPEG) and save it to the SD card with the time in the name."
- "Send a Home Assistant webhook when a person appears after 22:00."
- "Add the dog or hand-gesture model from the ESP Component Registry."
