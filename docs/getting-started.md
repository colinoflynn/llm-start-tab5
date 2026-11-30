# Getting started (the long version)

> **Status of the setup scripts.** `setup/setup.sh` has been run for real on Linux
> (a clean Ubuntu 22.04 and a Fedora machine with ESP-IDF already installed).
> **`setup/setup.sh` on macOS and `setup/setup.ps1` on Windows have NOT yet been run on a real
> Mac or PC**: they are written from Espressif's documentation and checked with
> static analysis only. If something fails, the message should say why; please report it
> (what you ran, the output, `setup/setup.log`) so the scripts can be fixed.

The README's quick start is the short path. This page is the same path with the detail:
what each step does, what it prints, how long it takes, and what to do on each system.
If you are a Claude working for a newcomer: run the commands below exactly; every step
is safe to repeat.

Contents: [What you need](#what-you-need) ·
[A. Flash the tour without a toolchain](#a-flash-the-tour-without-a-toolchain) ·
[B. Install the toolchain](#b-install-the-toolchain) ·
[C. Build and flash](#c-build-and-flash) ·
[Chip revision](#chip-revision-v1-or-v3) ·
[Wi-Fi](#wi-fi) · [Updating](#updating-the-repo) · [Removing everything](#removing-everything)

## What you need

- An M5Stack Tab5 and a USB-C cable that carries data. Plug it into the Tab5's USB-C port
  (not the USB-A port). The Tab5 runs from USB power; no battery is needed.
- macOS 12 or newer, Windows 10/11, or a Linux with a desktop (Ubuntu, Fedora, Arch...).
- Git and Python 3.10-3.14 (the setup script checks and tells you how to get them).
  Python 3.15 is too new for one ESP-IDF 5.5 package; it can stay installed next to an older one.
- Disk space: ~4 GB for the toolchain and a first small build, plus ~1.3 GB for each
  tour build folder (measured, see below).
- Internet for the first install and first build of each project (downloads ~1 GB in total).

The **button**: the Tab5 has one power/reset button. One short click switches it on (or
restarts it), a double click switches it off, **holding** it until the green LED blinks
puts it into *download mode* (screen dark, waiting for new firmware). If the screen is
dark and nothing answers, a single short click is the cure.

## A. Flash the tour without a toolchain

For trying the demos. Needs Python 3 and `esptool` (Espressif's flashing tool, ~5 MB).

1. Download `tab5-tour-<version>.zip` from the repo's **Releases** page
   (`https://github.com/OWNER/tab5-starter/releases/latest`; PLACEHOLDER until the
   repo is published) and unzip it.
   It contains `tab5-tour-<version>-chip-v1.bin`, `...-chip-v3.bin`, `flash.py`,
   `manifest.json` (checksums) and a short `README.txt`.
2. Install esptool and flash, in the unzipped folder:

   | System | Commands |
   | --- | --- |
   | macOS, Linux | `python3 -m venv .venv && .venv/bin/pip install esptool` then `.venv/bin/python flash.py` |
   | Windows | `py -m pip install esptool` then `py flash.py` |

   (A *venv* is a private Python folder, so nothing is installed system-wide. On Linux
   you may first need permission for the USB port, see [troubleshooting](troubleshooting.md#permission-denied-linux).)

3. What it prints (shortened, from the test bench):

   ```
   Tab5 port: /dev/ttyACM0
   1. Asking the chip for its revision (the Tab5 restarts briefly)
      ESP32-P4 revision v1.3 -> needs the image built for v1
   2. Image: tab5-tour-...-chip-v1.bin (7.7 MB)
      checksum ok
   3. Flashing (about 10-30 s). Do not unplug.
   Wrote 7742528 bytes (3564209 compressed) at 0x00000000 in 30.1 seconds
   Hash of data verified.
   Done. The Tab5 restarts into the tour by itself; the menu appears after about 3 seconds.
   ```

   `flash.py -p PORT` picks the port when several Espressif boards are plugged in.
   Flashing replaces everything up to the end of the firmware, including a saved Wi-Fi
   network; your files on the internal storage stay.

No Python at all? Espressif's browser flasher (`https://espressif.github.io/esptool-js/`,
Chrome or Edge) can write the same file: connect, read the chip revision it prints,
choose the `-chip-v1` file for revisions below v3.0 (else `-chip-v3`), flash address `0x0`.
(Not tested with the Tab5 yet.)

## B. Install the toolchain

ESP-IDF is Espressif's SDK: compiler, libraries and the `idf.py` build tool. This repo
uses **v5.5.6**. `setup/setup.sh` (macOS/Linux) and `setup/setup.ps1` (Windows) follow
Espressif's documented command-line install (`git clone` + `install.sh esp32p4` /
`install.ps1 esp32p4`), installing only what the ESP32-P4 needs, and then test-build
`demos/hello_touch`. They reuse an ESP-IDF 5.5 that is already there (`$IDF_PATH`,
`~/esp/esp-idf-v5.5.6`, an install made with Espressif's Windows installer or its EIM
installation manager), so running them again costs seconds.

Exit codes: `0` ready, `1` failed (the message says why), `2` you need to do something
first (it prints the exact command). Options: `--check` / `-Check` (report only, change
nothing), `--no-build` / `-NoBuild`, `--idf-dir DIR` / `-IdfDir DIR`. Log: `setup/setup.log`.

### macOS (not yet run on a real Mac)

```
setup/setup.sh
```

What it does, and what may stop it:

1. **Apple command line tools** (git, basic compilers). If missing it stops with
   `ACTION NEEDED: ... xcode-select --install`: run that, click *Install* in the window
   (~5 min), run setup again.
2. **Homebrew** (the usual macOS package manager). If missing it stops and prints
   Homebrew's official install command; that one asks for your password, so a person
   has to run it. Then follow the "Next steps" it prints and run setup again.
3. `brew install` of `dfu-util`, `libusb`, `ccache` and, if no Python 3.10-3.14 is found,
   `python@3.13` (no password needed). cmake and ninja come from ESP-IDF itself.
4. Downloads ESP-IDF to `~/esp/esp-idf-v5.5.6` and runs its `install.sh esp32p4`
   (compiler to `~/.espressif`).
5. Test build. On Apple-silicon Macs ESP-IDF uses native arm64 tools; if a tool fails
   with "bad CPU type", Espressif's fix is
   `/usr/sbin/softwareupdate --install-rosetta --agree-to-license`.

### Windows (not yet run on a real PC)

In PowerShell, from the repo folder:

```
powershell -NoProfile -ExecutionPolicy Bypass -File setup\setup.ps1
```

1. **Git and Python.** If missing it stops and prints
   `winget install --id Git.Git -e --source winget` or
   `winget install --id Python.Python.3.13 -e --source winget`. Run it, **open a new
   terminal** (so the new programs are on PATH), run setup again. The Microsoft Store
   "python" placeholder is ignored.
2. Downloads ESP-IDF to `%USERPROFILE%\esp\esp-idf-v5.5.6` (or `C:\esp\esp-idf-v5.5.6`
   when your user folder has spaces or brackets in its name, which ESP-IDF cannot handle)
   and runs its `install.ps1 esp32p4`; the compiler goes to `%USERPROFILE%\.espressif`.
3. Test build.

No driver is needed: Windows 10/11 shows the Tab5 as "USB Serial Device (COMx)".

The graphical alternative is Espressif's installer (for v5.x the "ESP-IDF Tools
Installer", newer: the "ESP-IDF Installation Manager" (EIM), `winget install Espressif.EIM`).
If you install v5.5.6 that way, `setup.ps1` finds and reuses it.

### Linux

```
setup/setup.sh
```

Linux packages need administrator rights, so the script only *prints* the command for
your distribution and stops (exit code 2), e.g. on Ubuntu/Debian (Espressif's list):

```
sudo apt-get install -y git wget flex bison gperf python3 python3-pip python3-venv cmake ninja-build ccache libffi-dev libssl-dev dfu-util libusb-1.0-0
```

Strictly needed are only git, Python with `venv`, and libusb-1.0 (ESP-IDF's install
checks its debugger tool, which fails without libusb); tested on a bare Ubuntu 22.04 with
just `git python3 python3-venv libusb-1.0-0`: cmake and ninja then come from ESP-IDF
itself. The rest of Espressif's list is recommended (ccache makes clean rebuilds faster).

It also checks that you may open the Tab5's USB port. If not, it prints (and carries on):

```
sudo usermod -aG dialout $USER        # then log out and back in
```

(`uucp` instead of `dialout` on Arch). An alternative that needs no re-login is a udev
rule, see [troubleshooting](troubleshooting.md#permission-denied-linux).

**A real run** on a clean Ubuntu 22.04 (container, 8-core PC, fast internet), after
installing the packages above:

```
[1] Basic tools (git, Python)
[2] System packages
    OK    git 2.34.1
    OK    ccache
    OK    Python for ESP-IDF: /usr/bin/python3.10 (3.10)
[3] Access to the Tab5's USB serial port
    NOTE  you are not in group 'dialout', so flashing will fail with 'Permission denied'. ...
[4] ESP-IDF v5.5.6
    ..    downloading ESP-IDF v5.5.6 from https://github.com/espressif/esp-idf.git ...
    OK    downloaded to /home/you/esp/esp-idf-v5.5.6 in 40 s
[5] Compiler and Python packages for esp32p4 (ESP-IDF install.sh)
    OK    installed in 74 s
    OK    idf.py runs
    OK    wrote .../setup/local.env (used by setup/env.sh)
[6] Test build: demos/hello_touch/standalone ...
    OK    built hello_touch.bin in 135 s
Ready. ESP-IDF v5.5.6: /home/you/esp/esp-idf-v5.5.6
```

Total 4 min 14 s. A second run takes ~5 s and changes nothing.

### Measured size and time (Linux, clean install)

| What | Where | Size |
| --- | --- | --- |
| ESP-IDF v5.5.6 (shallow git copy) | `~/esp/esp-idf-v5.5.6` | 0.7 GB |
| RISC-V compiler, debugger, tools for esp32p4 | `~/.espressif/tools` | 2.2 GB |
| Downloaded archives (can be deleted) | `~/.espressif/dist` | 0.33 GB |
| ESP-IDF Python environment | `~/.espressif/python_env` | 0.09 GB |
| Component download cache, pip cache | `~/.cache` | 0.4 GB |
| One small demo: `build/` + `managed_components/` | in the demo's `standalone/` | 0.35 + 0.33 GB |
| The tour: `build/` + `managed_components/` | in `tour/` | 0.85 + 0.42 GB |

Download: ~0.35 GB of compiler archives, ~0.2 GB for the ESP-IDF copy, ~0.3 GB of
libraries on a first build. Time: clone 40 s, compiler install 74 s, first small build
2 min 15 s, first tour build ~2.5 min (8 cores); after that a one-file change rebuilds
in about 10 s.

### Running ESP-IDF commands (people and Claude Code)

ESP-IDF works only in a shell where it has been *activated* (PATH and a few variables).
`setup/env.sh` / `setup\env.ps1` do that for this repo:

| | Interactive terminal (repo folder) | One-off command (scripts, Claude Code) |
| --- | --- | --- |
| macOS, Linux | `. setup/env.sh` | `bash -c '. setup/env.sh && idf.py -C tour build'` |
| Windows PowerShell | `. .\setup\env.ps1` | `powershell -NoProfile -ExecutionPolicy Bypass -Command ". .\setup\env.ps1; idf.py -C tour build"` |

Claude Code on Windows runs commands in Git Bash; the PowerShell line above works from
there unchanged. Claude Code's shell does not keep state between commands, so activate in
every command (it takes about a second). The Python tools in `tools/` need only
`pyserial`; inside the activated environment they just work (`python tools/...`).

## C. Build and flash

From the repo folder (with ESP-IDF activated as above):

```
idf.py -C tour build                     # 2-5 min the first time, then seconds
idf.py -C tour -p PORT flash             # ~10-30 s; the Tab5 restarts into the new firmware
python tools/doctor.py                   # port, chip, firmware, Wi-Fi: all ok?
python tools/screenshot.py -o shot.png   # what the screen shows
```

`PORT` is what `tools/doctor.py` prints: `/dev/ttyACM0` on Linux, `/dev/cu.usbmodem...`
on macOS (use `cu.`, not `tty.`), `COM5` or similar on Windows. Without `-p`, `idf.py`
guesses, which is fine when the Tab5 is the only board plugged in.

A single demo builds on its own, faster and smaller:

```
idf.py -C demos/hello_touch/standalone build
idf.py -C demos/hello_touch/standalone -p PORT flash
```

Then the first change: ask your Claude *"add a button to hello_touch that ..., flash it
and show me a screenshot"*. It reads `CLAUDE.md`, edits `demos/hello_touch/hello_touch.c`,
builds, flashes, takes a screenshot, looks at it and tells you what it checked.

`idf.py monitor` shows the live log but waits for Ctrl+] to quit; `python tools/monitor.py
--reset --seconds 15` prints the boot log and stops by itself.

## Chip revision (v1 or v3)

ESP32-P4 chips exist in two families that need differently built firmware: revisions
**below v3.0** (all Tab5 units we have seen so far, e.g. v1.3) and **v3.0 and newer**.
Firmware built for the wrong family does not start (the log says the chip revision is
not supported; the screen stays dark).

`python tools/doctor.py` tells you which one your Tab5 has. The repo builds for v1 by
default. For a v3 chip, create a file `tab5.local` in the repo root containing

```
TAB5_CHIP_REV=v3
```

and delete old build folders (`idf.py -C tour fullclean`), or build into a separate
folder: `idf.py -C tour -B build-v3 -DTAB5_CHIP_REV=v3 build`. A build folder made for
one family refuses to build for the other with a clear message. The prebuilt
`flash.py` chooses by itself.

## Wi-Fi

The network demos (Wi-Fi Clock, Weather, Web Remote, Status Board, Code Scanner,
Photo Reader, Motion Alarm alerts) need a **2.4 GHz** Wi-Fi network (the Wi-Fi chip, an
ESP32-C6, has no 5 GHz radio; most home routers offer both under one name, which is fine). Either open
**Wi-Fi Clock** on the Tab5 and pick your network, or from the computer:

```
python tools/tab5.py wifi set "NETWORK" "PASSWORD"
python tools/tab5.py wifi status
```

The Tab5 remembers it. After each restart it takes about 12 seconds to connect (the first
attempts often fail and are retried automatically).

## Updating the repo

```
git pull
idf.py -C tour build
```

If the build fails after a pull with strange configuration or partition errors, the build
folder holds old settings: delete it (`idf.py -C tour fullclean`, or delete `tour/build`)
and build again. Re-run `setup/setup.sh` if the README says the ESP-IDF version changed.

## Removing everything

Delete the repo folder, `~/esp/esp-idf-v5.5.6` (Windows: `%USERPROFILE%\esp\esp-idf-v5.5.6`
or `C:\esp\esp-idf-v5.5.6`) and `~/.espressif` (Windows: `%USERPROFILE%\.espressif`),
unless other ESP-IDF projects use them. `~/.cache/Espressif` holds downloaded libraries.
