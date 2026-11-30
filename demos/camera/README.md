# Camera

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

The Tab5's camera live on the screen. Take photos, look at them again, and try
three live effects that change every pixel of every frame.

## What to try

- **Shutter** (big white button): saves a JPEG photo. With a microSD card in the
  slot it goes to `/sdcard/camera/IMG_0001.JPG`, else to the internal flash
  (`/storage/camera/...`). Copy photos to your PC with
  `python tools/files.py get /storage/camera/IMG_0001.JPG`.
- **Photos** (left): the last 6 photos; tap one to see it big, tap again to close.
- **Effect** (top right): No effect / Mirror / Grey / Edges. The effects only change
  the live picture (photos are saved without them). Edges is a Sobel filter: it
  computes, for every pixel, how fast the brightness changes around it.
- **Resolution** (bottom right): 1280x720, 1600x1200, 1600x900. Higher
  resolution = sharper photos but a slower live picture (the chip has to move more
  data for every frame).
- The top line shows the camera frame rate and how many pictures per second reach
  the screen.

## How it works

`common/tab5_camera` does the camera work: the sensor (SmartSens SC202CS) sends raw
frames over MIPI-CSI, the chip's image processor turns them into RGB565 pictures,
and the hardware scaler (PPA) turns them upright and scales them into the screen area
in one pass. The demo's effects run in the preview's overlay hook (`fx_overlay()` in
`camera.c`). Photos are compressed by the chip's hardware JPEG encoder (~35 ms).

## Testing without touching the board

```
python tools/tab5.py launch camera
python tools/camera.py inject my_picture.jpg   # the "camera" now sees this picture
python tools/touch.py tap 360 1045             # shutter (tour layout; see a screenshot)
python tools/camera.py grab -o seen.jpg        # what the camera sees
python tools/camera.py real                    # back to the real camera
python tools/screenshot.py -o shot.png
```

`python tools/camera.py status` shows frame rates and the average brightness.

## Things to check by hand (with light and something in front of the camera)

- Is the picture upright when you hold the Tab5 upright (portrait)? If not:
  `python tools/camera.py orient 90 0 0 --save` (try 90 / 180 / 270).
- Does it feel like a mirror (move your right hand: does the picture's hand on the
  right move)? For a selfie-style mirror: `python tools/camera.py orient 270 1 0 --save`.
- Are the colours right (a red object looks red)?

## Ideas to ask your Claude for next

- "Add a 3-second self-timer button to the camera demo."
- "Make a time-lapse: take a photo every 10 seconds onto the SD card."
- "Add a cartoon effect: fewer colours plus black edges."
- "Show a live histogram of the brightness under the picture."
- "Send each photo to my PC over Wi-Fi as soon as it is taken."

## Hardware used

Camera (SC202CS, 2 MP), screen, touch, microSD card or internal flash, hardware
JPEG encoder and the PPA scaler inside the ESP32-P4.
