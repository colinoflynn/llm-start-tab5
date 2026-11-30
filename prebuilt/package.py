#!/usr/bin/env python3
"""Turn two tour builds (one per chip revision) into a release folder + zip.

    python prebuilt/package.py --v1 tour/build --v3 tour/build-v3 --out release/
    python prebuilt/package.py --v1 DIR [--v3 DIR] --version 2026.11.30 --out DIR

Each DIR is an ESP-IDF build folder (or a copy holding flash_args and the .bin
files it names, plus chiprev.txt). The script checks that each build really
targets the revision it is given for, merges bootloader + partition table +
app into ONE file per revision (esptool merge_bin, flashed at offset 0x0),
and writes:

    tab5-tour-<version>-chip-v1.bin   for ESP32-P4 chips below v3.0
    tab5-tour-<version>-chip-v3.bin   for ESP32-P4 v3.0 and newer
    flash.py, manifest.json, SHA256SUMS, README.txt
    tab5-tour-<version>.zip           all of the above, the file to publish

Run it inside the ESP-IDF environment (it uses that esptool), or anywhere
esptool is installed.
"""
import argparse
import datetime
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(REPO, "tools"))


def die(msg):
    sys.exit("package.py: " + msg)


def family_of(d):
    """v1/v3 for a build dir: tools/chiprev.py if available, else chiprev.txt / sdkconfig."""
    try:
        import chiprev
        f = chiprev.image_family(d)
        if f:
            return f
    except Exception:  # noqa: BLE001
        pass
    t = os.path.join(d, "chiprev.txt")
    if os.path.exists(t):
        return open(t).read().strip()
    for sc in (os.path.join(d, "sdkconfig"), os.path.join(d, "config", "sdkconfig")):
        if os.path.exists(sc):
            text = open(sc, encoding="utf-8", errors="replace").read()
            return "v1" if "CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y" in text else "v3"
    return None


def app_info(d):
    info = {}
    desc = os.path.join(d, "project_description.json")
    if os.path.exists(desc):
        j = json.load(open(desc))
        info["idf_version"] = j.get("git_revision") or j.get("idf_ver")
        info["project"] = j.get("project_name")
    return info


def merge(build, out_path):
    fa = os.path.join(build, "flash_args")
    if not os.path.exists(fa):
        die("%s has no flash_args: is it a finished ESP-IDF build folder?" % build)
    tokens = open(fa).read().split()
    # files named in flash_args must exist
    for t in tokens:
        if t.endswith(".bin") and not os.path.exists(os.path.join(build, t)):
            die("%s names %s, which is missing" % (fa, t))
    try:
        import esptool
        v5 = int(str(esptool.__version__).split(".")[0]) >= 5
    except ImportError:
        die("esptool not found: run inside the ESP-IDF environment or pip install esptool")
    cmd = [sys.executable, "-m", "esptool", "--chip", "esp32p4"]
    if v5:
        tokens = [t.replace("_", "-") if t.startswith("--") else t for t in tokens]
        cmd += ["merge-bin", "-o", os.path.abspath(out_path)] + tokens
    else:
        cmd += ["merge_bin", "-o", os.path.abspath(out_path)] + tokens
    r = subprocess.run(cmd, cwd=build, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if r.returncode != 0:
        print(r.stdout.decode("utf-8", "replace"))
        die("esptool merge_bin failed for " + build)


def sha256(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def git_describe():
    try:
        return subprocess.run(["git", "-C", REPO, "describe", "--always", "--dirty", "--tags"],
                              stdout=subprocess.PIPE, stderr=subprocess.DEVNULL).stdout.decode().strip() or None
    except OSError:
        return None


README = """Tab5 starter: prebuilt tour firmware {version}
======================================================

Flash it with only Python (no ESP-IDF needed):

  1. Install esptool once:      python -m pip install esptool
     (macOS/Linux: python3 -m pip install esptool; if pip refuses with
      "externally-managed-environment", use: python3 -m pip install --user esptool
      or pipx install esptool)
  2. Connect the Tab5 with a USB-C DATA cable and switch it on.
  3. In this folder run:        python flash.py
     It asks the chip for its revision, picks the matching image, checks
     its checksum and flashes it (~30 s). The Tab5 restarts into the tour.

Files:
  tab5-tour-{version}-chip-v1.bin   for ESP32-P4 chips below v3.0 (Tab5 units sold so far)
  tab5-tour-{version}-chip-v3.bin   for ESP32-P4 v3.0 and newer
  Each is a complete image for offset 0x0. Manual equivalent:
    python -m esptool --chip esp32p4 -p PORT write_flash 0x0 tab5-tour-{version}-chip-v1.bin
  Flashing the wrong one does no damage; the Tab5 just will not start
  ("unsupported chip revision" in its log). Flash the other one.

flash.py keeps the saved settings (Wi-Fi network, time zone) by not writing
0x9000-0xFFFF; `python flash.py --erase-settings` clears them. Flashing the
whole .bin by hand at 0x0 (as above) erases them.
Source and documentation: {repo_url}
"""


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--v1", help="build folder for chips below v3.0")
    ap.add_argument("--v3", help="build folder for chips v3.0 and newer")
    ap.add_argument("--out", required=True, help="output folder (created; existing files with the same names replaced)")
    ap.add_argument("--version", help="version label (default: date + git commit)")
    ap.add_argument("--repo-url", default="https://github.com/OWNER/tab5-starter  (placeholder: set when published)")
    a = ap.parse_args()
    if not a.v1 and not a.v3:
        die("give --v1 and/or --v3")

    ver = a.version or "%s-%s" % (datetime.date.today().strftime("%Y%m%d"), (git_describe() or "local"))
    ver = re.sub(r"[^A-Za-z0-9._-]", "-", ver)
    os.makedirs(a.out, exist_ok=True)
    manifest = {"name": "tab5-starter tour", "version": ver, "built": datetime.datetime.now().isoformat(timespec="seconds"),
                "source": git_describe(), "chip": "esp32p4", "flash_offset": "0x0", "images": []}
    for fam, d in (("v1", a.v1), ("v3", a.v3)):
        if not d:
            continue
        d = os.path.abspath(d)
        got = family_of(d)
        if got != fam:
            die("%s is configured for %s chips, but was given as --%s. Refusing to mislabel it." % (d, got, fam))
        name = "tab5-tour-%s-chip-%s.bin" % (ver, fam)
        out = os.path.join(a.out, name)
        merge(d, out)
        entry = {"file": name, "chip": fam,
                 "for": "ESP32-P4 below v3.0" if fam == "v1" else "ESP32-P4 v3.0 and newer",
                 "bytes": os.path.getsize(out), "sha256": sha256(out)}
        entry.update(app_info(d))
        manifest["images"].append(entry)
        print("  %s  %.2f MB  %s" % (name, entry["bytes"] / 1e6, entry["sha256"][:16]))

    shutil.copy(os.path.join(HERE, "flash.py"), os.path.join(a.out, "flash.py"))
    with open(os.path.join(a.out, "manifest.json"), "w") as f:
        json.dump(manifest, f, indent=2)
    with open(os.path.join(a.out, "README.txt"), "w") as f:
        f.write(README.format(version=ver, repo_url=a.repo_url))
    files = [i["file"] for i in manifest["images"]] + ["flash.py", "manifest.json", "README.txt"]
    with open(os.path.join(a.out, "SHA256SUMS"), "w") as f:
        for n in files:
            f.write("%s  %s\n" % (sha256(os.path.join(a.out, n)), n))
    z = os.path.join(a.out, "tab5-tour-%s.zip" % ver)
    folder = "tab5-tour-%s" % ver
    with zipfile.ZipFile(z, "w", zipfile.ZIP_DEFLATED) as zf:
        for n in files + ["SHA256SUMS"]:
            zf.write(os.path.join(a.out, n), folder + "/" + n)
    print("  %s  %.2f MB" % (os.path.basename(z), os.path.getsize(z) / 1e6))
    print("Release folder: " + os.path.abspath(a.out))


if __name__ == "__main__":
    main()
