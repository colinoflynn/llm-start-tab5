#!/usr/bin/env python3
"""Tap and drag on the Tab5 screen from the computer (no finger needed).

Coordinates are screen pixels: x 0..719 (left to right), y 0..1279 (top to
bottom), portrait, same as in screenshots taken with --scale 1.

    python tools/touch.py tap 360 640
    python tools/touch.py tap 360 640 --hold 800          # long press
    python tools/touch.py drag 360 1000 360 300 --ms 300  # swipe up (scrolls)
    python tools/touch.py back                            # leave the demo (Back button)
    python tools/touch.py launch hello_touch              # open a demo by name

Several steps in one go (each waits until done), with "wait MS" between:
    python tools/touch.py tap 100 200 wait 500 tap 300 400 drag 10 10 600 10

The injected finger replaces the real touch panel while it is down.
"""
import argparse
import sys
import time
import tab5link


def parse_steps(words):
    steps, i = [], 0
    arity = {"tap": 2, "drag": 4, "wait": 1, "back": 0, "launch": 1}
    while i < len(words):
        w = words[i]
        if w not in arity:
            sys.exit(f"unknown step '{w}' (use tap, drag, wait, back, launch)")
        args = words[i + 1:i + 1 + arity[w]]
        if len(args) < arity[w]:
            sys.exit(f"'{w}' needs {arity[w]} values")
        i += 1 + arity[w]
        opts = {}
        while i < len(words) and words[i] in ("--hold", "--ms"):
            opts[words[i]] = words[i + 1]
            i += 2
        steps.append((w, args, opts))
    return steps


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-p", "--port", help="serial port (default: $TAB5_PORT or auto-detect)")
    ap.add_argument("steps", nargs=argparse.REMAINDER, help="tap X Y | drag X1 Y1 X2 Y2 | wait MS | back | launch NAME")
    a = ap.parse_args()
    steps = parse_steps(a.steps)
    if not steps:
        ap.print_help()
        return
    with tab5link.Link(a.port) as link:
        for w, args, opts in steps:
            if w == "wait":
                time.sleep(int(args[0]) / 1000)
                continue
            if w == "tap":
                cmd = f"tap {args[0]} {args[1]} {opts.get('--hold', 120)}"
            elif w == "drag":
                cmd = "drag " + " ".join(args) + f" {opts.get('--ms', 400)}"
            else:
                cmd = " ".join([w] + args)
            lines, _ = link.command(cmd, timeout=30)
            tab5link.check_errors(lines)
            print(" ".join(lines))


if __name__ == "__main__":
    main()
