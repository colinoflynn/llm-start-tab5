# Adding a demo

A demo is one folder under `demos/`. You add a demo by adding a folder: nothing
else in the repo changes. The tour (`tour/`) finds every folder in `demos/` at
build time and puts a tile for it in its menu.

## The contract (read this first)

1. Copy `demos/TEMPLATE/` to `demos/<name>/`. `<name>` is lowercase `snake_case`,
   unique, and not the name of an existing ESP-IDF or registry component
   (`camera`, `wifi`, `lvgl`, `audio`, `bsp`… are taken). Rename `TEMPLATE.c`,
   its entry in `CMakeLists.txt`, and the first argument of `TAB5_DEMO(...)`, all to `<name>`.
2. Only touch files inside `demos/<name>/`. Never edit `common/`, `tour/`, `cmake/`,
   the root `sdkconfig.defaults` or another demo. If you need a change there, say so in your report.
3. Keep `WHOLE_ARCHIVE` in your `CMakeLists.txt` (without it the linker drops your demo).
4. `start(screen)` runs with the display lock held: build your UI as children of `screen`
   (720 x 1200 in the tour, 720 x 1280 standalone; use `lv_obj_get_height(screen)`
   after `lv_obj_update_layout(screen)` rather than hard-coding). Return within ~100 ms.
5. `stop()` runs without the lock, after the menu is already back on screen.
   Undo everything start() did that the framework does not: delete `lv_timer`s,
   stop and wait for your tasks, remove Wi-Fi listeners, free buffers, release
   drivers (camera, audio, I2C devices), restore brightness. LVGL objects under
   `screen` are deleted for you after stop() returns.
6. The demo is started and stopped many times per boot: keep state in one static
   struct, `memset` it in start(), make start() work the second time too.
7. Never block inside LVGL callbacks (event handlers, `lv_timer`s): no `vTaskDelay`,
   no network calls with a timeout, no waiting on your own task. Use a task, then
   `tab5_lock(-1)` … `tab5_unlock()` around LVGL calls from it.
8. Wi-Fi is shared: use `tab5_wifi_connect()`, never `esp_wifi_stop/deinit`.
9. Big buffers go in PSRAM (`heap_caps_malloc(n, MALLOC_CAP_SPIRAM)`); internal RAM is scarce.
10. Done means: the standalone build and the tour build compile without warnings,
    and on the board the demo opens, works and closes 5 times with flat free heap
    in the log (see "Testing on the board").

## What the folder contains

```
demos/<name>/
  CMakeLists.txt        the demo as an ESP-IDF component (SRCS, REQUIRES, WHOLE_ARCHIVE)
  <name>.c              your code, ending with one TAB5_DEMO(...) line
  idf_component.yml     optional: components from the ESP Component Registry
  sdkconfig.defaults    optional: extra build options (they also apply to the tour!)
  standalone/           a small project that builds only this demo; copy unchanged
    CMakeLists.txt
    main/CMakeLists.txt
    main/main.c
  README.md             optional, short: what it shows, how to use it
```

More `.c` files: list them in `SRCS`. Assets (images, sounds, models): see "Memory" below.

## Registration API (`common/tab5_core/include/tab5_demo.h`)

```c
#include "tab5.h"

static void my_start(lv_obj_t *screen) { /* build UI under screen */ }
static void my_stop(void)              { /* undo start() */ }

TAB5_DEMO(my_demo,                      /* = folder name */
          .title       = "My Demo",     /* tile and top bar */
          .description = "One line for the menu tile.",
          .icon        = LV_SYMBOL_IMAGE,   /* optional, any LV_SYMBOL_... */
          .order       = 0,                 /* optional, lower = earlier in the menu */
          .start       = my_start,
          .stop        = my_stop);
```

`TAB5_DEMO` registers the demo from a constructor before `app_main` runs. In a
standalone build the only demo starts straight away, full screen, without Back.

## Helpers you can use

From `tab5.h` (component `tab5_core`, always available):

| What | Call |
| --- | --- |
| LVGL lock from your own task | `tab5_lock(-1)` / `tab5_unlock()` (recursive, safe in callbacks too) |
| Backlight 0-100 % | `tab5_backlight_set(p)`, `tab5_backlight_get()` |
| All fingers (LVGL only sees the first) | `tab5_touch_read(points, TAB5_TOUCH_MAX)` from an `lv_timer` |
| Real-time clock | `tab5_rtc_read/write`, `tab5_time_valid()`, `tab5_time_set_timezone(tz, save)` |
| Free memory to the log | `tab5_log_heap("label")` |
| Your own remote command (for tests) | `tab5_remote_add_command("name", "help", fn)` + `tab5_remote_reply(...)` |
| Open a demo / go back from code | `tab5_demo_launch("name")`, `tab5_demo_back()` |
| Lower level | `tab5_display()`, `tab5_touch_indev()`, the BSP header `bsp/m5stack_tab5.h` (audio, camera, IMU, SD card, I2C bus `bsp_i2c_get_handle()`) |

From `tab5_wifi.h` (add `tab5_wifi` to `REQUIRES`):

```c
if (tab5_wifi_connect(15000) == ESP_OK) { ... }   // saved / wifi_secrets.h credentials
tab5_wifi_state();                                  // OFF / CONNECTING / CONNECTED / FAILED
tab5_time_sync(10000);                              // waits for internet time (auto on connect)
int status = tab5_http_get("https://...", buf, sizeof(buf));
lv_obj_t *picker = tab5_wifi_picker_create(parent); // ready-made on-screen network chooser
tab5_wifi_add_listener(cb, arg); ... tab5_wifi_remove_listener(cb, arg);  // in stop()
```

Call the blocking ones (`connect` with a timeout, `scan`, `time_sync`, `http_get`)
from your own task, not from LVGL callbacks. A typical pattern: start() creates a
task; the task does the network work and updates labels between `tab5_lock`/`tab5_unlock`;
stop() sets a `stop` flag and waits (e.g. on a semaphore) until the task has exited.

## Memory

- Internal RAM: about 150 KB free after boot in the tour with Wi-Fi on (it is shared with
  Wi-Fi, LVGL's draw buffers and every task stack). Keep task stacks modest (4-8 KB);
  put large stacks in PSRAM with `xTaskCreatePinnedToCoreWithCaps(..., MALLOC_CAP_SPIRAM)`.
- PSRAM: 32 MB, about 29 MB free. `malloc()` of 16 KB or more lands there automatically;
  `heap_caps_malloc(n, MALLOC_CAP_SPIRAM)` to be explicit.
- Display: one 720 x 1280 RGB565 frame buffer (1.8 MB, PSRAM) owned by the display driver.
  LVGL draws changed areas into two 720 x 50-line buffers in internal RAM; the DMA2D engine
  copies them into the frame buffer. Not tear-free: large fast animations can show tearing.
  Colour format is RGB565 (`LV_COLOR_FORMAT_RGB565`, 2 bytes per pixel).
- An `lv_canvas` needs its own pixel buffer: allocate it in PSRAM, free it in stop().
- LVGL objects use `malloc()` (internal RAM for small ones). Thousands of objects are too many;
  reuse objects and update them instead of recreating.
- Flash: the app partition is 8 MB (the tour is ~2 MB today). A 7.9 MB `storage` data partition
  (FAT, label `storage`) is reserved for assets and models; ask the coordinator before using it
  so demos do not fight over it. Small assets can be compiled in with `EMBED_FILES` in
  `idf_component_register`.

## Dependencies

- ESP-IDF components you include: add to `REQUIRES` (e.g. `esp_http_client`, `esp_driver_gpio`).
  The build error message names the component to add.
- Registry components: `demos/<name>/idf_component.yml`, pinned versions, e.g.
  `espressif/esp-dl: "3.1.0"`. They are downloaded on the first build.
- Build options: `demos/<name>/sdkconfig.defaults`. They are merged into the tour too, so only
  add options that are harmless for every other demo, and say so in your report.

## Building

From the repo root, in an ESP-IDF shell (`. $IDF_PATH/export.sh`, or "ESP-IDF PowerShell" on Windows):

```
idf.py -C demos/<name>/standalone build      # just your demo (fast, small)
idf.py -C tour build                          # everything, with the menu
```

Bench agents: build into a folder outside the repo with `-B ~/tab5-wt/<you>/<name>` and
never hold the board lock while building.

## Testing on the board

All tools take `-p PORT` (or use `$TAB5_PORT`, or auto-detect the Tab5's USB id). None of them
restarts the app.

```
idf.py -C demos/<name>/standalone -p PORT flash        # flash (builds first if needed)
python tools/monitor.py -p PORT --reset --seconds 15    # reboot + boot log, then exit
python tools/screenshot.py -p PORT -o shot.png          # what the screen shows now
python tools/touch.py -p PORT tap 360 640               # x 0..719, y 0..1279
python tools/touch.py -p PORT drag 360 1000 360 300 --ms 300
python tools/tab5.py -p PORT info                        # uptime, demo, free heap
python tools/tab5.py -p PORT launch <name>               # in the tour: open your demo
python tools/tab5.py -p PORT back                        # and close it
```

Look at every screenshot (right way up, colours right, text readable, nothing cut off).
Leak check in the tour: open and close the demo 5 times (`launch`/`back`), then compare
`heap_internal` and `heap_psram` from `tab5.py info`, or the `tab5_heap: after stop <name>`
log lines. The first round may drop a few KB (LVGL caches); after that the numbers must stay flat.

Crash in the log (`Guru Meditation`, `abort()`, `Backtrace:`): `tools/monitor.py` exits with
code 3. Decode addresses with
`riscv32-esp-elf-addr2line -pfiaC -e build/<project>.elf 0x4800....`.
