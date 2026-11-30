# System Info

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

"What is in this thing?" One scrolling page about the Tab5 it runs on:

- **Chip**: ESP32-P4 and its revision (v1.3 on early units; v3.x needs a different
  build, see the chip-revision trap in `CLAUDE.md`), cores, clock, flash and PSRAM size.
- **Memory**: free internal RAM and PSRAM, updated every second, and uptime.
- **Board**: which screen/touch variant this unit has (board version 1 = ILI9881C + GT911,
  2 = ST7123, 3 = ST7121), detected the same way the display driver does, and every chip
  that answers on the internal I2C bus (clock, IO expanders, audio, motion sensor, ...).
- **Wi-Fi chip**: the ESP32-C6's firmware version and MAC address (once Wi-Fi has been
  started by a demo or saved credentials), and the main chip's MAC address.
- **Software**: ESP-IDF version, firmware name and build time, why the chip last restarted.
- **Flash layout**: the partition table with a bar for how much of each part is used.
- **Speed test**: integer and floating-point loops and memory-copy speed.

## What to try

- Scroll down; press **Run again** for a new speed test.
- Open another demo, come back: the "lowest so far" RAM number shows the tightest moment.
- From the PC: `python tools/tab5.py sysinfo > info.json` gives the same facts as JSON.

## Testing without touching the board

`sysinfo` remote command (JSON over several lines; `tools/tab5.py sysinfo` prints it, and
the output is a valid JSON file). `sysinfo bench` re-runs the speed test first (~0.5 s).
Setup scripts can use `chip_rev_major` / `chip_rev_ge_v3` and `board_version`.
Note: firmware built for the wrong chip revision does not start at all, so for the very
first build use `python -m esptool --chip esp32p4 -p PORT chip_id` instead.

## Ideas to ask your Claude for next

- "Add a live graph of free memory and CPU load to System Info."
- "Show the battery voltage and charge current from the INA226 power monitor."
- "Write a script that reads `sysinfo` and fills in sdkconfig.local for this chip revision."
- "List the files on the SD card and internal storage with their sizes."

## Hardware used

Nothing extra: the main chip, its flash and PSRAM, the internal I2C bus (read only:
it only asks each address whether something is there).
