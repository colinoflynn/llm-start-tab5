# tab5-starter

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

Make the **M5Stack Tab5** do things in the physical world, with Claude Code doing the
embedded programming for you.

The Tab5 is a 5-inch touch tablet built around an ESP32-P4 microcontroller: a small,
always-on computer with a camera, two microphones, a speaker, a motion sensor, a clock
chip, Wi-Fi, a microSD slot and pins for your own sensors and LEDs. It runs one program
(the *firmware*) that you build on your computer and copy onto it over USB (*flashing*).

This repo gives you:

- **The tour**: one firmware with 20 small demos behind a touch menu. Flash it first and
  see what the hardware can do.
- **Every demo as a starting point**: each one is a folder you (or your Claude) can copy
  and change; each has a README with ideas for what to ask next.
- **Tools that let Claude see and drive the real device**: take a screenshot of the
  Tab5's screen, tap and swipe on it, feed a test picture to the camera, read the log.
  Claude can check its own work on the board instead of guessing.
- **One-command setup** for macOS, Windows and Linux, and a **doctor** that says what is
  wrong and how to fix it.

![The tour menu, Pine Drop, Code Scanner, Sound Meter](docs/img/tour-1.png)
![Weather, Tone Pad, Motion Alarm, Level & Motion](docs/img/tour-2.png)

## The demos

★ = a larger demo, good to read as an example of a complete little app.

| Demo | What it does | Hardware it shows |
| --- | --- | --- |
| **Start here** | | |
| [Hello Touch](demos/hello_touch/) | Buttons, a brightness slider and multi-finger drawing | touch screen, backlight |
| [Pine Drop](demos/pine_drop/) ★ | Tilt-to-steer downhill skiing game, 2D and 3D views | motion sensor, fast graphics |
| [Level & Motion](demos/imu_level/) | Bubble level, shake to change colour, turns with the tablet | motion sensor (IMU) |
| [Tone Pad](demos/tone_pad/) | Touch piano and sound effects | speaker |
| **Camera and AI** | | |
| [Camera](demos/camera/) | Live picture, photos, gallery, live effects | camera, JPEG encoder, SD card |
| [Code Scanner](demos/code_scanner/) ★ | Reads QR codes and shop barcodes; joins Wi-Fi, looks up products | camera, speaker, Wi-Fi |
| [AI Detect](demos/ai_detect/) ★ | Neural networks on the device find people, faces, cats | camera, on-chip AI |
| [Motion Alarm](demos/motion_alarm/) ★ | Camera watches; siren, photo and phone alert on motion | camera, speaker, Wi-Fi |
| [Photo Reader](demos/photo_reader/) ★ | Point, tap, get text back: read labels, describe, ask (Claude API) | camera, Wi-Fi, cloud AI |
| **Sound** | | |
| [Sound Meter](demos/sound_meter/) | Level in dB, spectrum, spectrogram, clap counter | microphones |
| [Voice Recorder](demos/voice_recorder/) | Record, play back, see the waveform | microphones, speaker, SD card |
| **Internet** | | |
| [Wi-Fi Clock](demos/wifi_clock/) | Join a Wi-Fi network on the screen, show internet time | Wi-Fi, on-screen keyboard |
| [Weather](demos/weather/) | Fetch a forecast as JSON from the internet and draw it | Wi-Fi, HTTPS |
| [Web Remote](demos/web_remote/) | The Tab5 serves a web page and JSON API you can script | Wi-Fi, web server |
| [Status Board](demos/status_board/) ★ | Tiles for your services: JSON APIs, HTTP checks, MQTT, webhooks | Wi-Fi, HTTPS, MQTT |
| **Sensors and pins** | | |
| [Power Monitor](demos/power_monitor/) | Battery voltage, current and charging, live chart | power monitor chip |
| [Pins & Grove](demos/grove_io/) | Blink an LED, read a button, dim, measure volts, find I2C sensors | GPIO pins, Grove port |
| **Board and files** | | |
| [Files](demos/sd_files/) ★ | Browse SD card and internal storage, view text and pictures | microSD, flash storage |
| [Sleep & Alarm](demos/sleep_alarm/) | Clock-chip alarm, countdown, light/deep sleep and wake-up | real-time clock, power |
| [System Info](demos/sys_info/) | Chip, memory, board variant, flash layout, speed test | the chip itself |

## Quick start

You need the Tab5 and a USB-C cable **that carries data** (many charging-only cables do
not). Plug it into the Tab5's **USB-C** port (the USB-A port next to it is for keyboards
and the like). If the screen stays dark, press the power button once (a short click;
a double click switches it off).

Easiest: open Claude Code in this folder and say *"set this up: follow the README quick
start"*. The steps it will take:

### 1. Try the tour without installing anything big (5 minutes)

Download `tab5-tour-<version>.zip` from the
**[Releases page](https://github.com/colinoflynn/llm-start-tab5/releases/latest)**
and unzip it. It contains the tour for both kinds of ESP32-P4 chip and `flash.py`, which
asks the Tab5 which chip it has and flashes the matching image. All it needs is Python 3
and Espressif's `esptool`:

```
# macOS / Linux, in the unzipped folder
python3 -m venv .venv && .venv/bin/pip install esptool
.venv/bin/python flash.py

# Windows (PowerShell), in the unzipped folder
py -m pip install esptool
py flash.py
```

(No release there yet? Then skip to step 2: step 3 builds and flashes the same tour.
On Linux a "Permission denied" for the port is fixed in
[troubleshooting](docs/troubleshooting.md#permission-denied-linux).)

About 30 seconds later the tour menu appears. Tap a tile; **Back** returns to the menu.
The network demos need Wi-Fi: open **Wi-Fi Clock** and pick your network.

### 2. Install the toolchain (once, 5-20 minutes, ~4 GB of disk)

To change and build the firmware you need Espressif's ESP-IDF v5.5.6 (the SDK and
compiler). One script installs it and is safe to run again:

```
setup/setup.sh                                                        # macOS, Linux
powershell -NoProfile -ExecutionPolicy Bypass -File setup\setup.ps1   # Windows
```

It checks what is missing (Git, Python, on macOS Apple's command line tools and Homebrew),
installs ESP-IDF for the ESP32-P4 only, and test-builds the smallest demo. It never
uses administrator rights itself: when something needs them, it prints the exact command
and stops. Details and what each step prints: [docs/getting-started.md](docs/getting-started.md).
(The Linux script is tested on a clean Ubuntu; the macOS and Windows scripts are written
from Espressif's documentation and have not yet run on a real Mac or PC.)

Then plug in the Tab5 and run the doctor:

```
python3 tools/doctor.py          # Windows: py tools\doctor.py
```

It checks the toolchain, the USB connection, the chip, the firmware and Wi-Fi, and prints
a fix for anything wrong (`--json` for scripts).

### 3. Build, flash, change something

Each command runs in a shell where ESP-IDF is active. From a script or Claude Code, one line:

```
bash -c '. setup/env.sh && idf.py -C tour build flash'     # macOS, Linux
powershell -NoProfile -ExecutionPolicy Bypass -Command ". .\setup\env.ps1; idf.py -C tour build flash"   # Windows
```

(If more than one Espressif board is plugged in, add `-p PORT` with the port `doctor.py`
printed, e.g. `idf.py -C tour -p /dev/ttyACM0 flash`.) The first build takes 2-5 minutes;
after that, changing one file rebuilds in about 10 seconds.
Then ask your Claude something like:

> *"Add a button to hello_touch that turns the screen red for one second, flash it and
> show me a screenshot."*

## Working with Claude on this repo

- **[CLAUDE.md](CLAUDE.md) is written for Claude**: exact commands, the traps that cost
  time, and how to check a change on the real board. You do not need to read it.
- **Claude can see and drive the device.** `tools/screenshot.py` saves the Tab5's screen as
  a PNG that Claude looks at; `tools/touch.py` taps and swipes; `tools/camera.py inject`
  shows the camera a test picture; `tools/monitor.py` reads the log; `tools/tab5.py` opens
  demos, sets Wi-Fi and talks to each demo's test commands. So "build it, flash it, look
  at it, fix it" happens without you in the loop. `tools/selftest.py` runs every demo
  once and reports what broke ("run the self-test and tell me what is wrong").
- **Each demo's README** ends with "Ideas to ask your Claude for next".

Good first prompts, from easy to ambitious:

1. "Change the tour's title to my name and make the tiles orange."
2. "In hello_touch, add a button that plays a beep on the speaker."
3. "Show the temperature in my city from the weather demo in big numbers on its own screen."
4. "Make a marble maze: a ball rolls when I tilt the Tab5 and bounces off walls."
5. "Make the sound meter flash the screen red when it gets louder than -15 dB."
6. "Add a 3-second self-timer button to the camera demo."
7. "Make a new demo: a big clock with the date and the next three events from a URL that serves JSON."
8. "Add a slider on the Web Remote page that sets the Tab5's screen brightness, and show me
   a curl command that does the same from my laptop."
9. "Add a Status Board tile that turns red when my CI pipeline fails (GitHub Actions API),
   and beep when it does."
10. "Have the Tab5 POST every QR code it scans to a webhook on my laptop, and write the
    little Python server that receives them into a CSV."
11. "Photo Reader: read the number on my electricity meter every hour and log it to the SD
    card as CSV; give me a script that plots it." (needs a Claude API key)
12. "I plugged an M5Stack ENV unit into the Grove port: show temperature and humidity, and
    publish them over MQTT every minute."
13. "Make Motion Alarm use the on-device person detector, so only people trigger it, and
    send me a phone notification with the photo."
14. "Turn the Tab5 into a voice memo box: record when someone speaks, upload each recording
    to my computer over Wi-Fi."

## Safety and common sense

- **The pins are 3.3 V.** Never connect 5 V, the red Grove wire or the HVIN pin to a
  signal pin (G0, G1, G49, G50, G53, G54): more than ~3.6 V destroys the chip.
  [Pins & Grove](demos/grove_io/README.md) explains the pins and wiring.
- **Battery.** The Tab5 takes a separate NP-F550-size battery (2 cells, 7.4 V). With one
  fitted, the menu shows a battery symbol and a rough charge % at the top right (a lightning
  mark while charging), and every demo shows a short "Battery low" message at about 15 %
  (6.8 V) and a red "Battery critical, plug in USB-C" bar at about 6.4 V; below about 6 V the
  pack switches itself off. The % and the thresholds are estimates from the voltage
  (`CONFIG_TAB5_BATTERY_*` to change them). The firmware switches charging on at start-up, as
  M5Stack's does, but charging has not been tested with a real battery yet; use M5Stack's
  charger guidance and do not leave a charging battery unattended.
- **What leaves the device.** Several demos talk to internet services (weather, MQTT test
  broker, webhooks, the Claude API when you give it a key). The camera and microphones
  never send anything unless a demo you start does so. Full list:
  [docs/what-leaves-the-device.md](docs/what-leaves-the-device.md).
- **Secrets.** Wi-Fi passwords and API keys are stored on the Tab5 or in untracked local
  files, never in the repo. Keep it that way when you commit.

## Something is wrong?

Run `python3 tools/doctor.py` first. Then [docs/troubleshooting.md](docs/troubleshooting.md):
no USB port, permission denied, black screen, wrong chip revision, Wi-Fi, disk space.

## Restoring the factory firmware

To go back to the demo M5Stack ships: install **M5Burner** (M5Stack's flashing app, from
the M5Stack documentation site, "Download" section), choose **Tab5** in its device list,
download the factory firmware and click **Burn** with the Tab5's port selected. M5Stack's
guide ("Tab5 restore factory" on docs.m5stack.com) first puts the Tab5 into download mode
by holding the power/reset button until the green LED blinks fast; afterwards press the
button **briefly** once to start the new firmware. This repo does not ship M5Stack's firmware.
Flashing this repo never touches the separate Wi-Fi chip (ESP32-C6), so nothing there
needs restoring.

## Licence

MIT, see [LICENSE](LICENSE). Third-party parts keep their own licences (noted in the
demo READMEs; for example the AI Detect models). The cat in the screenshot is a CC0 photo
from Wikimedia Commons.
