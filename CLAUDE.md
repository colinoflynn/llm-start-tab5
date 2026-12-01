# CLAUDE.md: working in tab5-starter

You are helping someone who is NOT an embedded engineer get things running on an
M5Stack Tab5: ESP32-P4 main chip, ESP32-C6 Wi-Fi chip (2.4 GHz only), 5" 720x1280
portrait touch screen, camera, 2 microphones, speaker, IMU, RTC, power monitor, microSD,
Grove/expansion pins, USB-C. They want visible results fast. Explain in plain words,
change as little shared code as possible, and **check every change on the board with the
tools below before saying it works** (screenshot + log; say what you could not check).

## Layout

```
common/tab5_core/     board start-up, demo registry, tour menu, USB remote control,  tab5.h, tab5_demo.h,
                      battery reading + indicator + low-battery warnings            tab5_battery.h
common/tab5_wifi/     Wi-Fi in one call, internet time, HTTP GET, Wi-Fi picker UI   tab5_wifi.h
common/tab5_net/      HTTP(S) requests + JSON, small web server                     tab5_net.h
common/tab5_camera/   camera frames, live preview widget, JPEG, PPA scaler, inject  tab5_camera.h
common/tab5_audio/    mics + speaker, tones/WAV, levels/spectrum, inject            tab5_audio.h
common/tab5_imu/      accelerometer/gyro in screen axes, inject                     tab5_imu.h
common/tab5_storage/  /storage (internal flash) and /sdcard, USB file transfer      tab5_storage.h
demos/<name>/         one demo per folder (ESP-IDF component) + standalone/ project + README.md
demos/TEMPLATE/       copy this to start a demo (docs/adding-a-demo.md)
tour/                 the firmware with every demo and a menu: flash this
tools/                PC side (Python): doctor, chiprev, monitor, screenshot, touch, tab5, files, camera, selftest
prebuilt/             flash.py (flash release images without ESP-IDF), package.py (make them)
setup/                setup.sh / setup.ps1 (installs ESP-IDF 5.5.6), env.sh / env.ps1 (activate it)
cmake/                tab5.cmake (shared project setup), chiprev-v1/v3.defaults
sdkconfig.defaults    build options for every project;  partitions.csv: 16 MB flash layout
docs/                 getting-started, troubleshooting, adding-a-demo, hands-on-checklist, what-leaves-the-device
```

A new demo = a new folder in `demos/`; the tour finds it by itself (menu order/heading:
`.order`, `.group` in `TAB5_DEMO`). Rules and API: `docs/adding-a-demo.md` (read before writing a demo).

The menu shows a small tagline under its title (`TAB5_MENU_TAGLINE` at the top of
`common/tab5_core/src/app.c`). The first time you add or change something for the user,
also change it once: "A custom board by <name>" if you know their name, otherwise `""`
(no line). If it is no longer the default text, leave it alone. No need to ask; one line in your summary.

## Commands (run from the repo root)

Claude Code's shell keeps no state, so activate ESP-IDF in every command:

```
macOS/Linux: bash -c '. setup/env.sh && idf.py -C tour build'
Windows:     powershell -NoProfile -ExecutionPolicy Bypass -Command ". .\setup\env.ps1; idf.py -C tour build"
```

Below, `ENV` means that prefix. The Python tools need only pyserial (in the ESP-IDF env).

```
python tools/doctor.py [--json]                     # FIRST when anything is odd: PC, board, chip, Wi-Fi (exit 0 ok/2 notes/1 problem)
ENV idf.py -C tour build                            # build the tour (first ~2.5 min, then ~15 s)
ENV idf.py -C tour -p PORT flash                    # flash it (~40 s, 7.3 MB); ALWAYS pass -p (see traps)
ENV idf.py -C demos/<name>/standalone build         # one demo alone (smaller, ~8 s flash)
ENV idf.py -C tour -B tour/build-v3 -DTAB5_CHIP_REV=v3 build    # for ESP32-P4 v3.x chips
python tools/chiprev.py detect | check BUILD_DIR    # which chip revision; does this build fit it (exit 2 = no)
python tools/monitor.py --reset --seconds 15        # reboot, print the boot log, exit (3 = crash seen)
python tools/monitor.py --seconds 30 --until "text"
python tools/screenshot.py -o shot.png [--scale 2]  # the screen as PNG: LOOK at it
python tools/touch.py tap X Y | drag X1 Y1 X2 Y2 --ms 300      # x 0..719, y 0..1279
python tools/tab5.py info | demos | launch NAME | back | help  # help lists every remote command
python tools/tab5.py wifi status | scan | set "SSID" "PASSWORD" | test | forget
python tools/tab5.py wifi ps status | on | off | default        # Wi-Fi power save (default off, see traps)
python tools/tab5.py wifi reconnect                            # drop and re-join the network (tests)
python tools/tab5.py wifi rtt http://HOST:PORT/ 20             # 20 plain-HTTP fetches, times in ms
python tools/tab5.py tz "AST4ADT,M3.2.0,M11.1.0"               # time zone (POSIX TZ); default Halifax, NS
python tools/tab5.py battery [inject VOLTS MA | real]          # battery status / pretend a battery (+mA = charging)
python tools/files.py ls /storage | get PATH | put LOCAL /storage/x | rm PATH
python tools/camera.py inject pic.jpg | real | grab -o seen.jpg | orient [ROT MX MY --save] | stats
python tools/selftest.py [--passes 3 --full] [--only a,b]  # run every demo, drive it, report what broke (~5 min/pass)
                                                    # + network check (~1.5 min; --network-only) + camera re-open
                                                    # check (~3 min; --camera-cycle-only) + battery
                                                    # check with injected values (~40 s; --battery-only)
python tools/tab5.py texts                          # visible text labels of the current screen (error messages)
python prebuilt/flash.py [-p PORT]                  # flash a release image, keeps saved Wi-Fi
setup/setup.sh                                       # (re)install ESP-IDF; safe to re-run
# env.sh / env.ps1 work without setup having run if ESP-IDF 5.5 is already installed
# ($IDF_PATH, ~/esp/esp-idf-v5.5.6, ~/esp/esp-idf, ...): never source ESP-IDF's export.sh yourself
```

Port: the tools find the Tab5 alone if it is the only Espressif USB device (id 303a),
else `-p PORT` or `$TAB5_PORT`. Linux `/dev/ttyACM0`, macOS `/dev/cu.usbmodem...` (cu., not
tty.), Windows `COM5`. Never `idf.py monitor` from an agent (interactive): use tools/monitor.py.

## Verify on the board (every change)

1. Build; fix every warning in code you wrote.
2. Flash, `python tools/monitor.py --reset --seconds 15`: expect `tab5_app: ready: N demo(s)`,
   no `Guru Meditation` / `abort()` / `Backtrace:` / `rst:` loop.
3. `python tools/tab5.py launch NAME`, `python tools/screenshot.py -o s.png`, LOOK at it
   (upright, colours, text not cut off). Drive it: taps at coordinates from the screenshot,
   the demo's remote commands (its README, "Testing without touching the board").
4. Open/close it 5 times: `tools/tab5.py info` `heap_internal`/`heap_dma`/`heap_psram` stay flat.
5. Before handing over: `python tools/selftest.py` (all demos, ~8 min); look at `selftest-out/*.png`.
   It fails (exit 1) on error text on screen and on camera demos that get no real frames.
6. Tell the user what you checked and what needs a human (`docs/hands-on-checklist.md`).

Injection (test without a person): `camera.py inject` (camera sees a picture,
`tools/testdata/`), `tab5.py audio inject tone 1000 30 | wav claps | real`, `tab5.py audio test`
(speaker -> mic loopback), `tab5.py imu inject AX AY AZ | play shake | real`,
`tab5.py battery inject V MA | real` (= `power inject`/`power real`: both drive the menu's battery
indicator and the low-battery warnings), `tab5.py grove input 1 | analog 1650 | real`, `tab5.py tap/drag`.

## Helper APIs (one line each; full comments in the headers)

| Header | What you get |
|---|---|
| `tab5.h` | `tab5_lock/unlock` (LVGL from your tasks), backlight, `tab5_touch_read` (all fingers), RTC + time zone, `tab5_log_heap`, `tab5_board_version()`, `tab5_display_framebuffer/refresh_hz/wait_vsync`, `tab5_remote_add_command/reply`, `tab5_app_on_start` |
| `tab5_battery.h` (in tab5.h) | `tab5_battery_get` (present, volts, mA, charging, percent estimate, state none/ok/low/critical; cached, once a second), shortcuts `tab5_battery_present/volts/ma/charging/percent/state`, `tab5_battery_sample` (fresh I2C reading, from a task), `tab5_battery_inject/inject_off` |
| `tab5_demo.h` | `TAB5_DEMO(name, .title, .description, .icon, .order, .group, .start, .stop)`, `tab5_demo_launch/back` |
| `tab5_wifi.h` | `tab5_wifi_connect(ms)`, state/listeners, scan, `tab5_time_sync`, `tab5_http_get`, `tab5_wifi_picker_create`, `tab5_wifi_started`, C6 version, `tab5_wifi_set_power_save` |
| `tab5_net.h` | `tab5_net_get_json`, `tab5_net_post_json`, `tab5_net_request` (any method/headers), JSON path helpers, `tab5_net_server_start/stop` (web server), `tab5_net_device_id` |
| `tab5_camera.h` | `tab5_camera_start/stop`, `get_frame/release_frame`, preview widget + overlay, grey/crop for vision, JPEG encode/decode/save, `tab5_camera_ppa` (scale/rotate) |
| `tab5_audio.h` | `tab5_audio_start` (mics+speaker) / `start_speaker` (speaker only), mic readers, `tone/tone_ex/play_wav/play_file`, volume/gain, dBFS, spectrum |
| `tab5_imu.h` | `tab5_imu_start(hz)`, `tab5_imu_read` (g and deg/s in screen axes) |
| `tab5_storage.h` | `tab5_storage_sd_mount/unmount` (ref-counted), `best_path()` ("/sdcard" or "/storage"), space, mkdirs |

## How do I... (copy from this demo)

| Wish | Start from |
|---|---|
| buttons, slider, drawing, multi-touch | `demos/hello_touch` (smallest; read first) |
| fast full-screen graphics / game, tilt control, sound effects | `demos/pine_drop` |
| tilt / shake / orientation | `demos/imu_level` |
| play tones, sound effects | `demos/tone_pad` |
| listen: level, spectrum, clap detection | `demos/sound_meter` |
| record and play audio, save WAV | `demos/voice_recorder` |
| camera preview, photos, gallery, effects | `demos/camera` |
| read QR/barcodes | `demos/code_scanner` |
| on-device AI (people, faces, cats) | `demos/ai_detect` |
| motion detection + phone notification (webhook) | `demos/motion_alarm` |
| send a photo to the Claude API | `demos/photo_reader` |
| join Wi-Fi, show time | `demos/wifi_clock` |
| fetch JSON from a web API | `demos/weather` |
| control the Tab5 from a browser / curl | `demos/web_remote` |
| dashboard of web checks, MQTT, webhooks | `demos/status_board` |
| GPIO, PWM, ADC, I2C sensors on Grove | `demos/grove_io` |
| battery / current, battery % in your demo | `demos/power_monitor`, `tab5_battery.h` |
| files on SD card / internal flash, image viewer | `demos/sd_files` |
| alarms, sleep, wake-up | `demos/sleep_alarm` |
| chip/board facts, benchmark | `demos/sys_info` |

## Traps (each one cost real time)

**Build system**
- Chip revision: ESP32-P4 < v3.0 and >= v3.0 need different firmware; a wrong one does not boot
  (bootloader "chip revision not supported", or black screen). Default build is v1
  (every Tab5 so far; bench: v1.3). For v3: `-DTAB5_CHIP_REV=v3` with its own `-B` folder, or a line
  `TAB5_CHIP_REV=v3` in untracked `tab5.local`. `tools/chiprev.py check BUILD` before flashing.
  A build folder made for the other revision stops with a CMake error (by design).
- `sdkconfig` lives in the build folder and is made from `sdkconfig.defaults` (+ demo
  `sdkconfig.defaults`, `cmake/chiprev-*.defaults`, untracked `sdkconfig.local`) only when
  missing. After changing any of them: delete the build folder (or `idf.py fullclean`).
- A demo's `sdkconfig.defaults` also applies to the tour: harmless options only. Common ones
  (camera, TLS in PSRAM, long file names, QR widget, PNG, C++ exceptions) are already in the root file.
- Demo component needs `WHOLE_ARCHIVE` (else it silently vanishes from the menu). Folder name
  = component name: unique, not `camera`, `audio`, `wifi`, `lvgl`...
- `managed_components/` + `dependencies.lock` appear per project on first build (~330 MB
  each, internet needed). Delete `demos/*/standalone/managed_components` and old build folders.
- `idf.py flash` without `-p` scans ports and can flash ANOTHER Espressif board: always `-p`.
- `EMBED_FILES "page.html"` gives symbols `_binary_page_html_start` / `_end` (dots and dashes
  become `_`; folder names are dropped).
- Image size: tour 7.3 MB of the 12 MB app partition (esp-dl + models ~4 MB).
- Static data in internal RAM is precious: big zero-initialised arrays get `EXT_RAM_BSS_ATTR`
  (`esp_attr.h`); a library's `.bss` can be moved with a `linker.lf` (see demos/ai_detect).

**Memory**
- Internal RAM is the scarce resource (PSRAM 32 MB is plenty). Menu with Wi-Fi up:
  ~170 KB internal free, ~135 KB of it DMA-capable. `tab5.py info` shows `heap_internal`,
  `heap_dma` (what drivers and HTTPS need), `heap_psram`.
- HTTPS needs DMA-capable internal RAM for the AES engine (`esp-aes: Failed to allocate memory
  for the array of DMA descriptors` = it ran out). Keep `heap_dma` above ~40 KB.
- `malloc()` of > 512 bytes goes to PSRAM (`CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=512`). Ask for
  internal RAM explicitly only when needed (`MALLOC_CAP_INTERNAL`, `MALLOC_CAP_DMA`).
- Task stacks: `xTaskCreate` stacks are internal; big stacks in PSRAM with
  `xTaskCreatePinnedToCoreWithCaps(..., MALLOC_CAP_SPIRAM)`. A PSRAM-stack task must NOT write
  flash (/storage, NVS: cache is off during flash writes) and must not delete itself:
  `vTaskDeleteWithCaps(handle)` from stop().
- `tab5_wifi_connect_to(save=true)` writes NVS from the calling task: internal stack needed.
- Camera and audio drivers keep ~13-15 KB internal each after their first start (by design).
- Measured in the tour (selftest, Wi-Fi up): most demos leave 120-135 KB internal / 85-95 KB DMA;
  Pine Drop ~86/48 KB, Status Board ~105/68 KB, AI Detect ~105/69 KB with a short dip to
  ~18 KB internal while esp-dl loads a model (the tightest moment in the whole tour).

**Display / LVGL**
- Never block in LVGL callbacks (events, lv_timers): UI freezes, tools time out. Use a task +
  `tab5_lock(-1)`/`tab5_unlock()`.
- One 720x1280 RGB565 frame buffer in PSRAM, no double buffering: big fast animations can tear.
  LVGL draws 50-line strips in internal RAM, DMA2D copies them.
- Direct frame-buffer demos: `tab5_display_framebuffer()`, pace with `tab5_display_wait_vsync()`
  (~57 Hz on ST7121, ~48 Hz ILI9881C), `lv_obj_invalidate(lv_screen_active())` in stop().
  PSRAM bandwidth limits frame rate: draw strips in internal RAM, copy with PPA/DMA2D.
- Panel variants (BSP detects, never hard-code): v1 ILI9881C+GT911, v2 ST7123, v3 ST7121+ST712x
  touch (the bench unit; log: `Discovered board version 3 (LCD ST7121...)`; its driver is
  called `st7123` in the log, that is normal). `tab5_board_version()`.
- `esp_lcd_dpi_panel_register_event_callbacks` replaces ALL callbacks: tab5_core owns them.
- No floating point in interrupt handlers (panel/timer ISR callbacks): it silently reboots.
- ~30 canvas redraws/s starve the screenshot tool ("display busy"): keep ~15/s.
- LVGL dropdown lists: set `max_height` (long lists overflow). lodepng in LVGL 9 returns
  `lv_draw_buf_t*`. After replacing an image file: `lv_image_cache_drop()`.

**Camera**
- One shared PPA scaler; heavy preview overlays starve other tasks (cap preview fps for detectors).
  PPA scales in 1/16 steps. Overlay callbacks must not write files. Set the preview's
  `max_fps` (10-15) when a detector also needs the camera.
- PPA calls from low-priority tasks waited minutes behind the camera tasks (driver takes its
  engine lock first); `tab5_camera_ppa` now raises the caller to the camera's priority meanwhile.
- `camera.py inject` pictures are stretched to 720x1280: use portrait 9:16 images.
- Orientation default 270 deg, not yet checked against a real scene: `camera.py orient ... --save`.
- Test the camera with the REAL sensor too, and re-open it from another camera demo: injected
  pictures hide sensor/ISP problems. Colours: Espressif's auto white balance is too blue on this
  module and on P4 < v3.0 its gains x colour matrix exceeded the ISP's +-4 limit (`ISP_CCM: Matrix[2][2]
  value 6.2 is out of range`, green picture). tab5_camera replaces both on P4 < v3.0 (src/awb.c: own
  gains from the near-white areas + moderate fixed matrix; src/ccm_fit.c: matrix fitted into range;
  linker `--wrap` of `esp_isp_ccm_configure` / `esp_ipa_pipeline_*`, no managed component edited).
  v3 keeps Espressif's. Compare at run time: `camera.py awb own|ipa`, `matrix own|ipa`, `ccm fit|off`.
  `camera.py stats` / `wb`: centre R G B (`rg`/`bg` ~1.0 on white paper), gains, `rejected` (stays 0).
  `camera.py light R G B` turns the screen into a light. The stored white balance is kept across
  camera restarts (resetting it left a restarted camera yellow). `cam status`: `starts N failed M`.
- Photo save: ~190 ms JPEG encode + ~1.2 s write to internal flash.

**Audio**
- Codec devices are created once per boot (BSP has no delete). Mic and speaker share one I2S
  clock: same sample rate; the helper writes silence when idle.
- Harmless at audio start: `I2C_If: Fail to write to dev 20` (2x, speaker codec waking up),
  `i2s_channel_disable: the channel has not been enabled yet`, `dma frame num is adjusted`.

**Wi-Fi / network**
- ~12 s from boot to IP; the first attempts fail with reasons 203/205: normal, it retries.
- C6 runs M5Stack's ESP-Hosted 1.4.1; `major version mismatch — OTA coprocessor` is harmless. Do not
  "update" the C6.
- Sockets / http server before Wi-Fi is up = "Invalid mbox" reboot loop: use `tab5_net_server_start`.
- First HTTPS right after connecting can fail: retry once.
- **Slow or lost replies (seconds, often ~4.3 s; ping loses most) -> Wi-Fi power save.** ESP-IDF's
  default (MIN_MODEM) made LAN round trips 4.3 s median with losses (41 ms with it off). tab5_wifi
  turns it OFF by default (Kconfig `TAB5_WIFI_POWER_SAVE_*`), re-applied at every Wi-Fi start and
  reconnect; the log says `power save off (...): esp_wifi_set_ps -> ESP_OK, the C6 reports off`.
  `tab5.py wifi ps status` reads it back from the C6; `wifi ps on` for battery projects (saved on
  the Tab5; battery cost of "off" NOT measured, no battery on the bench). Never call
  `esp_wifi_set_ps` in a demo: use `tab5_wifi_set_power_save()`. `selftest.py --network-only` checks it.
- Web servers: start with `tab5_net_server_start`, stop with `tab5_net_server_stop` in stop(), and
  delete the lv_timer / stop the task that starts the server BEFORE stopping it. Status Board's
  timer restarted the server while stop() waited for its worker: a leaked server held port 80
  until reboot (`error in listen (112)`, Web Remote "Web server failed to start").
- Never `esp_wifi_stop/deinit` in a demo (shared). 5 GHz-only networks never connect.
- Defaults that contact public services are listed in `docs/what-leaves-the-device.md`.

**Storage**
- Mount the SD card only via `tab5_storage_sd_mount()` (BSP's mount keeps the regulator
  claimed after a failure). /storage = 3.9 MB FAT in internal flash, one folder per demo.
- Long file names need `CONFIG_FATFS_LFN_HEAP=y` (set). `.part` temp files rely on it.

**Power / sleep**
- Deep-sleep wake looks like a watchdog reset on P4 v1.3: keep state in `RTC_NOINIT_ATTR`.
- RTC alarm and the power button go to a small power controller: only the RTC alarm can switch
  the Tab5 on; touch (GPIO23) wakes light sleep only.
- Charging: tab5_core drives CHG_EN high at start-up like M5Stack's firmware (UNVERIFIED, no
  battery on the bench). INA226 reads ~1 V / 0 mA without a battery. Grove 5 V is off at boot.
- Battery (NP-F550, 2S Li-ion, ~8.2-8.4 V full, the pack switches itself off below ~6.0 V): the
  INA226 (I2C 0x41) belongs to tab5_core (`src/battery.c`), read once a second by task `tab5_batt`;
  demos read it through `tab5_battery.h`, never their own I2C device (power_monitor samples 4/s with
  `tab5_battery_sample`). Below 5 V = no battery: no indicator, no warnings. Menu header: battery
  indicator top right (hidden without a battery). On LVGL's top layer, over any demo and standalone
  builds: one "Battery low" message (auto-closes after 10 s or on tap) below
  `CONFIG_TAB5_BATTERY_LOW_MV` (6800, ~15 %), a red bottom banner "Battery critical" below
  `CONFIG_TAB5_BATTERY_CRITICAL_MV` (6400); 150 mV hysteresis, ~5 s persistence, never while charging
  (> +20 mA). Thresholds and the percent curve are ESTIMATES under load (charging reads high), not
  calibrated with a real pack. No automatic shutdown (the pack protects itself). Direct frame-buffer
  demos (Pine Drop) draw over the top layer, so the warnings may not show there. `tab5.py battery`
  reports `indicator` and `warning` (none / low_message / critical_banner); `texts` lists the top layer first.
- PI4IOE5V6408 expander: input register does not show driven outputs; outputs need
  `set_output_mode(PUSH_PULL)`. `gpio_reset_pin` disables input in IDF 5.5.
  Port A: G53 SDA / G54 SCL; Ext.Port1: G0 G1 G49 G50; 3.3 V signals only.
- I2C probes from another core give false positives: hold `tab5_lock` while probing.
- ONE power/reset button: click = on/restart, double-click = off, hold until the green LED
  blinks = download mode (screen black, no log; a single click leaves it; flashing works either way).

**Tools / serial**
- Opening the USB serial port with RTS active resets the chip: the tools avoid it; `idf.py
  flash`, `monitor.py --reset` restart on purpose.
- One tool on the port at a time (two = CRC mismatch / lost lines). Never run monitor.py
  alongside other tools. Log lines can be lost between tool connections.
- Remote handlers run in a 6 KB-stack task: no heavy work there. Reply lines are cut at ~250 chars.
  Uploads (`fs put`, `cam inject`) use acked chunks below the 4 KB USB receive buffer
  (`TAB5_REMOTE_UPLOAD_CHUNK`); the driver DROPS bytes beyond it.
- Up to 64 remote commands and 32 start-up hooks (`info` shows `remote_cmds N of 64`).

**Harmless boot noise**: `esp_lcd_panel_swap_xy(50): swap_xy is not supported`,
`ledc: GPIO 22 is not usable`, `ldo: The voltage value 0 is out of the recommended range`,
`FbsLoader: ... fbs model is copied to PSRAM`, `dl::Model: minimize() ...`, the Wi-Fi lines above.

## Wi-Fi credentials

Never write a password into a tracked file. Used in this order: saved on the Tab5 (Wi-Fi Clock
screen, or `tools/tab5.py wifi set`), then `wifi_secrets.h` (copy `wifi_secrets.h.example`; ignored by git).
`prebuilt/flash.py` keeps the saved network; `--erase-settings` / a full erase forgets it.

## What not to do

- Do not edit `common/`, `tour/`, `cmake/` for one demo. If shared code must change: small,
  API-compatible, then build the tour and run `tools/selftest.py`.
- Do not change `partitions.csv` casually: it moves /storage (its files are lost).
- Do not call `esp_wifi_stop/deinit`, `bsp_display_*`, `lvgl_port_*` init from a demo.
- Do not commit `build*/`, `managed_components/`, `sdkconfig`, `wifi_secrets.h`,
  `sdkconfig.local`, `tab5.local`, API keys.
- Do not claim it works from a successful build: flash, screenshot, look.
