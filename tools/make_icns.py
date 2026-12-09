#!/usr/bin/env python3
"""make_icns.py ICON.ico OUT.icns: a macOS icon from the Windows one's PNG pictures (128 and 256 pixels; macOS scales
them), as package.cmake puts in the macOS Setup app. Standard library only."""
import struct
import sys

# icns picture types that hold a PNG, by size
TYPES = {128: b"ic07", 256: b"ic08"}


def main(ico_path, out_path):
    data = open(ico_path, "rb").read()
    _, kind, count = struct.unpack("<HHH", data[:6])
    if kind != 1:
        sys.exit("not an icon: " + ico_path)
    chunks = []
    for i in range(count):
        w, h, _, _, _, _, size, offset = struct.unpack("<BBBBHHII", data[6 + 16 * i : 22 + 16 * i])
        w = w or 256
        png = data[offset : offset + size]
        if w in TYPES and h in (w, 0) and png[:8] == b"\x89PNG\r\n\x1a\n":
            chunks.append(TYPES[w] + struct.pack(">I", 8 + len(png)) + png)
    if not chunks:
        sys.exit("no 128 or 256 pixel PNG in " + ico_path)
    body = b"".join(chunks)
    open(out_path, "wb").write(b"icns" + struct.pack(">I", 8 + len(body)) + body)


if len(sys.argv) != 3:
    sys.exit(__doc__)
main(sys.argv[1], sys.argv[2])
