#!/usr/bin/env python3
"""Print (and optionally save) the Tab5 log for a while, then exit.

`idf.py monitor` runs until you press Ctrl+]; this one stops by itself, which
is what scripts and AI agents need.

    python tools/monitor.py --seconds 10                 # whatever the app logs now
    python tools/monitor.py --reset --seconds 15         # reboot first: full boot log
    python tools/monitor.py --reset --until "tab5_app: ready" --seconds 30
    python tools/monitor.py --seconds 60 -o log.txt

Exit code 0, or 2 if --until was given and the text never appeared, 3 if the
log shows a crash ("Guru Meditation", "abort()", "Backtrace:").
"""
import argparse
import re
import sys
import time
import tab5link

CRASH = re.compile(r"Guru Meditation|abort\(\) was called|Backtrace:|assert failed|Stack protection fault")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-p", "--port", help="serial port (default: $TAB5_PORT or auto-detect)")
    ap.add_argument("-t", "--seconds", type=float, default=10, help="how long to listen (default 10)")
    ap.add_argument("--until", help="stop early when a line matches this regular expression")
    ap.add_argument("--reset", action="store_true", help="reboot the Tab5 first to see the boot log")
    ap.add_argument("-o", "--output", help="also write the log to this file")
    a = ap.parse_args()

    out = open(a.output, "w", encoding="utf-8") if a.output else None
    until = re.compile(a.until) if a.until else None
    state = {"found": False, "crash": False}

    def log(line):
        print(line, flush=True)
        if out:
            out.write(line + "\n")
        if until and until.search(line):
            state["found"] = True
        if CRASH.search(line):
            state["crash"] = True

    port = tab5link.find_port(a.port)
    s = tab5link.open_port(port)
    if a.reset:
        s.reset_input_buffer()
        tab5link.reset_chip(s)
    partial = bytearray()
    end = time.time() + a.seconds
    try:
        while time.time() < end and not state["found"]:
            try:
                data = s.read(4096)
            except Exception:
                # the USB device disappears for a moment while the chip reboots
                s.close()
                time.sleep(0.3)
                for _ in range(50):
                    try:
                        s = tab5link.open_port(port)
                        break
                    except Exception:
                        time.sleep(0.1)
                continue
            partial += data
            while b"\n" in partial:
                line, _, rest = partial.partition(b"\n")
                partial = bytearray(rest)
                log(line.decode("utf-8", "replace").rstrip("\r"))
    finally:
        if partial:
            log(partial.decode("utf-8", "replace"))
        s.close()
        if out:
            out.close()
    if state["crash"]:
        sys.exit(3)
    if until and not state["found"]:
        sys.exit(2)


if __name__ == "__main__":
    main()
