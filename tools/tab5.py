#!/usr/bin/env python3
"""Send a remote-control command to the Tab5 and print the answer.

    python tools/tab5.py help        # what the firmware understands
    python tools/tab5.py info        # uptime, current demo, free memory
    python tools/tab5.py demos       # demo names
    python tools/tab5.py launch wifi_clock
    python tools/tab5.py back
    python tools/tab5.py texts       # text labels on screen now (spot error messages)
    python tools/tab5.py wifi status
    python tools/tab5.py wifi set "My network" "my password"   # saved on the Tab5
    python tools/tab5.py wifi ps status          # Wi-Fi power save: on | off | max | default
    python tools/tab5.py wifi rtt http://192.168.1.10:8000/ 20   # 20 HTTP fetches, times in ms
    python tools/tab5.py battery     # battery: present, volts, mA, charging, %, state, warning shown
    python tools/tab5.py battery inject 6.7 -700   # pretend a low battery (no battery needed); +mA = charging
    python tools/tab5.py battery real              # back to the real reading

Uptime in "info" tells you whether the app restarted.
"""
import argparse
import sys
import tab5link


def quote(word):
    return word if word and all(c.isalnum() or c in "_-./:" for c in word) else '"' + word.replace('\\', '\\\\').replace('"', '\\"') + '"'


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-p", "--port", help="serial port (default: $TAB5_PORT or auto-detect)")
    ap.add_argument("--timeout", type=float, help="seconds to wait for the answer (default 30, wifi rtt 150)")
    ap.add_argument("--log", action="store_true", help="also print device log lines seen meanwhile")
    ap.add_argument("command", nargs="+")
    a = ap.parse_args()
    log = (lambda l: print("log:", l, file=sys.stderr)) if a.log else None
    with tab5link.Link(a.port, log=log) as link:
        timeout = a.timeout or (150 if a.command[:2] == ["wifi", "rtt"] else 30)
        lines, _ = link.command(" ".join(quote(w) for w in a.command), timeout=timeout)
    for l in lines:
        print(l)
    if any(l.startswith("error") for l in lines):
        sys.exit(1)


if __name__ == "__main__":
    main()
