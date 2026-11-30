#!/usr/bin/env python3
"""See what the Tab5 camera sees, and feed it test pictures, over the USB cable.

    python tools/camera.py status                  # on?, size, frames/s, brightness, test picture?
    python tools/camera.py grab                    # -> camera.jpg (upright, as the screen shows it)
    python tools/camera.py grab -o now.jpg --raw   # sensor orientation, no turning
    python tools/camera.py inject photo.jpg        # show this picture INSTEAD of the camera
    python tools/camera.py inject photo.jpg --raw  # picture is already in sensor orientation
    python tools/camera.py real                    # back to the real camera
    python tools/camera.py orient                  # how the preview turns the picture
    python tools/camera.py orient 270 1 0 --save   # rotation (CCW), mirror left-right, mirror up-down
    python tools/camera.py orient reset            # back to the build's default
    python tools/camera.py start | stop            # keep the camera on without a demo (tests)
    python tools/camera.py stats [reset]           # colour check: centre R G B, white balance, colour matrix
    python tools/camera.py ccm [off | fit [PCT]]   # colour matrix fitting (P4 < v3.0) off / on, for comparisons
    python tools/camera.py light 255 255 255 [PCT] # whole screen one colour (a light for tests) | light off
    python tools/camera.py awb [own | ipa]         # white balance: ours (default on P4 < v3) or Espressif's
    python tools/camera.py matrix [own | ipa]      # colour matrix: ours (moderate) or Espressif's
    python tools/camera.py wb                      # one line: gains, source, centre R G B (for polling)

Injection: the picture replaces the sensor's frames for EVERY camera user (the
preview, motion detection, barcode reading, ...) until `real` (or a reboot).
It can be sent before a camera demo is opened. The Tab5's hardware decoder needs
a baseline JPEG (not "progressive"); any size works (it is scaled to the camera
size). With Pillow installed (pip install pillow), PNG and other formats are
converted automatically.

`grab` works in any firmware that includes common/tab5_camera; if no demo is
using the camera it is switched on for ~2 s (auto exposure) and off again.
Needs only pyserial (part of ESP-IDF's Python).
"""
import argparse
import io
import os
import sys
import time
import zlib
import tab5link


def text_lines_until(link, name, want_prefix=None, timeout=10.0):
    """Read protocol lines without sending anything; stop at a "<want_prefix>..." line
    (returned as matched) or at the end of command `name` (matched = None)."""
    lines = []
    deadline = time.time() + timeout
    while True:
        i = link.buf.find(b"@t5:")
        if i < 0:
            if len(link.buf) > 3:
                link._feed_log(bytes(link.buf[:-3]))
                del link.buf[:-3]
            link._fill(deadline)
            continue
        if i > 0:
            link._feed_log(bytes(link.buf[:i]))
            del link.buf[:i]
        nl = link.buf.find(b"\n")
        if nl < 0:
            link._fill(deadline)
            continue
        header = link.buf[:nl].decode("utf-8", "replace").rstrip("\r")
        del link.buf[:nl + 1]
        if header.startswith("@t5:| "):
            text = header[6:]
            if want_prefix and text.startswith(want_prefix):
                return lines, text
            lines.append(text)
        elif header.startswith("@t5:end ") and header[8:].strip() == name:
            return lines, None
        deadline = time.time() + timeout


def load_jpeg(path):
    with open(path, "rb") as f:
        data = f.read()
    is_jpeg = data[:2] == b"\xff\xd8"
    progressive = is_jpeg and b"\xff\xc2" in data[:65536]
    if is_jpeg and not progressive:
        return data
    try:
        from PIL import Image
    except ImportError:
        sys.exit(f"{path}: the Tab5 needs a baseline JPEG; install Pillow (pip install pillow) "
                 "to convert other files automatically")
    im = Image.open(io.BytesIO(data)).convert("RGB")
    out = io.BytesIO()
    im.save(out, "JPEG", quality=90, progressive=False, subsampling=2)
    print(f"{path}: converted to baseline JPEG ({im.width}x{im.height})")
    return out.getvalue()


def cmd_inject(link, a):
    data = load_jpeg(a.file)
    mode = "raw" if a.raw else "upright"
    t0 = time.time()
    link.s.write(f"\n@t5 cam inject {len(data)} {mode}\n".encode())
    link.s.flush()
    lines, ready = text_lines_until(link, "cam", "ready ", timeout=15)
    if not ready:
        tab5link.check_errors(lines)
        sys.exit("the Tab5 did not accept the picture: %r (firmware without tab5_camera?)" % lines)
    chunk = int(ready.split()[1])
    sent = 0
    while sent < len(data):
        block = data[sent:sent + chunk]
        link.s.write(block)
        link.s.flush()
        lines, ack = text_lines_until(link, "cam", "ack ", timeout=15)
        if not ack:
            tab5link.check_errors(lines)
            sys.exit("transfer stopped: %r" % lines)
        sent += len(block)
    lines, _ = text_lines_until(link, "cam", None, timeout=30)
    tab5link.check_errors(lines)
    ok = next((l for l in lines if l.startswith("ok ")), None)
    if not ok or int(ok.split()[2], 16) != zlib.crc32(data) & 0xFFFFFFFF:
        sys.exit("no confirmation from the Tab5: %r" % lines)
    print(f"injected {a.file} ({len(data)} bytes, {mode}) in {time.time() - t0:.1f} s; "
          "`camera.py real` switches back")


def cmd_grab(link, a):
    t0 = time.time()
    cmd = "cam grab " + ("raw" if a.raw else "upright") + f" {a.quality}"
    lines, data = link.command(cmd, timeout=30)
    tab5link.check_errors(lines)
    info = next((l.split() for l in lines if l.startswith("jpeg ")), None)
    if not info:
        sys.exit("unexpected answer: %r" % lines)
    w, h, n, crc = int(info[1]), int(info[2]), int(info[3]), int(info[4], 16)
    if len(data) != n or zlib.crc32(data) & 0xFFFFFFFF != crc:
        sys.exit(f"transfer incomplete or damaged ({len(data)} of {n} bytes); try again")
    out = a.output
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    with open(out, "wb") as f:
        f.write(data)
    injected = "injected" in info and info[info.index("injected") + 1] == "1"
    print(f"{out}: {w}x{h}, {n} bytes, {time.time() - t0:.1f} s"
          + (" (TEST PICTURE, not the sensor)" if injected else ""))


def simple(sub):
    def run(link, a):
        words = [sub] + list(getattr(a, "args", []) or [])
        if getattr(a, "save", False):
            words.append("save")
        lines, _ = link.command("cam " + " ".join(words), timeout=30)
        for l in lines:
            print(l)
        tab5link.check_errors(lines)
    return run


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-p", "--port", help="serial port (default: $TAB5_PORT or auto-detect)")
    ap.add_argument("--log", action="store_true", help="print device log lines seen meanwhile")
    sp = ap.add_subparsers(dest="cmd", required=True)
    sp.add_parser("status", help="camera state").set_defaults(fn=simple("status"))
    p = sp.add_parser("grab", help="save the current camera frame as JPEG")
    p.add_argument("-o", "--output", default="camera.jpg")
    p.add_argument("-q", "--quality", type=int, default=85)
    p.add_argument("--raw", action="store_true", help="sensor orientation (not turned like the screen)")
    p.set_defaults(fn=cmd_grab)
    p = sp.add_parser("inject", help="use a picture instead of the camera")
    p.add_argument("file")
    p.add_argument("--raw", action="store_true", help="the picture is in sensor orientation (e.g. from grab --raw)")
    p.set_defaults(fn=cmd_inject)
    sp.add_parser("real", help="back to the real camera").set_defaults(fn=simple("real"))
    p = sp.add_parser("orient", help="show/set preview orientation: ROT MX MY, or reset")
    p.add_argument("args", nargs="*")
    p.add_argument("--save", action="store_true", help="remember on the Tab5 (NVS)")
    p.set_defaults(fn=simple("orient"))
    p = sp.add_parser("start", help="switch the camera on from the PC (MODE 0=1280x720 1=1600x1200 2=1600x900)")
    p.add_argument("args", nargs="*")
    p.set_defaults(fn=simple("start"))
    sp.add_parser("stop", help="undo `start`").set_defaults(fn=simple("stop"))
    p = sp.add_parser("stats", help="colour check: mean R G B of the frame centre, white-balance gains, colour matrix")
    p.add_argument("args", nargs="*")
    p.set_defaults(fn=simple("stats"))
    p = sp.add_parser("ccm", help="colour matrix fitting: off (driver default) | fit [MIN_BRIGHTNESS_PCT]")
    p.add_argument("args", nargs="*")
    p.set_defaults(fn=simple("ccm"))
    p = sp.add_parser("awb", help="white balance: own (default on P4 < v3) | ipa (Espressif's)")
    p.add_argument("args", nargs="*")
    p.set_defaults(fn=simple("awb"))
    p = sp.add_parser("matrix", help="colour matrix: own (moderate, default on P4 < v3) | ipa (Espressif's)")
    p.add_argument("args", nargs="*")
    p.set_defaults(fn=simple("matrix"))
    sp.add_parser("wb", help="one line: white-balance gains, source, centre R G B").set_defaults(fn=simple("wb"))
    p = sp.add_parser("light", help="whole screen one colour: R G B [BACKLIGHT_PCT] | off")
    p.add_argument("args", nargs="*")
    p.set_defaults(fn=simple("light"))
    a = ap.parse_args()
    log = (lambda l: print("log:", l, file=sys.stderr)) if a.log else None
    with tab5link.Link(a.port, log=log) as link:
        a.fn(link, a)


if __name__ == "__main__":
    main()
