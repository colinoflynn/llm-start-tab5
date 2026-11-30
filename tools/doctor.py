#!/usr/bin/env python3
"""Check this computer and the Tab5, and say what is wrong and how to fix it.

    python tools/doctor.py            # human-readable report
    python tools/doctor.py --json     # the same as JSON (for scripts and Claude)
    python tools/doctor.py --no-board # only check the computer
    python tools/doctor.py -p PORT    # pick the Tab5 when several are plugged in

Works with plain Python 3.8+ (no ESP-IDF shell needed). Board checks need
pyserial and the chip check esptool; when this Python lacks pyserial and
setup/setup.sh has installed ESP-IDF, the doctor re-runs itself with ESP-IDF's
Python (which has both). Otherwise: python -m pip install pyserial esptool.

What it does to the board: it talks to the running firmware over USB without
restarting it. Only if the firmware does not answer does it ask the chip
itself through esptool, which restarts the Tab5 (it comes back by itself;
--no-reset skips that step).

Exit code: 0 all good, 1 at least one problem (FAIL), 2 only notes (WARN).
"""
import argparse
import glob
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
sys.path.insert(0, HERE)

IDF_WANT = "5.5.6"
IDF_SERIES = "5.5"
ESPRESSIF_VID = 0x303A
# Measured on Linux (see docs/getting-started.md): ESP-IDF tree ~0.7 GB, compiler +
# Python env for esp32p4 ~2.6 GB, first project build ~0.9 GB (+0.35 GB libraries).
DISK_NEED_INSTALL_GB = 6.0
DISK_NEED_BUILD_GB = 2.0

SYSTEM = platform.system()  # Linux, Darwin, Windows

checks = []   # list of dicts: id, status, summary, fix
facts = {}


def add(cid, status, summary, fix=None):
    checks.append({"id": cid, "status": status, "summary": summary, "fix": fix})


# ---- computer ----------------------------------------------------------------------

def read_local_env():
    env = {}
    p = os.path.join(REPO, "setup", "local.env")
    if os.path.exists(p):
        with open(p, encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if line and not line.startswith("#") and "=" in line:
                    k, v = line.split("=", 1)
                    env[k.strip()] = v.strip()
    return env


def idf_version_of(path):
    f = os.path.join(path, "tools", "cmake", "version.cmake")
    try:
        text = open(f, encoding="utf-8").read()
    except OSError:
        return None
    parts = [re.search(r"IDF_VERSION_%s\s+(\d+)" % k, text) for k in ("MAJOR", "MINOR", "PATCH")]
    if not all(parts):
        return None
    return ".".join(m.group(1) for m in parts)


def setup_cmd():
    return ("powershell -NoProfile -ExecutionPolicy Bypass -File setup\\setup.ps1" if SYSTEM == "Windows"
            else "setup/setup.sh")


def check_python():
    v = sys.version_info
    facts["python"] = "%d.%d.%d" % v[:3]
    facts["python_exe"] = sys.executable
    if v < (3, 8):
        add("python", "fail", "Python %d.%d is too old for these tools" % v[:2], "Install Python 3.10-3.13.")
    else:
        add("python", "ok", "Python %s (%s)" % (facts["python"], sys.executable))
    try:
        import serial  # noqa: F401
        facts["pyserial"] = True
        add("pyserial", "ok", "pyserial installed (needed by tools/*.py)")
    except ImportError:
        facts["pyserial"] = False
        add("pyserial", "fail", "pyserial is missing in this Python, so the tools cannot reach the Tab5",
            "Run inside the ESP-IDF environment (. setup/env.sh / setup\\env.ps1), or: %s -m pip install pyserial"
            % os.path.basename(sys.executable))


def esptool_cmd():
    """Command prefix that runs esptool, or None."""
    try:
        import esptool  # noqa: F401
        return [sys.executable, "-m", "esptool"]
    except ImportError:
        pass
    venv = facts.get("idf_python_env")
    if venv:
        py = os.path.join(venv, "Scripts", "python.exe") if SYSTEM == "Windows" else os.path.join(venv, "bin", "python")
        if os.path.exists(py):
            return [py, "-m", "esptool"]
    exe = shutil.which("esptool") or shutil.which("esptool.py")
    return [exe] if exe else None


def find_idf():
    env = read_local_env()
    cands = []
    if os.environ.get("IDF_PATH"):
        cands.append(("IDF_PATH", os.environ["IDF_PATH"]))
    if env.get("TAB5_IDF_PATH"):
        cands.append(("setup/local.env", env["TAB5_IDF_PATH"]))
    home = os.path.expanduser("~")
    for p in (os.path.join(home, "esp", "esp-idf-v" + IDF_WANT), os.path.join(home, "esp", "esp-idf"),
              os.path.join(home, ".espressif", "v" + IDF_WANT, "esp-idf"),
              r"C:\esp\esp-idf-v" + IDF_WANT, r"C:\Espressif\frameworks\esp-idf-v" + IDF_WANT):
        cands.append(("default location", p))
    other = None
    for how, p in cands:
        v = idf_version_of(p)
        if v and v.startswith(IDF_SERIES + "."):
            return how, p, v, env
        if v and not other:
            other = (p, v)
    return None, None, other, env


def check_toolchain():
    how, path, ver, env = find_idf()
    if not path:
        msg = "ESP-IDF %s not found" % IDF_SERIES
        if ver:
            msg += " (found v%s at %s, which is a different version)" % (ver[1], ver[0])
        add("idf", "fail", msg, "Run %s (installs ESP-IDF v%s; ~6 GB, 10-20 min)." % (setup_cmd(), IDF_WANT))
        return
    facts["idf_path"] = path
    facts["idf_version"] = ver
    status = "ok" if ver == IDF_WANT else "warn"
    add("idf", status, "ESP-IDF v%s at %s (via %s)" % (ver, path, how),
        None if status == "ok" else "This repo is tested with v%s; v%s should work." % (IDF_WANT, ver))
    if not env:
        add("setup_env", "warn", "setup/local.env missing: setup has not been run in this clone",
            "Run %s (it reuses the ESP-IDF found above)." % setup_cmd())
    tools = env.get("TAB5_IDF_TOOLS_PATH") or os.environ.get("IDF_TOOLS_PATH") or (
        r"C:\Espressif" if SYSTEM == "Windows" and os.path.isdir(r"C:\Espressif\tools") and
        not os.path.isdir(os.path.join(os.path.expanduser("~"), ".espressif")) else
        os.path.join(os.path.expanduser("~"), ".espressif"))
    facts["idf_tools_path"] = tools
    exe = "riscv32-esp-elf-gcc" + (".exe" if SYSTEM == "Windows" else "")
    gcc = glob.glob(os.path.join(tools, "tools", "riscv32-esp-elf", "*", "riscv32-esp-elf", "bin", exe))
    if gcc or shutil.which(exe):
        add("compiler", "ok", "RISC-V compiler for the ESP32-P4 installed")
    else:
        add("compiler", "fail", "RISC-V compiler (riscv32-esp-elf) not found in %s" % tools,
            "Run %s (it runs ESP-IDF's install script for esp32p4)." % setup_cmd())
    venv = env.get("TAB5_IDF_PYTHON_ENV")
    if not venv or not os.path.isdir(venv):
        envs = sorted(glob.glob(os.path.join(tools, "python_env", "idf%s_py*_env" % IDF_SERIES)))
        venv = envs[-1] if envs else None
    if venv:
        facts["idf_python_env"] = venv
        add("idf_python", "ok", "ESP-IDF Python environment: %s" % venv)
    elif not env.get("TAB5_IDF_ACTIVATE"):
        add("idf_python", "fail", "ESP-IDF Python environment for %s not found" % IDF_SERIES,
            "Run %s." % setup_cmd())
    if shutil.which("idf.py") or shutil.which("idf.py.exe"):
        facts["shell_activated"] = True
    else:
        facts["shell_activated"] = False
        add("shell", "ok", "this shell has no idf.py yet (normal); build with: %s" % (
            'powershell -NoProfile -ExecutionPolicy Bypass -Command ". .\\setup\\env.ps1; idf.py -C tour build"'
            if SYSTEM == "Windows" else "bash -c '. setup/env.sh && idf.py -C tour build'"))


def check_disk():
    paths = {"repo": REPO}
    if facts.get("idf_tools_path"):
        p = facts["idf_tools_path"]
        while p and not os.path.exists(p):
            p = os.path.dirname(p)
        paths["esp-idf tools"] = p or REPO
    installed = "idf_path" in facts
    need = DISK_NEED_BUILD_GB if installed else DISK_NEED_INSTALL_GB
    worst = None
    for name, p in paths.items():
        try:
            free = shutil.disk_usage(p).free / 1e9
        except OSError:
            continue
        facts["disk_free_gb_" + name.replace(" ", "_").replace("-", "_")] = round(free, 1)
        if worst is None or free < worst[1]:
            worst = (name, free, p)
    if worst is None:
        return
    name, free, p = worst
    if free < need:
        add("disk", "fail", "only %.1f GB free on the disk with the %s (%s)" % (free, name, p),
            "Free at least %.0f GB. Each project's build/ and managed_components/ folders can be deleted "
            "(they come back on the next build)." % need)
    elif free < need + 4:
        add("disk", "warn", "%.1f GB free (%s): enough for now, tight for several builds" % (free, name),
            "Delete build/ and managed_components/ folders of projects you no longer build.")
    else:
        add("disk", "ok", "%.1f GB free" % free)


# ---- board -------------------------------------------------------------------------

def list_espressif():
    from serial.tools import list_ports
    return [p for p in list_ports.comports() if p.vid == ESPRESSIF_VID]


def no_port_fix():
    tips = ["Use a USB-C cable that carries data (many charging cables do not): try another cable.",
            "Plug into the Tab5's USB-C port (not the USB-A one) and switch it on: one short click on the "
            "power/reset button; the screen should light up.",
            "If the screen stays dark, click the power/reset button briefly once (holding it puts the Tab5 "
            "into download mode)."]
    if SYSTEM == "Windows":
        tips.append("Windows 10/11 needs no driver: in Device Manager the Tab5 shows as 'USB Serial Device (COMx)' "
                    "under Ports. If it shows with a yellow mark, unplug, wait 5 s, plug in again.")
    elif SYSTEM == "Darwin":
        tips.append("On a Mac laptop, macOS may ask 'Allow accessory to connect?': click Allow. "
                    "The port is /dev/cu.usbmodem*; ls /dev/cu.* lists ports.")
    else:
        tips.append("ls /dev/ttyACM* and dmesg | tail show whether Linux saw the device.")
    tips.append("If it was working before: unplug, wait 5 s, plug in again.")
    return " ".join(tips)


def pick_port(arg):
    if arg:
        return arg, None
    if os.environ.get("TAB5_PORT"):
        return os.environ["TAB5_PORT"], None
    found = list_espressif()
    facts["espressif_ports"] = [{"port": p.device, "serial": p.serial_number, "description": p.description}
                                for p in found]
    if len(found) == 1:
        return found[0].device, None
    if not found:
        return None, "none"
    return None, "several"


def run_esptool(args, port, timeout=40):
    cmd = esptool_cmd()
    if not cmd:
        return None, "esptool not available"
    full = cmd + ["--chip", "esp32p4", "-p", port] + args
    try:
        r = subprocess.run(full, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)
    except subprocess.TimeoutExpired:
        return None, "esptool timed out"
    out = r.stdout.decode("utf-8", "replace")
    if r.returncode != 0 and "invalid choice" in out:
        # esptool v5 spells options with hyphens
        alt = [a.replace("_", "-") for a in args]
        r = subprocess.run(cmd + ["--chip", "esp32p4", "-p", port] + alt, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, timeout=timeout)
        out = r.stdout.decode("utf-8", "replace")
    return r.returncode, out


def parse_rev(out):
    m = re.search(r"revision v(\d+)\.(\d+)", out or "")
    return (int(m.group(1)), int(m.group(2))) if m else None


def family(major):
    return "v3" if major >= 3 else "v1"


def query_firmware(port):
    """Ask the running starter firmware. Returns dict or None if it does not answer."""
    import tab5link
    res = {}
    try:
        link = tab5link.Link(port)
    except Exception as e:  # noqa: BLE001
        msg = str(e)
        res["open_error"] = msg
        return res
    try:
        try:
            lines, _ = link.command("info", timeout=3)
        except TimeoutError:
            res["answer"] = False
            return res
        res["answer"] = True
        for l in lines:
            k, _, v = l.partition(" ")
            res[k] = v
        try:
            lines, _ = link.command("sysinfo", timeout=15)
            if lines and not lines[0].startswith("error"):
                res["sysinfo"] = json.loads("\n".join(lines))
        except (TimeoutError, ValueError):
            pass
        try:
            lines, _ = link.command("wifi status", timeout=5)
            for l in lines:
                k, _, v = l.partition(" ")
                res["wifi_" + k] = v
        except TimeoutError:
            pass
    finally:
        link.close()
    return res


def build_family(d):
    """Which chip family a build dir targets: via tools/chiprev.py if present, else sdkconfig."""
    try:
        import chiprev
        f = chiprev.image_family(d)
        if f:
            return f
    except Exception:  # noqa: BLE001
        pass
    sc = os.path.join(d, "sdkconfig")
    if not os.path.exists(sc):
        return None
    text = open(sc, encoding="utf-8", errors="replace").read()
    if "CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y" in text:
        return "v1"
    if "CONFIG_IDF_TARGET=\"esp32p4\"" in text:
        return "v3"
    return None


def check_builds(chip_family):
    dirs = []
    for pat in ("tour/build*", "demos/*/standalone/build*"):
        dirs += [d for d in glob.glob(os.path.join(REPO, pat)) if os.path.isdir(d)]
    found = []
    for d in sorted(dirs):
        f = build_family(d)
        if not f:
            continue
        rel = os.path.relpath(d, REPO)
        found.append({"dir": rel, "family": f})
        if chip_family and f != chip_family:
            add("build_rev:" + rel, "warn",
                "%s is built for %s chips, this Tab5 needs %s: flashing it would not boot" % (rel, f, chip_family),
                "Build for this chip: put the line TAB5_CHIP_REV=%s in a file named tab5.local in the repo root, "
                "then delete %s and build again (or build into another folder: idf.py -C <project> -B build-%s "
                "-DTAB5_CHIP_REV=%s build)." % (chip_family, rel, chip_family, chip_family))
    facts["builds"] = found
    if found and chip_family and all(b["family"] == chip_family for b in found):
        add("build_rev", "ok", "existing builds match the chip (%s): %s" % (
            chip_family, ", ".join(b["dir"] for b in found)))


def check_board(a):
    if not facts.get("pyserial"):
        add("board", "fail", "cannot look for the Tab5 without pyserial", "See the pyserial line above.")
        return
    port, problem = pick_port(a.port)
    if problem == "none":
        add("port", "fail", "no Tab5 found on USB (no device with Espressif's USB id 303a)", no_port_fix())
        return
    if problem == "several":
        names = ", ".join("%s (serial %s)" % (p["port"], p["serial"]) for p in facts["espressif_ports"])
        add("port", "fail", "several Espressif devices: %s" % names,
            "Pick the Tab5: add -p PORT to every tool command, or set the environment variable TAB5_PORT=PORT. "
            "Unplug the others if unsure which one it is.")
        return
    facts["port"] = port
    if SYSTEM == "Linux" and os.path.exists(port) and not os.access(port, os.R_OK | os.W_OK):
        grp = "dialout"
        try:
            import grp as _g
            grp = _g.getgrgid(os.stat(port).st_gid).gr_name
        except Exception:  # noqa: BLE001
            pass
        add("port", "fail", "found %s but you may not open it (Permission denied)" % port,
            "sudo usermod -aG %s $USER, then log out and back in (or see docs/troubleshooting.md for a udev rule "
            "that works without logging out)." % grp)
        return
    add("port", "ok", "Tab5 USB port: %s" % port)

    fw = query_firmware(port)
    facts["firmware"] = fw
    chip = None
    if fw.get("open_error"):
        err = fw["open_error"]
        busy = re.search(r"busy|in use|denied|resource|could not open|Access is denied", err, re.I)
        add("port_open", "fail", "could not open %s: %s" % (port, err),
            "Another program has the port open (a serial monitor, idf.py monitor, another tool or a second Claude "
            "session). Close it and run again." if busy else "Unplug and plug in again, then run again.")
        return
    if fw.get("answer"):
        si = fw.get("sysinfo") or {}
        app = fw.get("app", "?")
        desc = "firmware '%s' is running (elf %s, up %s s)" % (
            app, fw.get("elf_sha256", "?"), int(fw.get("uptime_ms", "0") or 0) // 1000)
        if si.get("app_version"):
            desc += ", version %s, built %s" % (si.get("app_version"), si.get("build_time", "?"))
        add("firmware", "ok", desc)
        facts["firmware_app"] = app
        if si.get("chip_rev_major") is not None:
            chip = (si["chip_rev_major"], si.get("chip_rev_minor", 0))
            facts["chip_source"] = "firmware sysinfo"
        if si.get("board_version") is not None:
            facts["board_version"] = si.get("board_version")
            facts["panel"] = si.get("panel")
        saved = fw.get("wifi_saved_credentials")
        if saved is not None:
            facts["wifi_saved"] = saved == "yes"
            facts["wifi_state"] = fw.get("wifi_state")
            if saved == "yes":
                add("wifi", "ok", "Wi-Fi saved on the Tab5 (%s, state %s, ip %s)" % (
                    fw.get("wifi_ssid", "?"), fw.get("wifi_state", "?"), fw.get("wifi_ip", "?")),
                    None)
            else:
                add("wifi", "warn", "no Wi-Fi network saved on the Tab5 (the network demos need one)",
                    'python tools/tab5.py wifi set "NETWORK" "PASSWORD"  (or open Wi-Fi Clock on the screen). '
                    "After a reboot it takes about 12 s to get an address.")
    else:
        # Not our firmware, or no firmware, or the chip waits in download mode.
        facts["firmware_app"] = None
        rc, out = run_esptool(["--before", "no_reset", "--after", "no_reset", "--connect-attempts", "1",
                               "read_mac"], port, timeout=20)
        if rc == 0:
            facts["download_mode"] = True
            chip = parse_rev(out)
            facts["chip_source"] = "esptool (chip was already in download mode)"
            add("download_mode", "warn",
                "the Tab5 is waiting in download mode (screen dark, no app running)",
                "Flashing works in this state: flash the tour (prebuilt/flash.py or idf.py -C tour flash). "
                "If it stays dark after flashing, click the power/reset button SHORTLY once: holding it keeps it in "
                "download mode.")
        else:
            facts["download_mode"] = False
            add("firmware", "warn",
                "the Tab5 does not answer the starter tools (it runs other firmware, e.g. M5Stack's factory demo, "
                "or the app crashed)",
                "Flash the tour: prebuilt/flash.py (no toolchain) or idf.py -C tour flash. "
                "To see what it prints: python tools/monitor.py --reset --seconds 15")
            if a.no_reset:
                add("chip", "warn", "chip revision not checked (--no-reset)", None)
            else:
                rc, out = run_esptool(["read_mac"], port)
                if rc is None:
                    add("chip", "warn", "could not ask the chip: %s" % out,
                        "python -m pip install esptool (or run inside the ESP-IDF environment)")
                else:
                    chip = parse_rev(out)
                    facts["chip_source"] = "esptool (board was restarted)"
                    if chip is None:
                        add("chip", "fail", "esptool could not talk to the chip",
                            "Unplug, plug in again, close other programs using the port; output was: "
                            + " | ".join(out.strip().splitlines()[-3:]))
    if chip is None and fw.get("answer"):
        # firmware without the sysinfo command (a standalone demo): ask the chip
        if a.no_reset:
            add("chip", "warn", "chip revision not checked (firmware has no sysinfo; --no-reset given)")
        else:
            rc, out = run_esptool(["read_mac"], port)
            chip = parse_rev(out) if rc == 0 else None
            if chip:
                facts["chip_source"] = "esptool (board was restarted)"
            else:
                add("chip", "warn", "could not read the chip revision with esptool",
                    "python -m pip install esptool, or run inside the ESP-IDF environment")
    if chip:
        fam = family(chip[0])
        facts["chip_rev"] = "v%d.%d" % chip
        facts["chip_family"] = fam
        add("chip", "ok", "ESP32-P4 revision v%d.%d -> needs firmware built for %s (%s)" % (
            chip[0], chip[1], fam, "chips below v3.0" if fam == "v1" else "chips v3.0 and newer"))
        si = (fw or {}).get("sysinfo") or {}
        if "firmware_built_for_rev_ge_v3" in si:
            built = "v3" if si["firmware_built_for_rev_ge_v3"] else "v1"
            if built != fam:
                add("firmware_rev", "fail", "running firmware is built for %s but the chip is %s" % (built, fam),
                    "Rebuild with TAB5_CHIP_REV=%s (see docs/troubleshooting.md)." % fam)
        check_builds(fam)


def reexec_with_idf_python():
    """No pyserial here, but ESP-IDF's Python has it: run the doctor with that one instead."""
    if os.environ.get("TAB5_DOCTOR_REEXEC"):
        return
    try:
        import serial  # noqa: F401
        return
    except ImportError:
        pass
    env = read_local_env()
    venvs = [env.get("TAB5_IDF_PYTHON_ENV")] if env.get("TAB5_IDF_PYTHON_ENV") else []
    tools = env.get("TAB5_IDF_TOOLS_PATH") or os.environ.get("IDF_TOOLS_PATH") or os.path.join(
        os.path.expanduser("~"), ".espressif")
    venvs += sorted(glob.glob(os.path.join(tools, "python_env", "idf%s_py*_env" % IDF_SERIES)), reverse=True)
    for v in venvs:
        py = os.path.join(v, "Scripts", "python.exe") if SYSTEM == "Windows" else os.path.join(v, "bin", "python")
        if os.path.exists(py):
            e = dict(os.environ, TAB5_DOCTOR_REEXEC="1")
            sys.exit(subprocess.call([py, os.path.abspath(__file__)] + sys.argv[1:], env=e))


def main():
    reexec_with_idf_python()
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-p", "--port", help="serial port of the Tab5 (default: $TAB5_PORT or auto-detect)")
    ap.add_argument("--json", action="store_true", help="print JSON instead of text")
    ap.add_argument("--no-board", action="store_true", help="skip everything that needs the Tab5")
    ap.add_argument("--no-reset", action="store_true",
                    help="never restart the Tab5 (skips the esptool chip check when the firmware is silent)")
    a = ap.parse_args()

    facts["os"] = "%s %s (%s)" % (SYSTEM, platform.release(), platform.machine())
    facts["repo"] = REPO
    t0 = time.time()
    check_python()
    check_toolchain()
    check_disk()
    if a.no_board:
        add("board", "skip", "board not checked (--no-board)")
    else:
        try:
            check_board(a)
        except Exception as e:  # noqa: BLE001  (never die with a traceback in front of a newcomer)
            add("board", "fail", "board check crashed: %s: %s" % (type(e).__name__, e),
                "Unplug and plug in the Tab5, close other programs using the port, run again.")

    worst = "ok"
    for c in checks:
        if c["status"] == "fail":
            worst = "fail"
        elif c["status"] == "warn" and worst == "ok":
            worst = "warn"
    code = {"ok": 0, "fail": 1, "warn": 2}[worst]
    facts["seconds"] = round(time.time() - t0, 1)

    if a.json:
        print(json.dumps({"result": worst, "exit_code": code, "checks": checks, "facts": facts}, indent=2))
    else:
        mark = {"ok": "ok  ", "warn": "WARN", "fail": "FAIL", "skip": "skip"}
        for c in checks:
            print("[%s] %s" % (mark[c["status"]], c["summary"]))
            if c["fix"] and c["status"] in ("warn", "fail"):
                print("       fix: " + c["fix"])
        print()
        print({"ok": "All good.", "warn": "Works, with notes above.",
               "fail": "Problems found: see the FAIL lines and their fixes."}[worst])
    sys.exit(code)


if __name__ == "__main__":
    main()
