#!/usr/bin/env python3
"""Checks an N64 ROM and writes it in big-endian (.z64) order.

  rom_tool.py <in> <out.z64> <expected sha1> <game name>

Accepts .z64 (big-endian), .v64 (byte-swapped) and .n64 (little-endian) dumps; the byte
order is read from the first word, not from the extension. Exits 1 with a plain message
when the file isn't the expected ROM.
"""
import hashlib
import sys

src, dst, want, game = sys.argv[1:5]
data = bytearray(open(src, "rb").read())
head = bytes(data[:4])
if head == b"\x80\x37\x12\x40":
    order = "z64"
elif head == b"\x37\x80\x40\x12":
    order = "v64"
    data[0::2], data[1::2] = data[1::2], data[0::2]
elif head == b"\x40\x12\x37\x80":
    order = "n64"
    data[0::4], data[1::4], data[2::4], data[3::4] = data[3::4], data[2::4], data[1::4], data[0::4]
else:
    sys.exit(f"This file isn't an N64 ROM: {src.rsplit('/', 1)[-1]}")
sha1 = hashlib.sha1(data).hexdigest()
if sha1 != want:
    sys.exit(
        f"This ROM isn't {game}.\n"
        f"  SHA1 {sha1}\n  expected {want}\n"
        "Use a clean, unmodified dump of that version."
    )
open(dst, "wb").write(data)
print(f"ROM OK: {game} ({order}{', converted to z64' if order != 'z64' else ''})")
