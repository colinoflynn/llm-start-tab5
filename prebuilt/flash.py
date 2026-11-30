#!/usr/bin/env python3
"""Flash a prebuilt tour image onto a Tab5 with nothing but Python + esptool.

    python -m pip install esptool          # once
    python flash.py                        # finds the Tab5 and the right image, flashes it
    python flash.py -p COM5                # pick the port yourself
    python flash.py --image FILE.bin       # flash this image (still checks the chip revision)
    python flash.py --erase-settings       # also forget saved settings (Wi-Fi network, time zone, scores)
    python flash.py --erase                # erase the whole flash first (settings AND files)

ESP32-P4 chips below revision v3.0 and from v3.0 on need different firmware;
this script asks the chip which one it is and picks the matching image from the
same folder (tab5-tour-*-chip-v1.bin or ...-chip-v3.bin, listed in manifest.json).

What it changes on the Tab5: the firmware (bootloader, partition table, app).
Saved settings (Wi-Fi network, time zone, best scores: the "nvs" area at
0x9000-0xEFFF) are kept unless you use --erase-settings; the files area
(photos, recordings on internal storage) is not touched unless you use --erase. To go back to M5Stack's own firmware, see the repo README
("Restoring the factory firmware").
"""
import argparse
import hashlib
import json
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ESPRESSIF_VID = 0x303A
# Settings area of partitions.csv (nvs + phy_init) that a normal flash leaves alone.
KEEP_START, KEEP_END = 0x9000, 0x10000


def die(msg, code=1):
    print("\nFAILED: " + msg)
    sys.exit(code)


def esptool_base():
    try:
        import esptool  # noqa: F401
    except ImportError:
        die("esptool is not installed for this Python (%s).\n"
            "Install it:  %s -m pip install esptool\n"
            "(On macOS/Linux use python3 if python is not found.)" % (sys.executable, sys.executable))
    return [sys.executable, "-m", "esptool"]


def cmd_name(name):
    """esptool v5 spells commands with hyphens (write-flash); v4 with underscores."""
    try:
        import esptool
        major = int(str(getattr(esptool, "__version__", "4")).split(".")[0])
    except (ImportError, ValueError):
        major = 4
    return name.replace("_", "-") if major >= 5 else name


def run(args, capture=True):
    print("  $ esptool " + " ".join(args))
    if capture:
        r = subprocess.run(esptool_base() + args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        return r.returncode, r.stdout.decode("utf-8", "replace")
    return subprocess.run(esptool_base() + args).returncode, ""


def find_port(arg):
    if arg:
        return arg
    if os.environ.get("TAB5_PORT"):
        return os.environ["TAB5_PORT"]
    try:
        from serial.tools import list_ports
    except ImportError:
        die("pyserial missing (it comes with esptool): %s -m pip install esptool" % sys.executable)
    found = [p for p in list_ports.comports() if p.vid == ESPRESSIF_VID]
    if len(found) == 1:
        return found[0].device
    if not found:
        die("No Tab5 found on USB.\n"
            "- Use a USB-C cable that carries data (many charging cables do not).\n"
            "- Switch the Tab5 on; click the power/reset button briefly once.\n"
            "- Windows: it should appear in Device Manager under Ports as 'USB Serial Device (COMx)'.\n"
            "- Linux 'Permission denied': sudo usermod -aG dialout $USER, then log out and in.")
    die("Several Espressif devices found: %s.\nPick the Tab5 with -p PORT."
        % ", ".join("%s (%s)" % (p.device, p.serial_number or "?") for p in found))


def load_manifest(folder):
    p = os.path.join(folder, "manifest.json")
    if os.path.exists(p):
        with open(p, encoding="utf-8") as f:
            return json.load(f)
    # no manifest: guess from file names
    imgs = []
    for n in sorted(os.listdir(folder)):
        m = re.match(r"tab5-tour-.*-chip-(v[13])\.bin$", n)
        if m:
            imgs.append({"file": n, "chip": m.group(1)})
    return {"images": imgs}


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def main():
    try:
        sys.stdout.reconfigure(line_buffering=True)  # keep our lines in order with esptool's
    except AttributeError:
        pass
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-p", "--port", help="serial port (default: $TAB5_PORT or the only Espressif USB device)")
    ap.add_argument("--dir", default=HERE, help="folder with the images and manifest.json (default: this script's)")
    ap.add_argument("--image", help="flash this .bin instead of choosing from the folder")
    ap.add_argument("--erase", action="store_true", help="erase the whole flash first")
    ap.add_argument("--erase-settings", action="store_true",
                    help="also overwrite the settings area (saved Wi-Fi etc.); default keeps it")
    ap.add_argument("--yes", action="store_true", help="(kept for scripts; the script never asks)")
    a = ap.parse_args()

    port = find_port(a.port)
    print("Tab5 port: " + port)

    print("\n1. Asking the chip for its revision (the Tab5 restarts briefly)")
    rc, out = run(["--chip", "esp32p4", "-p", port, cmd_name("read_mac")])
    m = re.search(r"revision v(\d+)\.(\d+)", out)
    if rc != 0 or not m:
        print(out[-1500:])
        die("Could not talk to the chip. Close other programs using the port (serial monitors, other tools), "
            "unplug and plug in again, then retry.")
    major, minor = int(m.group(1)), int(m.group(2))
    fam = "v3" if major >= 3 else "v1"
    print("   ESP32-P4 revision v%d.%d -> needs the image built for %s" % (major, minor, fam))

    man = load_manifest(a.dir)
    if a.image:
        path = a.image
        n = os.path.basename(path)
        mm = re.search(r"chip-(v[13])", n)
        img_fam = mm.group(1) if mm else None
        if img_fam and img_fam != fam:
            die("%s is built for %s chips, but this Tab5 has a %s chip; it would not start. "
                "Use the -chip-%s image." % (n, img_fam, fam, fam))
        expect = None
    else:
        pick = [i for i in man.get("images", []) if i.get("chip") == fam]
        if not pick:
            die("No image for %s chips in %s. Download the release zip again (it holds both)." % (fam, a.dir))
        path = os.path.join(a.dir, pick[0]["file"])
        expect = pick[0].get("sha256")
    if not os.path.exists(path):
        die("Image not found: " + path)
    print("\n2. Image: %s (%.1f MB)" % (os.path.basename(path), os.path.getsize(path) / 1e6))
    if expect:
        got = sha256(path)
        if got != expect:
            die("Checksum mismatch: the download is damaged. Download it again.\n  expected %s\n  got      %s"
                % (expect, got))
        print("   checksum ok")

    if a.erase:
        print("\n3a. Erasing the whole flash (about 30 s)")
        rc, _ = run(["--chip", "esp32p4", "-p", port, cmd_name("erase_flash")], capture=False)
        if rc != 0:
            die("Erase failed. Unplug, plug in again and retry.")

    # The merged image covers 0x0 up to the end of the app, including the
    # settings area (nvs 0x9000-0xEFFF) and phy_init (0xF000), filled with 0xFF.
    # Unless asked, write only the parts around it so saved Wi-Fi survives.
    parts = [("0x0", path)]
    if not (a.erase or a.erase_settings):
        import tempfile
        data = open(path, "rb").read()
        tmp = tempfile.mkdtemp(prefix="tab5-flash-")
        head, app = os.path.join(tmp, "boot-and-table.bin"), os.path.join(tmp, "app.bin")
        open(head, "wb").write(data[:KEEP_START])
        open(app, "wb").write(data[KEEP_END:])
        parts = [("0x0", head), (hex(KEEP_END), app)]
        print("   keeping saved settings (0x%x-0x%x); --erase-settings to clear them" % (KEEP_START, KEEP_END - 1))
    print("\n3. Flashing (about 10-40 s). Do not unplug.")
    args = ["--chip", "esp32p4", "-p", port, cmd_name("write_flash")]
    for off, f in parts:
        args += [off, f]
    rc, _ = run(args, capture=False)
    if rc != 0:
        die("Flashing failed part-way. That is not harmful: run this again. If it keeps failing: other cable, "
            "other USB port (not a hub), close other programs using the port. If the screen stays dark "
            "afterwards, click the power/reset button briefly once.")
    print("\nDone. The Tab5 restarts into the tour by itself; the menu appears after about 3 seconds.\n"
          "If the screen stays dark: click the power/reset button briefly once (holding it keeps it in download mode).")


if __name__ == "__main__":
    main()
