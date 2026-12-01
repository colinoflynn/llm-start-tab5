#!/usr/bin/env python3
"""Run every demo of the tour once (or several times) and report what broke.

    python tools/selftest.py                    # every demo once, screenshots in selftest-out/
    python tools/selftest.py --passes 3         # then 2 more quick rounds (memory / crash soak)
    python tools/selftest.py --passes 3 --full  # three full rounds (~15 min)
    python tools/selftest.py --only camera,weather
    python tools/selftest.py --json report.json
    python tools/selftest.py --camera-cycle-only   # only the camera re-open check (~3 min)
    python tools/selftest.py --network-only        # only the network check (~1.5 min)
    python tools/selftest.py --battery-only        # only the battery check (~40 s)

For each demo: open it, take a screenshot, drive it a little (remote commands,
taps on its buttons, injected camera pictures / sounds / sensor values, see
ACTIONS below), take another screenshot, go back to the menu, read the free
memory. The log is watched the whole time for crashes, asserts, watchdog
messages and failed allocations.

Needs the tour firmware on the Tab5 (`idf.py -C tour ...`), nothing else. It
does not restart the board (except when a demo crashes it). Wi-Fi demos need a
saved network (`tools/tab5.py wifi set ...`); without one they are run anyway
and their network steps are reported as warnings.

After the rounds comes the camera re-open check: the camera demos are opened
one after the other in an order that goes from every camera demo straight to
every other one (and to itself), with the REAL sensor (no injected pictures).
Each time the camera must deliver new frames (`cam status` frame counter) and
the screen must show no error text (`texts`: "Camera did not start", ...).

Then the network check (needs a saved Wi-Fi network; skipped without one):
1. Round trips Tab5 -> this PC: the script starts a tiny web server on this PC
   and the Tab5 fetches from it 20 times (`wifi rtt`). Slow or lost replies
   fail the test: that is how Wi-Fi power save showed (median 4.3 s instead of
   ~40 ms). If the PC's firewall blocks the Tab5 it is only a warning.
2. Web server hand-over: Status Board is opened and closed 3 times (12 s each),
   then Web Remote must start its web server on port 80 (it once could not:
   "Web server failed to start"), and this PC fetches /api/state 20 times.

Then the battery check (~40 s, at the menu, with injected values so it works
without a battery): no battery -> no indicator; 7.9 V -500 mA -> indicator,
state ok; 6.7 V -> "Battery low" message on screen; 6.3 V -> "Battery critical"
banner; 7.5 V +800 mA -> charging, no warning; then back to the real chip.

LOOK at the screenshots afterwards: the script checks that things respond, not
that they look right. Exit code: 0 all fine, 1 a crash / reset / hang / camera
failure / error text on screen, 2 warnings.
"""
import argparse
import http.server
import json
import os
import re
import socket
import statistics
import sys
import threading
import time
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import tab5link  # noqa: E402

TESTDATA = os.path.join(HERE, "testdata")

# Steps per demo. ("cmd", text[, expect]) sends a remote command, expect = a
# substring the answer should contain (else a warning); ("tap", x, y);
# ("drag", x1, y1, x2, y2); ("inject", jpg) / ("real",) for the camera;
# ("sleep", s); ("shot", label). Coordinates are screen pixels (720 x 1280).
ACTIONS = {
    "hello_touch": [("tap", 360, 400), ("drag", 100, 900, 600, 1100), ("sleep", 0.5)],
    "pine_drop": [("cmd", "game autoplay on", "ok"), ("cmd", "game start", "ok"), ("sleep", 4),
                  ("cmd", "audio status", "running yes"), ("cmd", "game stats", "fps"),
                  ("cmd", "game view 3d", "ok"), ("sleep", 2), ("shot", "3d"),
                  ("cmd", "game view 2d", "ok"), ("cmd", "game autoplay off", "ok")],
    "imu_level": [("cmd", "imu inject -0.17 0.10 0.98", "injecting"), ("sleep", 1), ("shot", "tilt"),
                  ("cmd", "imu play shake", ""), ("sleep", 2), ("cmd", "imu real", "")],
    "tone_pad": [("tap", 50, 680), ("tap", 300, 680), ("tap", 540, 680),          # piano keys
                 ("tap", 100, 850), ("tap", 270, 850), ("tap", 440, 850), ("tap", 610, 850),   # effects
                 ("tap", 100, 960), ("tap", 270, 960), ("tap", 440, 960), ("tap", 610, 960),
                 ("sleep", 1), ("shot", "effects"), ("tap", 120, 1064), ("sleep", 0.5),        # Silence
                 ("cmd", "audio test 440 600 50", "HEARD")],
    "camera": [("inject", "scene_a.jpg"), ("sleep", 2), ("shot", "inject"), ("real",)],
    "code_scanner": [("inject", "qr_url.jpg"), ("sleep", 4), ("cmd", "scan history", "QR"),
                     ("shot", "qr"), ("real",)],
    "ai_detect": [("inject", "scene_b.jpg"), ("sleep", 4), ("cmd", "detect status", "model"),
                  ("cmd", "detect model face", ""), ("sleep", 3), ("cmd", "detect model person", ""),
                  ("shot", "detect"), ("real",)],
    "motion_alarm": [("inject", "scene_a.jpg"), ("cmd", "motion siren off", ""), ("cmd", "motion arm 1", ""),
                     ("sleep", 5), ("inject", "scene_b.jpg"), ("sleep", 4),
                     ("cmd", "motion status", "events"), ("shot", "alarm"), ("cmd", "motion disarm", ""),
                     ("real",)],
    "photo_reader": [("cmd", "photo status", ""), ("cmd", "photo sample on", ""), ("sleep", 2),
                     ("shot", "sample"), ("cmd", "photo sample off", "")],
    "sound_meter": [("cmd", "audio inject tone 1000 30", ""), ("sleep", 2), ("shot", "tone"),
                    ("cmd", "audio inject wav claps", ""), ("sleep", 3), ("cmd", "audio real", "")],
    "voice_recorder": [("cmd", "audio inject wav chirp", ""), ("tap", 120, 504), ("sleep", 3),   # Record
                       ("tap", 120, 504), ("sleep", 1), ("shot", "recorded"),                 # Stop
                       ("tap", 360, 504), ("sleep", 2),                                       # Play
                       ("tap", 360, 680), ("tap", 600, 504), ("sleep", 1), ("shot", "deleted"),  # select, Delete
                       ("cmd", "audio real", "")],
    "wifi_clock": [("sleep", 2), ("cmd", "tz", "local ")],
    "weather": [("cmd", "weather refresh", ""), ("sleep", 8), ("cmd", "weather", "ok 1"),
                ("tap", 200, 135), ("sleep", 1), ("shot", "places"), ("tap", 200, 135)],  # place list
    "web_remote": [("sleep", 2)],
    "status_board": [("sleep", 15), ("cmd", "board", "All good")],
    "power_monitor": [("cmd", "power inject 7.62 -850", ""), ("sleep", 2), ("shot", "inject"),
                      ("cmd", "power real", "")],
    "grove_io": [("cmd", "grove status", ""), ("cmd", "grove input 1", ""), ("cmd", "grove analog 1650", ""),
                 ("sleep", 1), ("cmd", "grove input real", ""), ("cmd", "grove analog real", "")],
    "sd_files": [("cmd", "sdfiles open /storage", ""), ("sleep", 1), ("cmd", "sdfiles status", "")],
    "sleep_alarm": [("cmd", "sleepalarm status", "")],
    "sys_info": [("sleep", 3), ("cmd", "sysinfo", "chip"),
                 ("drag", 360, 1100, 360, 300), ("sleep", 1), ("tap", 160, 1214),   # scroll, "Run again"
                 ("sleep", 4), ("shot", "bench")],
}

# Demos that use the camera, and texts that mean "something is broken" on screen.
CAMERA_DEMOS = ["camera", "code_scanner", "ai_detect", "motion_alarm", "photo_reader"]
SCREEN_ERRORS = re.compile(r"[Cc]amera did not start|[Cc]amera not found|[Nn]o camera found|"
                           r"did not start \(|[Ff]ailed to start")

BAD = re.compile(r"Guru Meditation|abort\(\) was called|assert failed|Backtrace:|rst:0x|"
                 r"task_wdt|Task watchdog|stack overflow|Failed to allocate|[Nn]ot enough memory|"
                 r"out of memory|alloc(ation)? failed|esp-aes: Failed")


class Run:
    def __init__(self, port, outdir):
        self.outdir = outdir
        self.events = []          # (demo, log line) of suspicious lines
        self.errors = []          # (demo, "E (...)" line)
        self.cur = "-"
        self.link = tab5link.Link(port, log=self.on_log)

    def on_log(self, line):
        if BAD.search(line):
            self.events.append((self.cur, line.strip()[:200]))
        elif re.match(r"^E \(\d+\)", line):
            self.errors.append((self.cur, line.strip()[:200]))

    def cmd(self, text, timeout=40):
        lines, _ = self.link.command(text, timeout=timeout)
        return lines

    def info(self):
        d = {}
        for l in self.cmd("info", 20):
            k, _, v = l.partition(" ")
            d[k] = v
        return d

    def texts(self):
        return [l[5:] for l in self.cmd("texts", 20) if l.startswith("text ")]

    def cam_status(self):
        d = {}
        for l in self.cmd("cam status", 20):
            k, _, v = l.partition(" ")
            d[k] = v
        return d

    def wait(self, s):
        end = time.time() + s
        while time.time() < end:
            self.link.drain(quiet=0.3, limit=max(0.05, min(1.0, end - time.time())))

    def shot(self, name):
        path = os.path.join(self.outdir, name + ".png")
        tab5link.screenshot(self.link, path, 2)
        return path

    def inject(self, jpg):
        import camera  # tools/camera.py
        data = open(os.path.join(TESTDATA, jpg), "rb").read()
        self.link.s.write(f"\n@t5 cam inject {len(data)} upright\n".encode())
        lines, ready = camera.text_lines_until(self.link, "cam", "ready ", timeout=15)
        if not ready:
            raise IOError("cam inject refused: %r" % lines)
        chunk = int(ready.split()[1])
        sent = 0
        while sent < len(data):
            self.link.s.write(data[sent:sent + chunk])
            self.link.s.flush()
            lines, ack = camera.text_lines_until(self.link, "cam", "ack ", timeout=15)
            if not ack:
                raise IOError("cam inject stopped: %r" % lines)
            sent += chunk
        lines, _ = camera.text_lines_until(self.link, "cam", None, timeout=30)
        if not any(l.startswith("ok ") for l in lines):
            raise IOError("cam inject not confirmed: %r" % lines)


def check_screen(r, name, res):
    """Fail on error text on screen (a hard failure, not a warning)."""
    bad = [t for t in r.texts() if SCREEN_ERRORS.search(t)]
    if bad:
        res.setdefault("failures", []).append("error text on screen: " + " | ".join(bad)[:200])


def check_camera(r, name, res):
    """A camera demo is open: the real sensor must be delivering frames."""
    a = r.cam_status()
    r.wait(1.2)
    b = r.cam_status()
    fa = int(a.get("frames", "0") or 0)
    fb = int(b.get("frames", "0") or 0)
    res["cam_frames"] = [fa, fb]
    why = []
    if b.get("running") != "1":
        why.append("camera not running")
    if b.get("injected") not in ("0", None):
        why.append("a test picture is injected (expected the real sensor)")
    if fb <= fa or fb == 0:
        why.append("no new frames (frames %d -> %d)" % (fa, fb))
    if why:
        res.setdefault("failures", []).append("camera: %s; %s, last_error %s" % (
            ", ".join(why), b.get("starts", "?"), b.get("last_error", "?")))


def run_demo(r, name, steps, full, res):
    r.cur = name
    res.setdefault("warnings", [])
    t0 = time.time()
    lines = r.cmd("launch " + name)
    if any(l.startswith("error") for l in lines):
        res["warnings"].append("launch: " + " ".join(lines))
        return
    r.wait(3)
    check_screen(r, name, res)
    if name in CAMERA_DEMOS:
        check_camera(r, name, res)
    heap = []
    i = r.info()
    if i.get("demo") != name:
        res["warnings"].append("after launch the current demo is %r" % i.get("demo"))
    heap.append(i)
    if full:
        res.setdefault("shots", []).append(r.shot("%s-1" % name))
        for st in steps:
            kind = st[0]
            try:
                if kind == "cmd":
                    out = r.cmd(st[1])
                    want = st[2] if len(st) > 2 else ""
                    if any(l.startswith("error") for l in out):
                        res["warnings"].append("%s -> %s" % (st[1], " | ".join(out)[:200]))
                    elif want and not any(want in l for l in out):
                        res["warnings"].append("%s: expected %r, got %s" % (st[1], want, " | ".join(out)[:200]))
                elif kind == "tap":
                    r.cmd("tap %d %d" % (st[1], st[2]))
                    r.wait(0.4)
                elif kind == "drag":
                    r.cmd("drag %d %d %d %d 400" % st[1:5])
                    r.wait(0.6)
                elif kind == "inject":
                    r.inject(st[1])
                elif kind == "real":
                    r.cmd("cam real")
                elif kind == "sleep":
                    r.wait(st[1])
                elif kind == "shot":
                    res["shots"].append(r.shot("%s-%s" % (name, st[1])))
            except (IOError, TimeoutError) as e:
                res["warnings"].append("%s: %s" % (st, e))
        heap.append(r.info())
        res["shots"].append(r.shot("%s-2" % name))
    else:
        r.wait(2)
        heap.append(r.info())
    r.cmd("back")
    r.wait(1)
    after = r.info()
    if after.get("demo") != "-":
        res["warnings"].append("Back did not return to the menu (demo %r)" % after.get("demo"))
    vals = lambda k: [int(h.get(k, "0").split()[0]) for h in heap if h.get(k)]  # noqa: E731
    res["internal_min_kb"] = min(vals("heap_internal") or [0]) // 1024
    res["dma_min_kb"] = min(vals("heap_dma") or [0]) // 1024
    res["internal_after_kb"] = int(after.get("heap_internal", "0")) // 1024
    # lowest internal free since boot: if it dropped during this demo, that is its peak use
    res["low_since_boot_kb"] = int(after.get("heap_internal_min", "0")) // 1024
    res["dma_after_kb"] = int(after.get("heap_dma", "0")) // 1024
    res["seconds"] = round(time.time() - t0, 1)
    res["uptime_ms"] = int(after.get("uptime_ms", "0"))


def camera_order(names):
    """Open order in which every ordered pair (a, b) of camera demos, a == b
    included, follows each other once: an Euler circuit (Hierholzer)."""
    if not names:
        return []
    edges = {a: [b for b in reversed(names)] for a in names}
    stack, out = [names[0]], []
    while stack:
        v = stack[-1]
        if edges[v]:
            stack.append(edges[v].pop())
        else:
            out.append(stack.pop())
    return out[::-1]


def camera_cycle(r, names):
    """Re-open the camera demos in every order with the real sensor."""
    cams = [n for n in CAMERA_DEMOS if n in names]
    order = camera_order(cams)
    results = []
    if not order:
        return results
    r.cur = "camera-cycle"
    r.cmd("cam real")
    before = r.info()
    print("\nCamera re-open check: %d openings, %d transitions, real sensor" % (len(order), len(order) - 1))
    prev = None
    for i, n in enumerate(order):
        r.cur = n
        res = {"demo": n, "after": prev}
        lines = r.cmd("launch " + n)
        if any(l.startswith("error") for l in lines):
            res.setdefault("failures", []).append("launch: " + " ".join(lines))
        else:
            r.wait(2.5)
            check_screen(r, n, res)
            check_camera(r, n, res)
        r.cmd("back")
        r.wait(1)
        fails = res.get("failures", [])
        print("%s %2d %-13s -> %-13s frames %s" % ("ok  " if not fails else "FAIL", i + 1, prev or "(menu)", n,
                                                   res.get("cam_frames", "-")))
        for f in fails:
            print("       - " + f)
        results.append(res)
        prev = n
    after = r.info()
    print("Menu internal free before/after the check: %s / %s KB" % (
        int(before.get("heap_internal", "0")) // 1024, int(after.get("heap_internal", "0")) // 1024))
    return results


# Network round trips: median and worst reply time (ms) and lost replies (of 20)
# above which the check fails. Wi-Fi power save on the bench: median 4300 ms.
RTT_MEDIAN_MS = 300
RTT_MAX_MS = 2000
RTT_LOST = 1


def rtt_verdict(what, times, lost, res, unreachable_is_warning):
    """times: ms of the good replies. Adds a failure / warning to res, returns a summary."""
    n = len(times) + lost
    if not times:
        msg = "%s: no reply at all (%d tries)" % (what, n)
        res.setdefault("warnings" if unreachable_is_warning else "failures", []).append(msg)
        return msg
    med = statistics.median(times)
    summary = "%s: %d of %d ok, min %d / median %d / max %d ms" % (what, len(times), n, min(times), med, max(times))
    if med > RTT_MEDIAN_MS or max(times) > RTT_MAX_MS or lost > RTT_LOST:
        res.setdefault("failures", []).append(
            summary + " (limits: median %d, max %d ms, %d lost). Slow or lost replies: is Wi-Fi power save on? "
            "`tools/tab5.py wifi ps status`" % (RTT_MEDIAN_MS, RTT_MAX_MS, RTT_LOST))
    return summary


class _Quiet(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        body = b"ok\n"
        self.send_response(200)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


def local_ip_towards(ip):
    """The address of this PC on the network that leads to `ip` (no packet is sent)."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect((ip, 9))
        return s.getsockname()[0]
    finally:
        s.close()


def network_check(r, names, rtt_url=None, count=20):
    """Round trips both ways + Status Board x3 -> Web Remote web server."""
    res = {"demo": "network", "warnings": [], "lines": []}
    r.cur = "network"
    st = {}
    for l in r.cmd("wifi status", 20):
        k, _, v = l.partition(" ")
        st[k] = v.strip()
    ps = " ".join(r.cmd("wifi ps status", 20))
    res["wifi"] = st
    res["power_save"] = ps
    print("\nNetwork check: Wi-Fi %s, IP %s, %s" % (st.get("state", "?"), st.get("ip", "-") or "-", ps[:80]))
    if st.get("state") != "connected" or not st.get("ip"):
        res["warnings"].append("Wi-Fi not connected (save a network: tools/tab5.py wifi set ...): network check skipped")
        return res
    tab_ip = st["ip"]

    # 1. Tab5 -> PC: tiny web server here, the Tab5 fetches from it
    srv = None
    try:
        if not rtt_url:
            srv = http.server.ThreadingHTTPServer(("0.0.0.0", 0), _Quiet)
            threading.Thread(target=srv.serve_forever, daemon=True).start()
            rtt_url = "http://%s:%d/rtt" % (local_ip_towards(tab_ip), srv.server_address[1])
        out = r.cmd("wifi rtt %s %d 500" % (rtt_url, count), timeout=count * 4 + 30)
    finally:
        if srv:
            srv.shutdown()
            srv.server_close()
    summ = [l for l in out if l.startswith("rtt ok")]
    m = re.match(r"rtt ok (\d+) lost (\d+)", summ[0]) if summ else None
    if not m:
        res["warnings"].append("wifi rtt: unexpected answer %s" % " | ".join(out)[:200])
    else:
        times = []
        for l in out:
            if l.startswith("rtt_ms"):
                times += [int(t) for t in l.split()[1:] if not t.startswith("x")]
        line = rtt_verdict("Tab5 -> PC (%s)" % rtt_url, times, int(m.group(2)), res, unreachable_is_warning=True)
        if not times:
            line += " - this PC's firewall may block it (allow Python on private networks), or use --rtt-url"
            res["warnings"][-1] = line
        res["lines"].append(line)

    # 2. Status Board x3, then Web Remote must get port 80; PC -> Tab5 round trips
    if "status_board" in names and "web_remote" in names:
        for i in range(3):
            r.cur = "status_board"
            r.cmd("launch status_board")
            r.wait(12)
            r.cmd("back")
            r.wait(1)
        r.cur = "web_remote"
        r.cmd("launch web_remote")
        r.wait(4)
        bad = [t for t in r.texts() if re.search(r"failed to start|[Ee]rror", t)]
        if bad:
            res.setdefault("failures", []).append("Web Remote after Status Board x3: " + " | ".join(bad)[:200])
        url = "http://%s/api/state" % tab_ip
        times, lost = [], 0
        for i in range(count):
            t0 = time.time()
            try:
                with urllib.request.urlopen(url, timeout=3) as f:
                    f.read()
                    ok = f.status == 200
            except OSError:
                ok = False
            if ok:
                times.append(int((time.time() - t0) * 1000))
            else:
                lost += 1
            r.wait(0.5)
        res["lines"].append(rtt_verdict("PC -> Tab5 (%s, Web Remote after Status Board x3)" % url, times, lost,
                                        res, unreachable_is_warning=False))
        r.cmd("back")
        r.wait(1)
    else:
        res["warnings"].append("status_board / web_remote not in the firmware: web server hand-over not checked")
    for l in res["lines"]:
        print("  " + l)
    mark = "FAIL" if res.get("failures") else "ok  " if not res["warnings"] else "WARN"
    print("%s network" % mark)
    for w in res.get("failures", []) + res["warnings"]:
        print("       - " + w)
    return res


def battery_check(r):
    """Battery indicator and warnings, driven by injected values (at the menu)."""
    res = {"failures": [], "warnings": []}
    r.cur = "battery"

    def status():
        d = {}
        for l in r.cmd("battery status", 20):
            w = l.split()
            for i in range(0, len(w) - 1):
                if w[i] in ("present", "volts", "ma", "charging", "percent", "state", "indicator", "warning"):
                    d.setdefault(w[i], w[i + 1])
        return d

    def expect(what, d, **want):
        bad = ["%s %s (want %s)" % (k, d.get(k), v) for k, v in want.items() if d.get(k) != v]
        if bad:
            res["failures"].append("%s: %s" % (what, ", ".join(bad)))

    def screen_has(what, text, present=True):
        t = " | ".join(r.texts())
        if (text in t) != present:
            res["failures"].append("%s: %r %s on screen" % (what, text, "not" if present else "still"))

    try:
        if r.info().get("demo") not in (None, "-"):
            r.cmd("back")
            r.wait(1)
        r.cmd("battery real")
        r.wait(2)
        d = status()
        if d.get("present") == "yes":
            res["warnings"].append("a real battery is fitted: 'no battery -> no indicator' not checked")
        else:
            expect("no battery", d, indicator="hidden", warning="none", state="none")
        r.cmd("battery inject 7.9 -500")
        r.wait(2)
        expect("7.9 V -500 mA", status(), present="yes", state="ok", indicator="shown", warning="none",
               charging="no")
        r.cmd("battery inject 6.7 -700")
        r.wait(7)                                  # the state needs ~5 s of the new level
        expect("6.7 V", status(), state="low", warning="low_message")
        screen_has("6.7 V", "Battery low")
        res["shots"] = [r.shot("battery-low")]
        r.cmd("battery inject 6.3 -700")
        r.wait(7)
        expect("6.3 V", status(), state="critical", warning="critical_banner")
        screen_has("6.3 V", "Battery critical")
        res["shots"].append(r.shot("battery-critical"))
        r.cmd("battery inject 7.5 800")
        r.wait(2)
        expect("7.5 V +800 mA", status(), charging="yes", state="ok", warning="none")
        screen_has("charging", "Battery critical", present=False)
        screen_has("charging", "Battery low", present=False)
    finally:
        r.cmd("battery real")
        if "power " in " ".join(r.cmd("help")):
            r.cmd("power real")
    mark = "FAIL" if res["failures"] else "ok  " if not res["warnings"] else "WARN"
    print("%s battery check (injected: none, 7.9 V, 6.7 V low, 6.3 V critical, 7.5 V charging)" % mark)
    for w in res["failures"] + res["warnings"]:
        print("       - " + w)
    return res


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-p", "--port")
    ap.add_argument("--passes", type=int, default=1, help="rounds (default 1); round 2+ only open/close")
    ap.add_argument("--full", action="store_true", help="drive every demo in every round, not just the first")
    ap.add_argument("--only", help="comma-separated demo names")
    ap.add_argument("--out", default="selftest-out", help="folder for screenshots (default selftest-out/)")
    ap.add_argument("--json", help="also write the report as JSON to this file")
    ap.add_argument("--no-camera-cycle", action="store_true", help="skip the camera re-open check")
    ap.add_argument("--camera-cycle-only", action="store_true", help="only the camera re-open check")
    ap.add_argument("--no-network", action="store_true", help="skip the network check")
    ap.add_argument("--network-only", action="store_true", help="only the network check")
    ap.add_argument("--no-battery", action="store_true", help="skip the battery check")
    ap.add_argument("--battery-only", action="store_true", help="only the battery check")
    ap.add_argument("--rtt-url", help="plain-HTTP URL the Tab5 fetches for the round-trip test "
                                      "(default: a tiny server this script starts on this PC)")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    r = Run(a.port, a.out)
    start = r.info()
    names = [l.split("\t")[0] for l in r.cmd("demos")]
    if a.only:
        want = a.only.split(",")
        names = [n for n in names if n in want]
    if start.get("demo") not in (None, "-"):
        r.cmd("back")
        r.wait(1)
    wifi = " ".join(r.cmd("wifi status")) if "wifi" in " ".join(r.cmd("help")) else ""
    print("Tab5: %s, %d demos, uptime %s ms, Wi-Fi: %s" % (start.get("board_version", "?"), len(names),
                                                          start.get("uptime_ms"), wifi[:60] or "-"))
    report = {"start": start, "passes": []}
    hung = False
    last_up = int(start.get("uptime_ms", "0"))
    only = a.camera_cycle_only or a.network_only or a.battery_only
    for p in range(0 if only else a.passes):
        results = {}
        for n in names:
            res = results[n] = {}
            try:
                run_demo(r, n, ACTIONS.get(n, [("sleep", 2)]), p == 0 or a.full, res)
            except TimeoutError as e:
                res.setdefault("warnings", []).append("NO ANSWER (hang?): %s" % e)
                hung = True
                r.wait(5)
            up = res.get("uptime_ms", last_up)
            if up and up < last_up:
                res.setdefault("warnings", []).append("THE BOARD RESTARTED (uptime went back)")
                hung = True
            last_up = up or last_up
            mark = "FAIL" if res.get("failures") else "ok  " if not res.get("warnings") else "WARN"
            print("%s pass %d %-15s internal %4s KB  dma %4s KB  (sampled)  low since boot %4s KB  "
                  "after back: %4s / %4s KB  %5ss" % (
                      mark, p + 1, n, res.get("internal_min_kb", "?"), res.get("dma_min_kb", "?"),
                      res.get("low_since_boot_kb", "?"), res.get("internal_after_kb", "?"),
                      res.get("dma_after_kb", "?"), res.get("seconds", "?")))
            for w in res.get("failures", []) + res.get("warnings", []):
                print("       - " + w)
        report["passes"].append(results)
    if not a.no_battery and (a.battery_only or not only):
        try:
            report["battery"] = battery_check(r)
        except TimeoutError as e:
            report["battery"] = {"failures": ["NO ANSWER (hang?): %s" % e]}
            hung = True
    if not a.no_network and not a.camera_cycle_only and not a.battery_only:
        try:
            report["network"] = network_check(r, names, a.rtt_url)
        except TimeoutError as e:
            report["network"] = {"failures": ["NO ANSWER (hang?): %s" % e]}
            hung = True
    if not a.no_camera_cycle and not a.network_only and not a.battery_only:
        report["camera_cycle"] = camera_cycle(r, names)
    end = r.info()
    report["end"] = end
    report["log_problems"] = r.events
    report["log_errors"] = r.errors
    print("\nEnd: internal free %s, dma free %s, psram free %s, internal min since boot %s" % (
        end.get("heap_internal"), end.get("heap_dma"), end.get("heap_psram"), end.get("heap_internal_min")))
    if r.events:
        print("\nLog lines that look like trouble:")
        for d, l in r.events:
            print("  [%s] %s" % (d, l))
    errs = {}
    for d, l in r.errors:
        k = re.sub(r"^E \(\d+\) ", "", l)
        errs.setdefault((d, k), 0)
        errs[(d, k)] += 1
    if errs:
        print("\nE (error) log lines, by demo (some are harmless, see CLAUDE.md):")
        for (d, k), c in sorted(errs.items()):
            print("  [%s] %dx %s" % (d, c, k))
    print("\nScreenshots: %s/ (look at them)" % a.out)
    if a.json:
        with open(a.json, "w") as f:
            json.dump(report, f, indent=1)
    warn = any(res.get("warnings") for ps in report["passes"] for res in ps.values())
    warn = warn or bool(report.get("network", {}).get("warnings"))
    warn = warn or bool(report.get("battery", {}).get("warnings"))
    failed = [res for ps in report["passes"] for res in ps.values() if res.get("failures")]
    failed += [res for res in report.get("camera_cycle", []) if res.get("failures")]
    if report.get("network", {}).get("failures"):
        failed.append(report["network"])
    if report.get("battery", {}).get("failures"):
        failed.append(report["battery"])
    if failed:
        print("\nFAILED: %d demo opening(s) showed an error, got no camera frames or failed the network or battery check (see FAIL above)" % len(failed))
    sys.exit(1 if (hung or r.events or failed) else 2 if warn else 0)


if __name__ == "__main__":
    main()
