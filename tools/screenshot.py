#!/usr/bin/env python3
"""Save the device screen as a PNG: sends "shot" and reads raw RGB565 rows back.

    python3 tools/screenshot.py /dev/cu.usbmodem1101 out.png [commands...]

Any extra arguments are sent as serial commands first (e.g. "tap 120 102").
"""
import struct
import sys
import time
import zlib

import serial


def main():
    port, out, cmds = sys.argv[1], sys.argv[2], sys.argv[3:]
    s = serial.Serial(port, 115200, timeout=1)
    time.sleep(2)
    s.read(1000000)
    for c in cmds:
        s.write((c + "\n").encode())
        time.sleep(1.5)
        s.read(1000000)
    s.write(b"shot\n")
    head = b""
    while not head.endswith(b"\n"):
        head += s.read(1)
        if len(head) > 200:
            head = head[-20:]
    w, h = map(int, head.split(b"SHOT ")[-1].split())
    data = s.read(w * h * 2)
    rows = []
    for y in range(h):
        r = bytearray()
        for x in range(w):
            # M5GFX readRect gives byte-swapped RGB565.
            v = data[(y * w + x) * 2] << 8 | data[(y * w + x) * 2 + 1]
            r += bytes(((v >> 11) * 255 // 31, (v >> 5 & 63) * 255 // 63, (v & 31) * 255 // 31))
        rows.append(b"\x00" + bytes(r))
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
    open(out, "wb").write(png + chunk(b"IDAT", zlib.compress(b"".join(rows), 9)) + chunk(b"IEND", b""))
    print("saved", out, w, h)


if __name__ == "__main__":
    main()
