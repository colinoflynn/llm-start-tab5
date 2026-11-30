# tab5_camera: the camera helper

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

Every demo that uses the Tab5 camera goes through this component. It switches the
camera on and off (shared between users), hands out frames, draws a fast live
preview inside your LVGL screen, encodes JPEGs, makes small greyscale images for
detection, and lets you replace the camera with a test picture from the PC.

Full API with comments: [`include/tab5_camera.h`](include/tab5_camera.h).

## Using it in a demo

1. `CMakeLists.txt` of your demo: `REQUIRES tab5_core tab5_camera`.
2. Nothing else to configure: the camera driver options are in the repo's
   `sdkconfig.defaults` (camera section), so every build has them.
3. Code:

```c
#include "tab5_camera.h"

static lv_obj_t *s_pv;

static void my_start(lv_obj_t *screen)                  /* display lock held */
{
    tab5_camera_start(NULL);                              /* 1280x720, ~250 ms the first time */
    tab5_cam_preview_config_t pc = { .overlay = draw_boxes, .user = NULL, .fill = true };
    s_pv = tab5_camera_preview_create(screen, 720, 960, &pc);   /* an lv_obj: align it as usual */
    /* start your processing task here */
}

static void my_stop(void)                                 /* display lock NOT held */
{
    /* stop and wait for your task first (it must have released its frames) */
    tab5_camera_preview_delete(s_pv);
    tab5_camera_stop();
}
```

Processing task (detector, barcode reader, motion):

```c
tab5_cam_frame_t f = {0};
while (!stop) {
    if (tab5_camera_get_frame(&f, f.seq, 500) != ESP_OK) continue;   /* waits for a newer frame */
    uint8_t grey[320 * 180];
    tab5_camera_grey_small(&f, 320, 180, grey);           /* ~50 ms */
    tab5_camera_release_frame(&f);                        /* release soon: buffers are shared */
    ... work on grey ...
}
```

Rules:
- Frames are **read-only** and shared by all users; RGB565 little-endian
  (`uint16_t`, red in the top 5 bits), same layout as the screen, the JPEG encoder,
  the PPA and esp-dl's `DL_IMAGE_PIX_TYPE_RGB565LE`. No byte swapping anywhere.
- Frames are in **sensor orientation** (landscape 1280x720). The preview turns them
  upright (see Orientation). Map coordinates with
  `tab5_camera_preview_frame_to_view()` / `..._view_to_frame()`.
- Release every frame you got. Holding all buffers stalls the camera. If you hold a
  frame for a long time (a 600 ms detector), copy what you need and release it, or
  start the camera with `.buffers = 4`.
- `tab5_camera_start()` is counted; call `tab5_camera_stop()` once per successful
  start. The first user decides the mode (resolution); later users get that mode.
- Call `tab5_camera_preview_delete()` in stop() (it waits for the preview task);
  never delete the preview object yourself.
- Overlay callback: runs in the preview task, gets the preview pixels after the
  camera picture was put there. Draw with `tab5_cam_draw_rect()`,
  `tab5_cam_fill_rect()` (alpha) or your own loops; no LVGL calls there. For text
  on top of the picture use normal LVGL labels as children of the preview object.
- Auto exposure needs ~1.5 s after start: `tab5_camera_settled()`.
- The preview and `tab5_camera_grey_small()` / `tab5_camera_ppa()` share ONE hardware
  scaler (~45 ms per full frame). A full-speed preview (20 fps) uses almost all of
  it; if your own processing also needs it, limit the preview with
  `.max_fps = 10` (motion_alarm: preview 10 fps + detector ~14 checks/s).
- With 3 frame buffers, a preview plus one consumer can starve the camera a little
  (the camera then delivers ~13-21 instead of 30 fps). Start with `.buffers = 4`
  if you hold frames long; each buffer is 1.8 MB of PSRAM at 1280x720.

## Preview speed (measured on the bench board)

The preview is an `lv_canvas` that sits in your screen like any widget (under the
tour's Back bar, with buttons and labels on top). Each frame the hardware scaler
(PPA) rotates and scales the camera frame into one of two PSRAM buffers in a single
pass; LVGL then copies it to the screen together with the rest of the UI.

Measured on the bench board (1280x720 camera, preview 720x1040, standalone):
**20.6 frames/s on screen**, camera delivering 20.8 frames/s (`camera.py status`).
That equals the camera spike's best "direct to frame buffer" number (20.8), and
beats its full-screen LVGL canvas (15.0), because the PPA work and LVGL's copy
overlap (double buffer) and the rectangle is smaller than the whole screen. The
limit is PSRAM bandwidth: one PPA pass over a 1.8 MB frame is ~45 ms. Per-pixel
work in the overlay costs frame rate: the camera demo's grey effect drops it to ~9 fps,
its Sobel edge filter (every pixel, 3x3) drops to ~7 fps.
So there is no direct-to-frame-buffer mode: it would be no faster here and would
fight with LVGL over the same pixels.

## Memory

- PSRAM: 3 frame buffers (5.5 MB at 1280x720) while the camera runs, plus 2 preview
  buffers (2 x w x h x 2 bytes). All freed by stop / preview_delete.
- Internal RAM: the first start keeps ~14 KB of drivers (camera/ISP, JPEG, PPA)
  installed until reboot; while running, the helper's tasks have their stacks in
  PSRAM. Keep it that way: HTTPS needs ~40 KB of internal RAM, and on the bench
  HTTPS requests failed while a camera demo had pushed free internal RAM below ~80 KB.
  The root `sdkconfig.defaults` moves the ISP control task's 16 KB stack to PSRAM for this reason.

## Orientation (check this once with a real scene)

The camera is mounted sideways relative to the portrait screen. Default: rotate
270 degrees counter-clockwise, no mirror (the BSP's `BSP_CAMERA_ROTATION`).
Not yet checked against a real scene (the bench was dark). To change it:

- one line in the repo `sdkconfig.defaults` or `sdkconfig.local` (then delete the build folder):
  `CONFIG_TAB5_CAMERA_ROTATION=90`, `CONFIG_TAB5_CAMERA_MIRROR_X=y`;
- or without rebuilding: `python tools/camera.py orient 90 1 0 --save` (stored on
  the Tab5, wins over the build setting; `orient reset` forgets it);
- or in code: `tab5_camera_set_orientation(90, true, false)`.

## Testing without touching the board

```
python tools/camera.py status            # running, size, fps, preview fps, mean brightness, injected
python tools/camera.py grab -o seen.jpg  # what the camera (or the test picture) shows now
python tools/camera.py inject scene.jpg  # every camera user now sees this picture
python tools/camera.py inject b.jpg      # switch to another one (e.g. "something moved")
python tools/camera.py real              # back to the sensor
```

The injected picture is decoded by the hardware JPEG decoder into the same RGB565
layout, scaled to the camera size, and delivered through the same frame path at
the sensor's pace (30 fps), with `f.injected = true`. By default the picture is
taken as "what the screen should show" and turned back into sensor orientation;
`--raw` takes it as a sensor frame (e.g. one saved with `grab --raw`).
Baseline JPEG only (Pillow converts others automatically on the PC).

An injected picture replaces only what the camera users see: the sensor, the ISP
and auto exposure / white balance still run on the real scene. So also test with
the real sensor (`camera.py real`), and open the camera again from another camera
demo: `tools/selftest.py --camera-cycle-only` does both and checks that frames
arrive (`cam status` lines `frames`, `starts N failed M`, `last_error`).

Remote command behind it: `cam status | inject SIZE [upright|raw] | real |
grab [upright|raw] [Q] | orient [ROT MX MY [save]] | orient reset | start [MODE] | stop |
stats [reset] | ccm [off|fit [PCT]] | awb [ipa|patch] | light R G B [PCT]|off`.

## Colours (white balance on ESP32-P4 below v3.0)

On P4 chips below v3.0 the ISP has no separate white-balance stage: esp_video
multiplies the auto-white-balance gains into the ISP colour matrix (CCM), and a
matrix entry must stay within +-4. With the SC202CS tuning shipped by
esp_cam_sensor the product is above 4 in most light (indoor ~3000 K: blue entry
~6; daylight: red entry ~4.1-4.8). The ISP driver then refused the whole matrix
(`ISP_CCM: Matrix[2][2] value 6.2 is out of range`, `failed to set white
balance`) and kept the identity or an old one: a green-yellow picture.

`src/ccm_fit.c` fixes that without touching managed components: the linker
routes esp_video's calls of `esp_isp_ccm_configure()` through it (`--wrap`, see
`CMakeLists.txt`). A matrix that fits goes through unchanged. One that does not
is brought into range so that white stays white: first up to 20 % of brightness
is given up (whole matrix scaled; colours exact), then colour saturation
(blend towards the pure white-balance matrix). Daylight keeps full colour and is
at most ~20 % darker; ~3000 K indoor light keeps ~80 % of the colour correction;
very warm bulbs get mainly white balance. Settings: `CONFIG_TAB5_CAMERA_CCM_FIT`,
`CONFIG_TAB5_CAMERA_CCM_MIN_SCALE` (Kconfig), or at run time
`python tools/camera.py ccm off | fit [PCT]` (not saved). On v3.x chips (own
gain stage, range +-16) the code only counts.

Checking colours without a person: `python tools/camera.py stats` prints the mean
R G B of the frame centre and of the whole frame (`rg`/`bg` = red/green and
blue/green; about 1.0 on a white or grey surface), the sensor exposure and gain,
the white-balance gains and matrix the auto white balance asked for, the matrix
the ISP really got (`saturation`, `brightness` kept), and how many matrix
updates were over the limit / fitted / `rejected` (should stay 0).
`python tools/camera.py light 255 255 255` makes the whole screen a light
(`light off` restores it). `stats` also shows what the auto white balance saw:
the number of "white patches" and their raw red/green and blue/green, and the
gains it chose. The IPA does not use the inverse of that raw colour directly: it
moves it onto its colour-temperature curve first. Under light far from that
curve (the dark bench: raw 0.84 / 0.58, gains chosen for ~2900 K) the result is
a blue-violet picture even with fitting. `python tools/camera.py awb patch` is a
test mode that takes the gains straight from the white patches instead (`awb
ipa` = normal, the default after a reboot).

The stored white balance is kept when the camera restarts (with fitting on): the
IPA re-sends gains only when they change, so resetting them left a restarted
camera in unchanged light with no white balance at all (yellow picture).

## Costs (1280x720 frame, from the camera spike)

| what | time |
|---|---|
| PPA rotate/scale of a full frame (preview, any downscale) | 41-47 ms |
| `tab5_camera_grey_small()` 320x180 | ~50 ms |
| `tab5_camera_grey_crop()` full frame | ~100 ms (a band: proportional) |
| HW JPEG encode q80 | 34-39 ms (+47 ms with `upright`) |
| camera, 3 buffers | 5.5 MB PSRAM (1600x1200: 11.5 MB) |
| preview 720x960 | 2 x 1.4 MB PSRAM |

This chip revision's PPA cannot output greyscale (needs P4 v3), hence PPA RGB565
downscale + software grey.
