#!/usr/bin/env python3
"""Copy files between the PC and the Tab5 over the USB cable.

No need to take the microSD card out. Paths on the Tab5 start with /sdcard
(the microSD card) or /storage (3.9 MB of internal flash that is always there).

    python tools/files.py info                         # what storage there is, free space
    python tools/files.py ls /sdcard                   # list a folder
    python tools/files.py ls /storage/camera
    python tools/files.py get /sdcard/photo.jpg        # -> ./photo.jpg
    python tools/files.py get /sdcard/photo.jpg -o pics/one.jpg
    python tools/files.py put notes.txt /storage/notes.txt
    python tools/files.py put notes.txt /sdcard/       # keeps the name: /sdcard/notes.txt
    python tools/files.py rm /storage/notes.txt
    python tools/files.py mkdir /sdcard/sounds

Needs firmware that includes common/tab5_storage (the tour does). The app is
not restarted. Speed is roughly 100-500 KB/s; meant for photos, logs, small
sound files and settings, not for gigabytes.
"""
import argparse
import os
import sys
import time
import zlib
import datetime
import tab5link


def quote(word):
    return '"' + word.replace('\\', '\\\\').replace('"', '\\"') + '"'


def text_lines_until(link, name, want_prefix=None, timeout=10.0):
    """Read protocol lines (like Link.command does) without sending anything.

    Returns (lines, matched): stops early when a "@t5:| <want_prefix>..." line
    arrives (matched = that line) or at "@t5:end <name>" (matched = None).
    """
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
            if text.startswith("error"):
                # the end line follows; collect it so the link stays in sync
                continue
        elif header.startswith("@t5:end ") and header[8:].strip() == name:
            return lines, None
        deadline = time.time() + timeout


def fail_on_error(lines):
    for l in lines:
        if l.startswith("error"):
            sys.exit("Tab5 says: " + l)


def human(n):
    for unit in ("B", "KB", "MB", "GB"):
        if n < 1024 or unit == "GB":
            return f"{n:.0f} {unit}" if unit == "B" else f"{n:.1f} {unit}"
        n /= 1024


def cmd_info(link, a):
    lines, _ = link.command("fs info", timeout=15)
    for l in lines:
        print(l)
    fail_on_error(lines)


def cmd_ls(link, a):
    lines, _ = link.command("fs ls " + quote(a.path), timeout=15)
    fail_on_error(lines)
    for l in lines:
        parts = l.split("\t")
        if len(parts) == 4:
            kind, size, mtime, name = parts
            when = datetime.datetime.fromtimestamp(int(mtime)).strftime("%Y-%m-%d %H:%M") if int(mtime) > 0 else ""
            if kind == "d":
                print(f"{'<folder>':>10}  {when:16}  {name}/")
            else:
                print(f"{human(int(size)):>10}  {when:16}  {name}")
        else:
            print(l)


def cmd_get(link, a):
    out = a.output or os.path.basename(a.path.rstrip("/"))
    if os.path.isdir(out):
        out = os.path.join(out, os.path.basename(a.path.rstrip("/")))
    t0 = time.time()
    lines, data = link.command("fs get " + quote(a.path), timeout=20)
    fail_on_error(lines)
    size = next((int(l.split()[1]) for l in lines if l.startswith("size ")), None)
    crc = next((int(l.split()[1], 16) for l in lines if l.startswith("crc32 ")), None)
    if size is None or crc is None or len(data) != size:
        sys.exit(f"transfer incomplete: got {len(data)} bytes, expected {size}")
    if zlib.crc32(data) & 0xFFFFFFFF != crc:
        sys.exit("transfer corrupted (CRC mismatch); try again")
    with open(out, "wb") as f:
        f.write(data)
    dt = time.time() - t0
    print(f"{a.path} -> {out}: {size} bytes in {dt:.1f} s ({size / 1024 / max(dt, 0.001):.0f} KB/s)")


def cmd_put(link, a):
    with open(a.local, "rb") as f:
        data = f.read()
    dest = a.remote
    if dest.endswith("/"):
        dest += os.path.basename(a.local)
    t0 = time.time()
    link.s.write(b"\n@t5 " + f"fs put {quote(dest)} {len(data)}".encode() + b"\n")
    link.s.flush()
    lines, ready = text_lines_until(link, "fs", "ready ", timeout=15)
    if not ready:
        fail_on_error(lines)
        sys.exit("Tab5 did not accept the file: %r" % lines)
    chunk = int(ready.split()[1])
    sent = 0
    while sent < len(data):
        block = data[sent:sent + chunk]
        link.s.write(block)
        link.s.flush()
        lines, ack = text_lines_until(link, "fs", "ack ", timeout=15)
        if not ack:
            fail_on_error(lines)
            sys.exit("transfer stopped: %r" % lines)
        sent += len(block)
        if int(ack.split()[1]) != sent:
            sys.exit(f"transfer out of step: Tab5 has {ack.split()[1]}, sent {sent}")
    lines, _ = text_lines_until(link, "fs", None, timeout=30)
    fail_on_error(lines)
    ok = next((l for l in lines if l.startswith("ok ")), None)
    if not ok:
        sys.exit("no confirmation from the Tab5: %r" % lines)
    _, n, crc = ok.split()
    if int(n) != len(data) or int(crc, 16) != zlib.crc32(data) & 0xFFFFFFFF:
        sys.exit("file arrived damaged (size/CRC mismatch); try again")
    dt = time.time() - t0
    print(f"{a.local} -> {dest}: {len(data)} bytes in {dt:.1f} s ({len(data) / 1024 / max(dt, 0.001):.0f} KB/s)")


def cmd_simple(sub):
    def run(link, a):
        lines, _ = link.command(f"fs {sub} " + quote(a.path), timeout=15)
        for l in lines:
            print(l)
        fail_on_error(lines)
    return run


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-p", "--port", help="serial port (default: $TAB5_PORT or auto-detect)")
    ap.add_argument("--log", action="store_true", help="also print device log lines seen meanwhile")
    sp = ap.add_subparsers(dest="cmd", required=True)
    sp.add_parser("info", help="storage present, sizes, free space").set_defaults(fn=cmd_info)
    p = sp.add_parser("ls", help="list a folder on the Tab5")
    p.add_argument("path", nargs="?", default="/")
    p.set_defaults(fn=cmd_ls)
    p = sp.add_parser("get", help="copy a file from the Tab5 to the PC")
    p.add_argument("path")
    p.add_argument("-o", "--output", help="local file or folder (default: same name, here)")
    p.set_defaults(fn=cmd_get)
    p = sp.add_parser("put", help="copy a file from the PC to the Tab5")
    p.add_argument("local")
    p.add_argument("remote", help="path on the Tab5; ending in / keeps the file name")
    p.set_defaults(fn=cmd_put)
    p = sp.add_parser("rm", help="delete a file or an empty folder on the Tab5")
    p.add_argument("path")
    p.set_defaults(fn=cmd_simple("rm"))
    p = sp.add_parser("mkdir", help="create a folder on the Tab5")
    p.add_argument("path")
    p.set_defaults(fn=cmd_simple("mkdir"))
    a = ap.parse_args()
    log = (lambda l: print("log:", l, file=sys.stderr)) if a.log else None
    with tab5link.Link(a.port, log=log) as link:
        a.fn(link, a)


if __name__ == "__main__":
    main()
