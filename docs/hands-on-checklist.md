# Hands-on checklist (15 minutes, with the Tab5 in your hands)

Everything in this repo was tested on a real Tab5 by software only: injected
camera pictures, injected sensor values, injected taps, the microphones
listening to the speaker. Nobody was in the room, the room was dark, the board
lay flat, there was no SD card and no battery. These checks need a person. Do
them in this order with the tour firmware running; each says what to do if it
is wrong. Commands are run from the repo root (see CLAUDE.md for the shell).

| # | Check | How | If wrong |
|---|---|---|---|
| 1 | **Touch and screen** | Menu: scroll, open Hello Touch, draw with 3 fingers. | Screenshot + `python tools/doctor.py`; panel variant is in `tools/tab5.py info` (`board_version`). |
| 2 | **Camera upright** | Open Camera, point it at something with a clear "up". | `python tools/camera.py orient 90 0 0 --save` (try 90/180/270), saved on the Tab5. To bake it in: `CONFIG_TAB5_CAMERA_ROTATION` in `sdkconfig.defaults`, delete the build folder. |
| 3 | **Camera mirror / colours** | Raise your right hand: on screen it should be on the right side as seen by the camera (not like a mirror). Skin and a red object look right. | `python tools/camera.py orient 270 1 0 --save` (2nd number = mirror left-right, 3rd = up-down). Colour cast: report it, the ISP setup is in `common/tab5_camera/src/camera.c`. |
| 4 | **Tearing** | Camera preview and Pine Drop while moving fast: a horizontal "cut" line now and then? | Known: one frame buffer. Pine Drop already waits for vsync. Fix = second frame buffer (ask Claude: "add double buffering for direct frame-buffer demos in tab5_core"). |
| 5 | **IMU signs** | Open Level & Motion. Tilt the RIGHT edge down: `python tools/tab5.py imu status` shows screen x < 0 (and the bubble moves up-hill, like a real level). Tilt the BOTTOM edge down: y < 0. | Negate `SCREEN_X` / `SCREEN_Y` in `common/tab5_imu/src/tab5_imu.c` (lines ~54-55). Gyro: turn the tablet clockwise on the table and check `imu status` gyro z sign matches the README. |
| 6 | **Game feel** | Pine Drop: hold the Tab5 at your natural angle, tap to calibrate, ski. Steering too twitchy / too slow? Full steer at ~21 degrees. | `demos/pine_drop/pine_drop.c` line ~259: `dead(roll - cal, 1.5f) / 20.0f` = 1.5 degree dead zone, full steer at 21.5 degrees; `game calibrate` re-centres. |
| 7 | **Speaker by ear** | Tone Pad: keys and all 8 effect buttons; Volume slider. Pine Drop sounds. Code Scanner beep. | `python tools/tab5.py audio test` measures the loopback; volume default in `common/tab5_audio` (`.volume = 60`). |
| 8 | **Microphones** | Sound Meter: speak, clap 3 times (clap counter 3). Voice Recorder: record 5 s, play back, Delete. | `audio status` shows both mic levels; gain `python tools/tab5.py audio gain 24` (0..37.5 dB). |
| 9 | **Real QR code and barcode** | Code Scanner at 15-30 cm: a QR code on a phone screen, a food product barcode (needs Wi-Fi for the product name), a Wi-Fi QR code (it offers to join). | Move closer/further; good light. Product not found = not in Open Food Facts. |
| 10 | **Real AI detection** | AI Detect: a person, a face (model face), a cat photo on a phone. Boxes in the right place? | Wrong place = camera orientation (check 2 first). Thresholds in `demos/ai_detect/detect.cpp`. |
| 11 | **Motion alarm in a lit room** | Arm, walk past at 2-3 m: siren, photo, phone alert (set a webhook, e.g. ntfy.sh, see its README). | `python tools/tab5.py motion sens 80` (more sensitive) or 40; `motion siren off` for silent. |
| 12 | **QR on Web Remote** | Open Web Remote, scan its QR code with a phone on the same Wi-Fi: the page opens; buttons work. | The page is `demos/web_remote/page.html`. Phone on another network (guest Wi-Fi) cannot reach it. |
| 12b | **Web Remote / Status Board in a real browser** | Open `http://<board IP>/` from a laptop; Status Board's `/config` page accepts your own JSON. | Pages: `demos/web_remote/page.html`, `demos/status_board/README.md`. |
| 12c | **Photo Reader with the real Claude API** | `python demos/photo_reader/set_key.py` (stores your key on the Tab5), Capture a label. Or the local helper (`helper/photo_helper.py`, Tesseract mode needs Tesseract installed). | Both paths were only tested with stand-ins: report what the error line says. |
| 13 | **SD card** | Insert a FAT32 card (32 GB or less is safest). Files demo shows it; Camera saves photos to it; Voice Recorder saves there. | `python tools/files.py ls /sdcard`; exFAT/64 GB+ cards may need reformatting to FAT32. |
| 14 | **Battery and charging** | Fit the NP-F550 battery, plug USB: Power Monitor shows positive current (charging). Unplug: it runs on battery. | Charging is switched on at start-up (`CHG_EN`, `common/tab5_core/src/board.c` `charger_enable`, copied from M5Stack's firmware, never tested here). `python tools/tab5.py power charge on`. |
| 14b | **Battery indicator** | With the battery fitted, the menu shows a battery symbol with a % at the top right (not touching the title or tiles). On battery the % is plausible (fresh full pack ~90-100 %, `tools/tab5.py battery` ~8.0-8.3 V; it reads lower under load). Plug USB-C: a yellow lightning mark appears within ~2 s and `battery` says `charging yes`, mA positive. Remove the battery: the symbol disappears. | Send the output of `python tools/tab5.py battery` (on battery and while charging) and a screenshot. Percent curve: `CURVE` in `common/tab5_core/src/battery.c`. |
| 14c | **Low-battery warnings** | Cannot be forced without draining the pack for hours. Test with pretend values instead, battery fitted or not, USB unplugged or plugged: `python tools/tab5.py battery inject 7.9 -500`, then `battery inject 6.7 -700`: after ~5 s a "Battery low" message appears (closes after 10 s or on tap). `battery inject 6.3 -700`: a red "Battery critical" bar at the bottom. `battery inject 7.5 800`: lightning mark, warnings gone. Try it inside a demo too. `battery real` when done. | Thresholds: `CONFIG_TAB5_BATTERY_LOW_MV` / `_CRITICAL_MV` (menuconfig, "Tab5 starter"). If a real pack ever warns too early or the tablet dies without a warning, note the voltage `battery` showed. |
| 15 | **Touch wake** | Sleep & Alarm: "Screen off until alarm" (light sleep), then touch the screen: it should wake. | Touch wake works from light sleep only (GPIO 23). Report if not. |
| 16 | **Power off until alarm** | Sleep & Alarm with a 2-minute alarm, "Power off until alarm". It should switch itself on again. | If it stays off: press the power/reset button once. Experimental (RTC alarm wiring); report it. |
| 17 | **Power/reset button** | Single click = on/restart, double click = off, hold until the green LED blinks = download mode (screen black, no log; a single click leaves it). | Nothing to fix; just know it. |

Done? Note anything wrong in an issue or ask your Claude to fix it with the
hint in the last column, then rebuild and flash the tour.
