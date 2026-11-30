#!/usr/bin/env python3
"""Save what the Tab5 screen shows right now as a PNG.

    python tools/screenshot.py                    # -> screenshot.png, full 720x1280
    python tools/screenshot.py -o menu.png --scale 2   # 360x640, faster

The running firmware (any project in this repo) copies its frame buffer and
sends it over the USB cable; the app pauses for a few milliseconds only and is
not restarted. Log lines on the same port are ignored (or shown with --log).
"""
import argparse
import sys
import tab5link


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-p", "--port", help="serial port (default: $TAB5_PORT or auto-detect)")
    ap.add_argument("-o", "--output", default="screenshot.png", help="PNG file to write")
    ap.add_argument("-s", "--scale", type=int, default=1, choices=range(1, 9), metavar="N",
                    help="shrink by N on the device (2 = 360x640); default 1")
    ap.add_argument("--log", action="store_true", help="print device log lines seen meanwhile")
    a = ap.parse_args()
    log = (lambda l: print("log:", l, file=sys.stderr)) if a.log else None
    with tab5link.Link(a.port, log=log) as link:
        info = tab5link.screenshot(link, a.output, a.scale)
    print(f"{a.output}: {info['width']}x{info['height']}, {info['bytes']} bytes over USB, "
          f"app paused {info['paused_ms']} ms, took {info['seconds']:.1f} s")


if __name__ == "__main__":
    main()
