"""Shared USB-serial link to a Tab5 running the starter firmware.

Used by screenshot.py, touch.py, tab5.py and monitor.py. Needs only pyserial
(already installed by ESP-IDF). Works on Linux, macOS and Windows.

Port selection: --port, else $TAB5_PORT, else the only USB device with
Espressif's vendor id 0x303a.

Opening the port: the ESP32-P4's built-in USB serial resets the chip when the
RTS line goes active while DTR is inactive. We open the port so that this
never happens, so the app keeps running (see open_port).
"""
import os
import re
import sys
import time
import zlib
import struct

try:
    import serial
    import serial.tools.list_ports
except ImportError:  # pragma: no cover
    sys.exit("pyserial is missing. Run this from an ESP-IDF shell (it includes pyserial), "
             "or: python -m pip install pyserial")

ESPRESSIF_VID = 0x303A


def find_port(port=None):
    if port:
        return port
    if os.environ.get("TAB5_PORT"):
        return os.environ["TAB5_PORT"]
    found = [p for p in serial.tools.list_ports.comports() if p.vid == ESPRESSIF_VID]
    if len(found) == 1:
        return found[0].device
    if not found:
        sys.exit("No Espressif USB device found. Is the Tab5 plugged in (USB-C) and switched on? "
                 "Or pass --port.")
    names = ", ".join(f"{p.device} ({p.serial_number or '?'})" for p in found)
    sys.exit(f"Several Espressif devices found: {names}. Pick one with --port or $TAB5_PORT.")


def open_port(port, timeout=0.05):
    """Open without resetting the chip.

    The P4 resets when RTS is active while DTR is inactive. On Linux the kernel
    raises both lines when the port opens (that is safe); pyserial then sets DTR
    before RTS. Asking for DTR on / RTS off means RTS is never active alone, in
    whatever order an OS applies the two lines, so the chip is not reset.
    """
    s = serial.Serial()
    s.port = port
    s.baudrate = 115200          # ignored by USB serial, any value works
    s.timeout = timeout
    s.write_timeout = 5
    s.dtr = True
    s.rts = False
    s.open()
    return s


def reset_chip(s):
    """Reboot the Tab5 (like pressing reset) through the RTS line."""
    s.dtr = False
    s.rts = True
    time.sleep(0.2)
    s.rts = False


class Link:
    """Talks the "@t5" protocol of common/tab5_core/src/remote.c.

    Everything on the port that is not a protocol message is log output; it is
    passed to `log` (default: discarded) line by line.
    """

    def __init__(self, port=None, log=None, quiet_drain=True):
        self.port = find_port(port)
        self.s = open_port(self.port)
        self.buf = bytearray()
        self.log = log or (lambda line: None)
        self._partial = bytearray()
        if quiet_drain:
            self.drain()

    def close(self):
        self.s.close()

    def drain(self, quiet=0.15, limit=2.0):
        """Read and log whatever is waiting (old log lines) until the port is quiet."""
        end = time.time() + limit
        last = time.time()
        while time.time() < end:
            data = self.s.read(65536)
            if data:
                self._feed_log(data)
                last = time.time()
            elif time.time() - last > quiet:
                break

    def _feed_log(self, data):
        self._partial += data
        while b"\n" in self._partial:
            line, _, rest = self._partial.partition(b"\n")
            self._partial = bytearray(rest)
            self.log(line.decode("utf-8", "replace").rstrip("\r"))

    def _fill(self, deadline):
        data = self.s.read(65536)
        if data:
            self.buf += data
            return True
        if time.time() > deadline:
            raise TimeoutError("no answer from the Tab5 (is the starter firmware running?)")
        return False

    def command(self, cmd, timeout=10.0):
        """Send one command; returns (text_lines, binary_bytes)."""
        self.s.write(b"\n@t5 " + cmd.encode() + b"\n")
        self.s.flush()
        name = cmd.split()[0]
        lines, binary = [], bytearray()
        deadline = time.time() + timeout
        while True:
            i = self.buf.find(b"@t5:")
            if i < 0:
                # keep a tail in case a marker is split across reads
                keep = 3
                if len(self.buf) > keep:
                    self._feed_log(bytes(self.buf[:-keep]))
                    del self.buf[:-keep]
                self._fill(deadline)
                continue
            if i > 0:
                self._feed_log(bytes(self.buf[:i]))
                del self.buf[:i]
            nl = self.buf.find(b"\n")
            if nl < 0:
                self._fill(deadline)
                continue
            header = self.buf[:nl].decode("utf-8", "replace").rstrip("\r")
            if header.startswith("@t5:bin "):
                _, n, crc = header.split()
                n, crc = int(n), int(crc, 16)
                while len(self.buf) < nl + 1 + n:
                    self._fill(deadline)
                chunk = bytes(self.buf[nl + 1:nl + 1 + n])
                del self.buf[:nl + 1 + n]
                if zlib.crc32(chunk) & 0xFFFFFFFF != crc:
                    raise IOError("corrupted data from the Tab5 (CRC mismatch)")
                binary += chunk
                deadline = time.time() + timeout
                continue
            del self.buf[:nl + 1]
            if header.startswith("@t5:| "):
                lines.append(header[6:])
            elif header.startswith("@t5:end "):
                if header[8:].strip() == name:
                    return lines, bytes(binary)
            # anything else starting with @t5: is ignored

    def __enter__(self):
        return self

    def __exit__(self, *a):
        self.close()


def check_errors(lines):
    for line in lines:
        if line.startswith("error"):
            sys.exit("Tab5 says: " + line)


# ---- images -------------------------------------------------------------------

def unrle565(data, npx):
    out = bytearray()
    i, n = 0, len(data)
    while i < n:
        tok = data[i] | (data[i + 1] << 8)
        i += 2
        count = (tok & 0x7FFF) + 1
        if tok & 0x8000:
            out += data[i:i + 2] * count
            i += 2
        else:
            out += data[i:i + 2 * count]
            i += 2 * count
    if len(out) != npx * 2:
        raise IOError(f"screenshot decode: got {len(out) // 2} pixels, expected {npx}")
    return bytes(out)


_LUT = None


def rgb565_to_rgb888(px):
    global _LUT
    if _LUT is None:
        lut = []
        for v in range(65536):
            r = (v >> 11) & 0x1F
            g = (v >> 5) & 0x3F
            b = v & 0x1F
            lut.append(bytes(((r * 527 + 23) >> 6, (g * 259 + 33) >> 6, (b * 527 + 23) >> 6)))
        _LUT = lut
    import array
    a = array.array("H")
    a.frombytes(px)
    if sys.byteorder == "big":
        a.byteswap()
    return b"".join(map(_LUT.__getitem__, a))


def write_png(path, w, h, rgb):
    raw = bytearray()
    stride = w * 3
    for y in range(h):
        raw.append(0)
        raw += rgb[y * stride:(y + 1) * stride]

    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 6)) + chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)


def screenshot(link, path, scale=1):
    t0 = time.time()
    lines, data = link.command(f"shot {scale}", timeout=20)
    check_errors(lines)
    m = next((re.match(r"shot (\d+) (\d+) rle565 (\d+) paused_ms (\d+)", l) for l in lines if l.startswith("shot ")), None)
    if not m:
        raise IOError("unexpected screenshot answer: %r" % lines)
    w, h, clen, paused = map(int, m.groups())
    if len(data) != clen:
        raise IOError(f"screenshot: got {len(data)} bytes, expected {clen}")
    rgb = rgb565_to_rgb888(unrle565(data, w * h))
    write_png(path, w, h, rgb)
    return {"width": w, "height": h, "bytes": clen, "paused_ms": paused, "seconds": time.time() - t0}
