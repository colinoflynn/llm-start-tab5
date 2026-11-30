#!/usr/bin/env python3
"""Store your Claude API key on the Tab5 (over the USB cable), for Photo Reader.

    python demos/photo_reader/set_key.py            # asks for the key (typing is hidden)
    python demos/photo_reader/set_key.py --env      # takes it from $ANTHROPIC_API_KEY
    python demos/photo_reader/set_key.py --clear    # removes it from the Tab5

The key is kept on the Tab5 only (its settings memory, NVS). It is not written
into this repository, not printed, and not shown on the Tab5's screen. Anyone
who has the Tab5 in hand could still read it out with the right tools: use a key
you can revoke (platform.claude.com -> API keys) and set a spending limit there.
The app does not need to be restarted.
"""
import argparse
import getpass
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools"))
import tab5link  # noqa: E402


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-p", "--port", help="serial port (default: $TAB5_PORT or auto-detect)")
    g = ap.add_mutually_exclusive_group()
    g.add_argument("--env", action="store_true", help="read the key from the ANTHROPIC_API_KEY variable")
    g.add_argument("--clear", action="store_true", help="remove the key from the Tab5")
    a = ap.parse_args()

    if a.clear:
        key = "clear"
    elif a.env:
        key = os.environ.get("ANTHROPIC_API_KEY", "").strip()
        if not key:
            sys.exit("ANTHROPIC_API_KEY is not set in this terminal.")
    else:
        key = getpass.getpass("Claude API key (typing is hidden, paste and press Enter): ").strip()
    if not key:
        sys.exit("No key given, nothing changed.")
    if any(c.isspace() or c in "\"\\" for c in key) or len(key) > 190:
        sys.exit("That does not look like an API key (spaces, quotes or too long). Nothing changed.")

    with tab5link.Link(a.port) as link:
        lines, _ = link.command('photo key "%s"' % key, timeout=10)
        key = None
        status, _ = link.command("photo status", timeout=10)
    for l in lines + status:
        if l.startswith(("api_key", "backend", "model", "error")):
            print(l)
    if any(l.startswith("error") for l in lines):
        sys.exit("The Tab5 did not accept it: is firmware with Photo Reader running on it?")


if __name__ == "__main__":
    main()
