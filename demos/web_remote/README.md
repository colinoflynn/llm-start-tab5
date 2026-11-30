# Web Remote

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

**What it shows:** the Tab5 is a little web server on your network that you can
script. Open the address shown on its screen (or scan the QR code) with a phone or a PC
on the same network and you get a page that can:

- change the text and the background colour on the Tab5's screen,
- press the big orange button on the Tab5 (and see how often it was tapped on the Tab5),
- show live values from the Tab5: uptime, free memory, Wi-Fi signal and the motion sensor (tilt).

The page is just `page.html` (compiled into the firmware) calling a small JSON API.
You can call the same API from a terminal, a script or your CI.

## The JSON API

Replace `192.168.1.50` with the address on the Tab5's screen.

```sh
# read everything
curl http://192.168.1.50/api/state
# {"uptime_s":19,"free_internal":141543,"free_psram":29954976,"rssi":-51,"ip":"192.168.1.50",
#  "text":"Hello!","color":"#1c2733","web_presses":0,"tablet_presses":0,
#  "sensors":{"tilt_x":-0.032,"tilt_y":0.033,"accel_z_g":0.996}}

# show a message (both fields optional; colour as #rrggbb)
curl -X POST http://192.168.1.50/api/message -d '{"text":"Build passed","color":"#1f8a4c"}'

# press the button on the Tab5's screen
curl -X POST http://192.168.1.50/api/press
```

From Python (standard library only):

```python
import json, urllib.request
req = urllib.request.Request("http://192.168.1.50/api/message", method="POST",
                             data=json.dumps({"text": "Deploy done", "color": "#2a6fb0"}).encode())
print(json.load(urllib.request.urlopen(req)))
```

The server only runs while this demo is open, and only on your local network: anyone on
the same network can use it (there is no password), so do not put it on a network you do not trust.

## What to try
- Scan the QR code with your phone, type a message, pick a colour, press Send.
- Tap the orange button on the Tab5 and watch the counter on the web page.
- Tilt the Tab5 and watch `tilt_x` / `tilt_y` change on the web page.
- Make your build script `curl` a red or green message to the Tab5 when it finishes.

## Hardware used
Screen and touch, Wi-Fi, motion sensor (IMU, via `common/tab5_imu`).

## Adding more live values
`add_sensor_values()` in `web_remote.c` is the hook: every value you add there with
`cJSON_AddNumberToObject(sensors, "name", value)` appears in `/api/state` and on the page.

## Testing without touching the board
Everything can be driven from a PC on the same network with the curl commands above
(the bench test used exactly those), plus `python tools/touch.py tap 360 1000` to tap the
Tab5's own button and `python tools/screenshot.py -o shot.png` to see the result.
The motion values follow `imu inject ...` (see `common/tab5_imu/include/tab5_imu.h`).

## Ideas to ask your Claude for next
- "Add a slider on the web page that sets the Tab5's screen brightness."
- "Add POST /api/beep that plays a short tone on the Tab5's speaker."
- "Show a list of the last 10 messages on the Tab5 with the time they arrived."
- "Make the Tab5 reachable as http://tab5.local using mDNS."
- "Add GET /api/screenshot that returns the screen as a PNG."
