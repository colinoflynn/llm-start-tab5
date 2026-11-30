# Motion Alarm

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

The camera watches the room. Arm the alarm, walk away; when something moves, the
Tab5 sounds a siren, flashes the screen red, saves a photo with the time, adds a line
to the event log and, if you set it up, sends a message to your phone.

## What to try

- **Arm**: a 10-second countdown starts (time to leave the picture), then the alarm
  is armed. **Disarm** stops it (and the siren).
- Wave a hand in front of the camera: the moved pixels light up red on the picture
  (a "heat map" that fades out). The line under the state shows how much of the
  picture moved and the level that triggers the alarm.
- **Sensitivity** slider: right = smaller changes trigger the alarm. If the alarm goes
  off by itself (flickering lights, a TV in view), move it left.
- **Draw zone**: then drag a rectangle with your finger on the picture. Only motion
  inside the yellow rectangle counts (e.g. the door, not the window). Tap
  **Clear zone** to watch everything again.
- Photos of each alarm: `/sdcard/motion/EVT_0001.JPG` (or `/storage/motion/...`
  without a card), plus `EVENTS.TXT` with the times. Copy them with
  `python tools/files.py get /storage/motion/EVT_0001.JPG`.

## How it works

Every camera frame is shrunk to a 160 x 90 grey picture and compared, pixel by
pixel, with a "background" picture that slowly follows the scene (each frame moves
it 1/8 of the way towards the new picture), so a sudden change stays visible for a
few frames while a slow change (daylight) is learned. Pixels that changed by more than
a threshold count as moved. The average change of the whole picture is subtracted
first, so the camera's automatic exposure (which brightens/darkens everything a bit)
does not count as motion. The alarm fires when the moved share of the watched area is
above the trigger level in two frames in a row.

Measured on the bench board in a dark room (worst case, high sensor gain): armed for
200 s with the real camera, the most that "moved" in any frame was 0.03 % (no alarm);
the default trigger (sensitivity 60) is 2.1 % of the watched pixels changing by more
than 30 levels. The detector checks ~14 frames per second; the live picture is
limited to 10 frames per second so both fit on the chip's one hardware scaler. The camera's automatic exposure
needs about 1.5 s after the camera starts; detection waits for it. After an alarm,
detection pauses 3 s: the flashing screen lights up the room (the camera is on the
screen side) and would trigger the next alarm.

## Phone notification (optional)

The Tab5 sends an HTTP POST to a web address ("webhook") you choose. The address is
stored on the Tab5 only (in its settings memory, NVS), never in this repository.
Wi-Fi must be set up (see the Wi-Fi Clock demo or `tools/tab5.py wifi set`).

- **ntfy.sh** (free phone push app, no account): install the ntfy app, subscribe to a
  topic with a long random name (anyone who knows the name can read it), e.g.
  `tab5-alarm-7f3k9q2x`, then:

      python tools/tab5.py motion webhook https://ntfy.sh/tab5-alarm-7f3k9q2x

- **Discord**: channel settings > Integrations > Webhooks > copy URL:

      python tools/tab5.py motion webhook https://discord.com/api/webhooks/...

- **Slack**: create an "Incoming Webhook" app, then the same with its
  `https://hooks.slack.com/services/...` URL.
- Anything else (your own server, Home Assistant, IFTTT): the message is sent as
  plain text in the request body. Discord and Slack URLs get the JSON they expect.

**Known issue (bench, 2026-11-30):** once the speaker has been used in a boot (the
siren, or any demo that plays sound), HTTPS requests fail until the next reboot
(`esp-aes: Failed to allocate memory for the array of DMA descriptors`: the chip's
internal RAM is short). Test messages and alarms with `motion siren off` arrived at
ntfy.sh over HTTPS; with the siren on, use a plain `http://` address (works, but
anyone on the network path can read the topic name) until this is fixed in the
shared code.

`python tools/tab5.py motion webhook test` sends a test message (demo must be open),
`motion webhook clear` removes the address. The result of the last send is shown on
screen ("notification sent (HTTP 200)").

## Testing without touching the board

```
python tools/tab5.py launch motion_alarm
python tools/camera.py inject empty_room.jpg     # a still scene instead of the camera
python tools/tab5.py motion arm 3                # arm with a 3 s countdown
python tools/tab5.py motion status               # state, moved %, events, log lines
python tools/camera.py inject room_with_cat.jpg  # "something moved" -> alarm
python tools/tab5.py motion status               # events 1, log "MOTION ..."
python tools/tab5.py motion sens 80              # sensitivity 0..100
python tools/tab5.py motion siren off            # silent alarms (on = default)
python tools/tab5.py motion zone 40 20 120 70    # watch zone in the 160x90 grid (x0 y0 x1 y1)
python tools/tab5.py motion zone clear
python tools/tab5.py motion disarm
python tools/camera.py real
```

## Ideas to ask your Claude for next

- "Only alarm at night: arm automatically at 22:00 and disarm at 7:00."
- "Attach the alarm photo to the notification (ntfy accepts a file upload)."
- "Count how many times per hour something moves and draw a bar chart."
- "Ignore small things like a cat: only alarm if the moving area is bigger than X."
- "Use the AI person detector to alarm only on people, not on moving shadows."

## Hardware used

Camera, screen, touch, speaker (siren), microSD card or internal flash (photos),
Wi-Fi (notification).
