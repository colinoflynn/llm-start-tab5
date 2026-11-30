#!/usr/bin/env python3
"""Which ESP32-P4 chip revision does the Tab5 have, and does a firmware fit it?

ESP32-P4 chips before v3.0 ("v1": every Tab5 sold until 2026, e.g. v1.3) and from
v3.0 on ("v3") need different firmware: an image built for one does not boot on
the other (the bootloader stops with "chip revision not supported", or the
screen just stays black). This tool tells you which one you have and checks a
build before flashing.

    python tools/chiprev.py detect            # asks the chip (restarts the Tab5)
    python tools/chiprev.py image BUILD_DIR   # which family a build folder targets
    python tools/chiprev.py check BUILD_DIR   # both; exit code 2 on a mismatch

Build for a v3 chip:  idf.py -C tour -B tour/build-v3 -DTAB5_CHIP_REV=v3 build
(or put the line TAB5_CHIP_REV=v3 into the file tab5.local in the repo root).

Exit codes: 0 ok, 1 error (no board, cannot tell), 2 mismatch.
Needs esptool (part of ESP-IDF; `pip install esptool` works too).

Python use (from tools/): detect(port=None) -> (major, minor);
family(major) -> "v1"|"v3"; image_family(dir) -> "v1"|"v3"|None;
check(dir, port=None) -> (ok, message).
"""
import argparse
import json
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))


def find_port(port=None):
    sys.path.insert(0, HERE)
    import tab5link  # noqa: E402  (needs pyserial)
    return tab5link.find_port(port)


def family(major):
    return "v3" if major >= 3 else "v1"


def detect(port=None):
    """Chip revision (major, minor) read with esptool. Restarts the Tab5 into its app."""
    port = find_port(port)
    cmd = [sys.executable, "-m", "esptool", "--chip", "esp32p4", "-p", port,
           "--before", "default_reset", "--after", "hard_reset", "chip_id"]
    try:
        out = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired) as e:
        raise RuntimeError(f"could not run esptool: {e}")
    text = out.stdout + out.stderr
    m = re.search(r"revision v(\d+)\.(\d+)", text)
    if not m:
        tail = "\n".join(text.strip().splitlines()[-4:])
        raise RuntimeError("esptool did not report a chip revision. Is the port right and nothing "
                           "else (a monitor) using it?\n" + tail)
    return int(m.group(1)), int(m.group(2))


def image_family(path):
    """"v1"/"v3" for a build folder (sdkconfig) or a folder with chiprev.txt; None if unknown."""
    p = os.path.join(path, "chiprev.txt")
    if os.path.isfile(p):
        v = open(p).read().strip().lower()
        return v if v in ("v1", "v3") else None
    j = os.path.join(path, "config", "sdkconfig.json")
    if os.path.isfile(j):
        try:
            cfg = json.load(open(j))
            return "v1" if cfg.get("ESP32P4_SELECTS_REV_LESS_V3") else "v3"
        except (OSError, ValueError):
            pass
    s = os.path.join(path, "sdkconfig")
    if os.path.isfile(s):
        text = open(s).read()
        return "v1" if re.search(r"^CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y", text, re.M) else "v3"
    return None


def check(path, port=None):
    want = image_family(path)
    if want is None:
        return False, f"{path}: not a build folder (no sdkconfig or chiprev.txt), cannot tell its chip revision."
    major, minor = detect(port)
    have = family(major)
    if have == want:
        return True, f"OK: the Tab5 has an ESP32-P4 v{major}.{minor} chip and {path} is built for {want} chips."
    return False, (f"This firmware is built for ESP32-P4 {want}.x chips but the Tab5 has a v{major}.{minor} chip: "
                   f"it would not start. Build for this board with -DTAB5_CHIP_REV={have} "
                   f"(e.g. idf.py -C tour -B tour/build-{have} -DTAB5_CHIP_REV={have} build), "
                   f"or use the prebuilt image for {have}.")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest="cmd", required=True)
    p = sp.add_parser("detect", help="ask the chip (restarts the Tab5)")
    p.add_argument("-p", "--port")
    p.add_argument("--json", action="store_true")
    p = sp.add_parser("image", help="which chip family a build folder targets")
    p.add_argument("dir")
    p.add_argument("--json", action="store_true")
    p = sp.add_parser("check", help="detect + image; exit 2 on mismatch")
    p.add_argument("dir")
    p.add_argument("-p", "--port")
    a = ap.parse_args()
    try:
        if a.cmd == "detect":
            major, minor = detect(a.port)
            if a.json:
                print(json.dumps({"chip_rev": f"v{major}.{minor}", "major": major, "minor": minor,
                                  "family": family(major)}))
            else:
                print(f"v{major}.{minor} -> build family {family(major)}")
        elif a.cmd == "image":
            fam = image_family(a.dir)
            if a.json:
                print(json.dumps({"family": fam}))
            elif fam:
                print(fam)
            if not fam:
                print(f"{a.dir}: cannot tell (no sdkconfig or chiprev.txt)", file=sys.stderr)
                sys.exit(1)
        else:
            ok, msg = check(a.dir, a.port)
            print(msg)
            sys.exit(0 if ok else 2)
    except RuntimeError as e:
        print(f"error: {e}", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
