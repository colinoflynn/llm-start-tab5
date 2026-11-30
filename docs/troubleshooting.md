# Troubleshooting

Start with the doctor; it checks most of this page and prints the fix:

```
python3 tools/doctor.py           # Windows: py tools\doctor.py   (--json for scripts)
```

Exit code 0 = all good, 2 = works with notes, 1 = something is wrong (see the `FAIL` lines).
Each section below is **symptom -> cause -> fix**.

Contents: [No serial port](#no-serial-port-no-tab5-found) ·
[Permission denied](#permission-denied-linux) · [Port busy](#port-busy--could-not-open-port) ·
[Several boards](#several-espressif-devices-found) · [Black screen](#the-screen-stays-black) ·
[Download mode](#stuck-in-download-mode) · [Wrong chip revision](#wrong-chip-revision-unsupported-chip-revision-boot-loop) ·
[Flash fails](#flashing-fails-part-way) · [Build fails after a pull](#the-build-fails-after-git-pull-or-after-changing-settings) ·
[Setup fails](#setup-script-problems) · [Wi-Fi](#wi-fi-does-not-connect-or-takes-12-s) ·
[Slow or lost network replies](#slow-or-lost-network-replies-seconds-instead-of-milliseconds) ·
[Web server failed to start](#web-server-failed-to-start-port-80-in-use) ·
[Tools time out / display busy](#tools-say-no-answer-display-busy-or-crc-mismatch) ·
[Disk space](#out-of-disk-space)

---

## No serial port, "No Tab5 found"

**Symptom:** `doctor.py` says no device with USB id 303a; `flash.py`/`idf.py flash`
find no port; nothing new in `ls /dev/ttyACM*` (Linux), `ls /dev/cu.usbmodem*` (macOS)
or Device Manager > Ports (Windows).

**Causes and fixes**, most likely first:

1. **Charge-only cable.** Many USB-C cables have no data wires. Use another cable
   (one that works for data with a phone or a drive).
2. **Wrong port on the Tab5.** Use the **USB-C** port, not the USB-A one.
3. **Tab5 is off.** Click the power/reset button once (short). The screen lights up
   about 3 s later.
4. **USB hub or front-panel port.** Plug directly into the computer.
5. **macOS:** on Mac laptops macOS may ask "Allow accessory to connect?": click Allow.
   (System Settings > Privacy & Security > "Allow accessories to connect".)
6. **Windows:** no driver is needed on Windows 10/11; the Tab5 shows up as "USB Serial
   Device (COMx)" plus a "USB JTAG/serial debug unit". A yellow warning sign usually
   goes away after unplugging for 5 s. Windows 7/8 are not supported.
7. **Linux:** `dmesg | tail` right after plugging in should show `cdc_acm ... ttyACM0`.
   On Ubuntu, a package called ModemManager sometimes grabs new serial ports for a few
   seconds; if flashing fails right after plugging in, wait 10 s or
   `sudo systemctl disable --now ModemManager` (only if you have no USB modem).

## Permission denied (Linux)

**Symptom:** `Permission denied: '/dev/ttyACM0'` from esptool, idf.py or the tools;
`doctor.py` says "you may not open it".

**Cause:** serial ports belong to the group `dialout` (`uucp` on Arch) and your user
is not in it.

**Fix** (needs your password once):

```
sudo usermod -aG dialout $USER
```

then **log out and back in** (or reboot); `groups` should list `dialout`. Without logging
out, a udev rule gives the logged-in desktop user access to Espressif boards instead:

```
echo 'SUBSYSTEM=="tty", ATTRS{idVendor}=="303a", MODE="0660", TAG+="uaccess"' | sudo tee /etc/udev/rules.d/70-tab5-espressif.rules
sudo udevadm control --reload-rules && sudo udevadm trigger
```

Unplug and plug in the Tab5 afterwards.

## Port busy / "could not open port"

**Symptom:** `could not open port`, `Resource busy`, `Access is denied` (Windows),
or `doctor.py` says another program has the port open.

**Cause:** only one program can use the port at a time: `idf.py monitor`, a serial
terminal, the Arduino IDE / VS Code serial monitor, another `tools/*.py` still running,
or a second Claude session working with the same board.

**Fix:** close the other program (in `idf.py monitor`: Ctrl+]). Run tools one after the
other, never two at once. On Windows, if nothing is open, unplug and plug in again.

## Several Espressif devices found

**Symptom:** tools stop with "Several Espressif devices found: ...".

**Fix:** pick the Tab5: add `-p PORT` to each command, or set `TAB5_PORT` once
(`export TAB5_PORT=/dev/ttyACM1`, PowerShell `$env:TAB5_PORT="COM7"`). On Linux the
stable name is `/dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit_<MAC>-if00`;
the MAC is printed by `doctor.py` and by System Info on the screen.

## The screen stays black

Check in this order:

1. **Just booting.** The screen shows nothing for ~3 s after a restart (panel start-up).
2. **Switched off** (a double click switches it off): click the power/reset button once.
3. **Download mode** (see next section): the Tab5 waits for firmware.
4. **Wrong chip revision** (see below): the firmware refuses to start.
5. **The app crashed.** `python tools/monitor.py --reset --seconds 15` shows the boot
   log; look for `Guru Meditation`, `abort()` or `Backtrace:`. Give that log to Claude.
6. **Backlight turned to 0** by a demo you changed: `python tools/tab5.py info` shows
   `backlight`.

## Stuck in download mode

**Symptom:** screen dark, no log, tools time out with "no answer from the Tab5";
`doctor.py` says "waiting in download mode". Often after **holding** the power/reset
button (holding it is how you enter download mode on purpose).

**Fix:** click the power/reset button **briefly** once. Flashing works in download mode
too, so `flash.py` or `idf.py flash` also get you out, but if the button was held the
chip can stay in download mode even after flashing: then the short click is needed.
Nothing is damaged.

## Wrong chip revision, "unsupported chip revision", boot loop

**Symptom:** after flashing, the screen stays dark and the log (`tools/monitor.py
--reset`) shows `chip revision check failed. Required <= v1.99, found v3.x` (or `>= v3.0,
found v1.x`), or esptool refuses to write with a message about the chip revision.

**Cause:** ESP32-P4 chips below v3.0 and from v3.0 need differently built firmware.
The repo builds for v1 (below v3.0) by default.

**Fix:** `python tools/doctor.py` shows the chip revision and which build folders do
not match. For a v3 chip put `TAB5_CHIP_REV=v3` in a file `tab5.local` in the repo
root, then `idf.py -C tour fullclean` and build again (or build into a separate folder:
`idf.py -C tour -B build-v3 -DTAB5_CHIP_REV=v3 build`). Prebuilt images: `flash.py`
chooses automatically; if you flash by hand, use the `-chip-v3.bin` file. Flashing the
wrong one does no harm; flash the right one.

## Flashing fails part-way

**Symptom:** `A fatal error occurred: ... Failed to write`, `Timed out`, `Device not
configured`, or the port disappears during writing.

**Cause:** loose or poor cable, USB hub, the port was opened by another program, or the
computer went to sleep.

**Fix:** just flash again: a half-written flash is not harmful, the next full flash
replaces it. If it keeps failing: other cable, direct USB port, close serial monitors.
If the Tab5 shows nothing afterwards, click the power/reset button once and flash again.

## The build fails after git pull or after changing settings

**Symptom:** errors about `sdkconfig`, partitions, unknown Kconfig options, missing
components, "configured for the other chip revision", or code that compiled yesterday.

**Cause:** each build folder keeps its own copy of the settings (`build/sdkconfig`),
made when the folder was created. After a pull that changed `sdkconfig.defaults`,
`partitions.csv`, `tab5.local` or a demo's settings, the old copy no longer fits.

**Fix:** delete the build folder and build again:

```
idf.py -C tour fullclean      # or delete tour/build
idf.py -C tour build
```

Same for a standalone demo (`demos/<name>/standalone/build`). If a component download
fails, delete the project's `managed_components/` and `dependencies.lock` too.

## Setup script problems

| Message | Fix |
| --- | --- |
| `ACTION NEEDED: ... xcode-select --install` (macOS) | Run it, click Install, run setup again. |
| `ACTION NEEDED: Install Homebrew` (macOS) | Run the printed command in Terminal (asks for your password), follow its "Next steps", run setup again. |
| `ACTION NEEDED: Missing: ...` (Linux) | Run the printed `sudo ...` package command, run setup again. |
| `Your Python is 3.15 ...` | ESP-IDF 5.5 needs Python 3.10-3.14 for a new install. Install one next to yours (the printed command), run setup again. |
| `git clone failed` / `install.sh failed` | Usually the network. Run setup again; it resumes. Full output: `setup/setup.log`. |
| `... exists but is not an ESP-IDF 5.5 tree` | An interrupted download: delete that folder, run setup again. |
| Windows: `running scripts is disabled on this system` | Use the full command with `-ExecutionPolicy Bypass` as shown. |
| Windows: path errors, "contains spaces" | Use `-IdfDir C:\esp\esp-idf-v5.5.6`. |
| `setup/env.sh: using the ESP-IDF v5.5.6 found at ...` | Not a problem: ESP-IDF was already installed and `setup/local.env` is missing, so env.sh found it by itself. `setup/setup.sh --no-build` records it and the note goes away. |
| `setup/env.sh: no ESP-IDF 5.5 found` | Run setup first (`setup/setup.sh`; Windows `setup\setup.ps1`); it installs ESP-IDF and writes `setup/local.env`. An ESP-IDF elsewhere: `IDF_PATH=/path/to/esp-idf . setup/env.sh`, or `setup/setup.sh --idf-dir /path/to/esp-idf` once. |
| `idf.py: command not found` | The shell is not activated: `. setup/env.sh` (Windows `. .\setup\env.ps1`). |

## Wi-Fi does not connect or takes 12 s

- **12 seconds after each restart is normal**: the first attempts often fail and are
  retried by themselves. Wait ~15 s before deciding it does not work.
- **5 GHz-only network**: the Tab5's Wi-Fi chip (ESP32-C6) has only 2.4 GHz. Use a
  2.4 GHz network (most routers offer both under the same name).
- **Wrong password**: it gives up after 2-3 tries (`state failed` in
  `python tools/tab5.py wifi status`). Set it again:
  `python tools/tab5.py wifi set "NETWORK" "PASSWORD"` or in Wi-Fi Clock.
- **Forgotten after flashing**: `prebuilt/flash.py` keeps the saved network (unless
  `--erase-settings` or `--erase`); flashing a whole merged image by hand at 0x0, or
  `idf.py erase-flash`, erases it (`doctor.py`: "no Wi-Fi network saved"). Set it again.
- **Captive portals** (hotel/guest Wi-Fi with a login page) and enterprise Wi-Fi
  (username + password) do not work. A phone hotspot does.
- **Test it:** `python tools/tab5.py wifi test` checks time sync and an HTTPS request.
- Log noise like `major version mismatch` about the Wi-Fi chip firmware is harmless.

## Slow or lost network replies (seconds instead of milliseconds)

Symptom: the Tab5 is connected, but answers to or from computers on your network take
seconds (often almost exactly the same, e.g. 4.3 s), some never arrive, `ping` to the
Tab5 loses most packets, a web page from Web Remote loads slowly.

Cause: Wi-Fi **power save**. With it on, the Wi-Fi chip sleeps between the router's
beacons and the router holds packets for the Tab5 until it wakes up. ESP-IDF turns it
on by default; on our bench it gave a 4.3 s median round trip with losses, against
41 ms with it off. A restart does not help.

Fix: this repo turns power save **off** (Kconfig `TAB5_WIFI_POWER_SAVE_*` in
`common/tab5_wifi`, applied every time Wi-Fi starts or reconnects). Check it:

```
python tools/tab5.py wifi ps status       # power_save off, c6_reports off
python tools/tab5.py wifi rtt http://PC-ADDRESS:8000/ 20   # 20 fetches from a PC, times in ms
python tools/selftest.py --network-only   # the same automatically, both directions
```

For a battery-powered project where slow replies are fine: `python tools/tab5.py wifi ps on`
(remembered on the Tab5; `wifi ps default` forgets it). Power save off costs battery:
how much was not measured (the bench Tab5 has no battery); expect the Wi-Fi part to
draw noticeably more while idle.

## Web server failed to start (port 80 in use)

Symptom: Web Remote shows "Web server failed to start (see log)"; the log has
`web server on port 80: ESP_FAIL` with `error in listen (112)` from `httpd`.

Cause: another web server still holds port 80. In earlier firmware, Status Board could start a
second web server while it was closing (its screen timer was still running) and never
stop it; after opening and closing it a few times, port 80 stayed taken until restart.
Fixed: demos delete their timer before stopping the server, and
`tab5_net_server_stop()` stops it. In your own demo: start the server from one place,
make sure that place cannot run again after `stop()` begins, then `tab5_net_server_stop()`.
A restart frees the port. `python tools/selftest.py --network-only` checks it.

## Tools say "no answer", "display busy" or "CRC mismatch"

| Message | Cause | Fix |
| --- | --- | --- |
| `no answer from the Tab5 (is the starter firmware running?)` | other firmware (e.g. M5Stack's factory demo), download mode, the app crashed, or a demo blocks the UI | `python tools/doctor.py`; flash the tour; `tools/monitor.py --reset --seconds 15` for the log |
| `error display busy` (screenshot) | the demo on screen redraws so often the screenshot cannot get a turn | retry; `python tools/tab5.py back` to the menu first; in your own demo redraw at most ~15 times a second |
| `corrupted data from the Tab5 (CRC mismatch)` | two tools used the port at the same time | run one tool at a time |
| a demo is missing from the menu | its component was dropped by the linker | the demo's `CMakeLists.txt` needs `WHOLE_ARCHIVE` (see docs/adding-a-demo.md) |

## Out of disk space

**Symptom:** `No space left on device` during setup or a build; `doctor.py` warns about
free space.

**Sizes (measured):** ESP-IDF 0.7 GB + compiler and tools ~2.6 GB (`~/.espressif`), and
per project ~0.35-0.85 GB `build/` plus ~0.33-0.42 GB `managed_components/`.

**Fix:** delete build folders and `managed_components/` of projects you are not working
on (`demos/*/standalone/build`, `demos/*/standalone/managed_components`, old
`tour/build-*`); they come back on the next build (libraries from a local cache).
`~/.espressif/dist` (0.33 GB of downloaded archives) can be deleted after setup.
