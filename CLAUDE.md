# CLAUDE.md: working in tab5-starter

You are helping someone who is new to embedded programming get things running on an
M5Stack Tab5 (ESP32-P4 main chip, ESP32-C6 Wi-Fi chip, 5" 720x1280 portrait touch screen,
camera, microphones, speaker, IMU, RTC, microSD). They want visible results quickly.
Explain in plain words, change as little shared code as possible, and always check your
work on the real board with the tools below before saying it works.

## Layout

```
common/tab5_core/   board bring-up (display, touch, backlight, RTC), demo registry, the tour
                    menu, USB remote control (screenshot / touch injection). Header: tab5.h
common/tab5_wifi/   Wi-Fi in one call, SNTP time, HTTP GET, on-screen network picker. tab5_wifi.h
demos/<name>/       one demo per folder = one ESP-IDF component + standalone/ project
demos/TEMPLATE/     copy this to start a demo (see docs/adding-a-demo.md)
tour/               firmware with every demo and a touch menu: flash this first
tools/              Python helpers: screenshot.py, touch.py, tab5.py, monitor.py
cmake/tab5.cmake    shared project setup (components, config, partition table)
sdkconfig.defaults  build options for every project; partitions.csv: 16 MB flash layout
```

A new demo is a new folder in `demos/` and nothing else: the tour finds it by itself.
Rules and API: `docs/adding-a-demo.md` (read it before writing a demo).

## Commands

Run in an ESP-IDF v5.5 shell: Linux/macOS `. ~/esp/esp-idf/export.sh` (wherever it is
installed), Windows "ESP-IDF 5.5 PowerShell" from the Start menu. Run from the repo root.

```
idf.py -C tour build                                  # build the tour
idf.py -C tour -p PORT flash                          # flash it (builds if needed)
idf.py -C demos/hello_touch/standalone build          # build one demo alone
python tools/monitor.py -p PORT --reset --seconds 15  # reboot, print the boot log, exit
python tools/monitor.py -p PORT --seconds 30 --until "some text"
python tools/screenshot.py -p PORT -o shot.png        # screen as PNG (add --scale 2 for half size)
python tools/touch.py -p PORT tap X Y                 # x 0..719, y 0..1279 (portrait)
python tools/touch.py -p PORT drag X1 Y1 X2 Y2 --ms 300
python tools/tab5.py -p PORT info | demos | launch NAME | back | help
python tools/tab5.py -p PORT wifi status | scan | set "SSID" "PASSWORD" | test
python tools/tab5.py -p PORT tz "CET-1CEST,M3.5.0,M10.5.0/3"   # time zone (POSIX TZ string)
```

PORT: Linux `/dev/ttyACM0` (or `/dev/serial/by-id/usb-Espressif_USB_JTAG...`), macOS
`/dev/cu.usbmodem...` (use `cu.`, not `tty.`), Windows `COM5` or similar. The tools find
the Tab5 by itself when it is the only Espressif USB device (USB id 303a), or read `$TAB5_PORT`.

`idf.py monitor` is interactive (exit with Ctrl+]); do not use it from an agent: use
`tools/monitor.py`, which stops by itself and exits 3 if it sees a crash.

## How to verify a change on the board (do this every time)

1. Build. Fix every warning in code you wrote.
2. Flash, then `python tools/monitor.py -p PORT --reset --seconds 15`. Expect
   `tab5_app: ready: N demo(s)` and no `Guru Meditation` / `abort()` / `Backtrace:`.
3. `python tools/screenshot.py -p PORT -o shot.png` and LOOK at the PNG: right way up,
   colours right, text readable and not cut off.
4. Drive the UI with `tools/touch.py` (taps on the coordinates you see in the screenshot)
   or `tools/tab5.py launch NAME` / `back`, and screenshot again.
5. For a demo: open and close it 5 times; `tools/tab5.py info` heap numbers must stay flat.
6. Tell the user what you checked and what you could not check (e.g. "the camera image
   itself, nobody was in front of it").

The tools do not restart the app (they open the port with DTR on / RTS off; RTS alone
resets the chip). `idf.py flash`, `idf.py monitor` and `monitor.py --reset` do restart it.

## Traps (each one has cost real time)

- **Chip revision.** ESP32-P4 chips below v3.0 and from v3.0 need different builds. This
  repo builds for v1.x (`CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y`). If the bootloader says
  the chip revision is not supported (or `python -m esptool --chip esp32p4 -p PORT chip_id`
  shows v3.x), create `sdkconfig.local` in the repo root containing
  `# CONFIG_ESP32P4_SELECTS_REV_LESS_V3 is not set` and run `idf.py -C <project> fullclean`.
- **Build options are copied once.** `sdkconfig` lives inside the build folder and is
  made from `sdkconfig.defaults` (+ demo and local ones) only when it does not exist.
  After changing any `sdkconfig.defaults`, `sdkconfig.local` or a Kconfig default, run
  `idf.py -C <project> fullclean` (or delete the build folder) and build again.
- **Board variants.** Tab5 units ship with different panels: ILI9881C+GT911, ST7123, or
  ST7121 (newest). The BSP detects which at boot (`Discovered board version N` in the log).
  Never hard-code panel or touch drivers.
- **Boot takes ~3 s before the screen shows anything** (panel power-up and init). Normal.
- **Reset button.** A long press latches download mode (screen stays black, no log);
  only a short press of reset gets out of it. Flashing works in either mode.
- **Harmless boot noise:** `esp_lcd_panel_swap_xy(50): swap_xy is not supported`,
  `ledc: GPIO 22 is not usable`, and from Wi-Fi `major version mismatch — OTA coprocessor
  from host` (the C6 runs M5Stack's factory ESP-Hosted 1.4.1; it works, see below).
- **Wi-Fi chip firmware.** The ESP32-C6 keeps the firmware it shipped with (ESP-Hosted
  1.4.1 on M5Stack's factory image). The host side here (esp_hosted 3.0.10) is
  backward-compatible with it; nothing needs flashing on the C6. Do not try to "update"
  the C6 unless something actually fails.
- **First Wi-Fi attempts often fail** (reasons 203/205 in the log) and succeed on retry
  ~5-15 s after boot. The helper retries by itself. Wrong passwords give FAILED after 2-3 tries.
- **Internal RAM is scarce** (~150 KB free with Wi-Fi up). Big buffers in PSRAM
  (`MALLOC_CAP_SPIRAM`). An allocation failure at boot about "LVGL buffer" means internal
  RAM ran out.
- **Never block in LVGL callbacks** (event handlers, lv_timers): the whole UI freezes and
  the remote tools time out. Do slow work in a task and lock around LVGL calls.
- **Demo component needs `WHOLE_ARCHIVE`**, else it silently disappears from the menu.
- **Demo folder names are component names**: they must be unique and must not match an
  existing component (`lvgl`, `camera`, `audio`, `wifi`, ...).
- `managed_components/` and `dependencies.lock` appear in each project folder on the first
  build (downloads from the ESP Component Registry, needs internet). They are not committed.
  Each project gets its own copy, about 330 MB (LVGL alone is 180 MB): building many
  standalone demos fills the disk. Delete `demos/*/standalone/managed_components` and
  build folders you no longer need; the next build downloads them again (from a local cache).
- First build of a project: ~1-2 min. Rebuild after editing one demo file: ~10 s (tour) or
  ~8 s (standalone). Adding a demo folder makes the next tour build re-run CMake (~35 s).
- Full flash over USB takes ~10 s; the board reboots into the new firmware by itself.
- A demo's `sdkconfig.defaults` also applies to the tour: keep such options harmless.

## Wi-Fi credentials

Never write a password into a tracked file. Options, in the order they are used:
1. saved on the Tab5 (NVS): enter it in the Wi-Fi Clock demo on the screen, or
   `python tools/tab5.py wifi set "SSID" "PASSWORD"`;
2. `wifi_secrets.h` in the repo root (copy `wifi_secrets.h.example`; it is in `.gitignore`),
   or a file named by the environment variable `TAB5_WIFI_SECRETS` at build time.

## What not to do

- Do not edit `common/`, `tour/` or `cmake/` to make one demo work; put demo code in its folder.
  If shared code really needs a change, make it small, keep the API compatible, and rebuild
  and test the tour and every standalone demo.
- Do not change the partition table or chip-revision settings casually: it invalidates
  every existing build folder and the data on the board.
- Do not call `esp_wifi_stop()`/`esp_wifi_deinit()`, `bsp_display_*` start/delete, or
  `lvgl_port_*` init from a demo: the framework owns them.
- Do not commit `build*/`, `managed_components/`, `sdkconfig`, `wifi_secrets.h`, `sdkconfig.local`.
- Do not claim it works from a successful build alone: flash it and look at a screenshot.
