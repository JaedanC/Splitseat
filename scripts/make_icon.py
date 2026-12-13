"""Draws Splitseat's icon (a monitor split into the four seat colours) as a multi-size .ico.

    python scripts/make_icon.py          -> src/app/res/splitseat.ico (+ splitseat-256.png)

Pure Python (zlib only): each size is rendered from the same 64x64 vector shapes with 4x4
supersampling, so small sizes stay crisp. The design is the "OneRig" icon from the post-LAN
review; the colours are the seats' (Desktop blue, Seat 1 orange, Seat 2 green, Seat 3 purple).
"""
import struct
import sys
import zlib
from pathlib import Path

SCREEN = (0x1D, 0x22, 0x2B)
EDGE = (0x5B, 0x63, 0x72)  # a light rim so the dark screen reads on a dark taskbar
SEATS = [(0x3A, 0x86, 0xFF), (0xE8, 0x89, 0x2B), (0x35, 0xA3, 0x5A), (0x9A, 0x5B, 0xD3)]

# (x, y, w, h, radius, colour) in a 64x64 design, painted in order.
SHAPES = [
    (3, 7, 58, 40, 6, EDGE),
    (4, 8, 56, 38, 5, SCREEN),
    (9, 13, 22, 13, 2, SEATS[0]),
    (33, 13, 22, 13, 2, SEATS[1]),
    (9, 28, 22, 13, 2, SEATS[2]),
    (33, 28, 22, 13, 2, SEATS[3]),
    (27, 46, 10, 7, 0, SCREEN),
    (18, 53, 28, 4, 2, SCREEN),
]
# At 16 and 24 px the rim and stand turn to mush: a simpler, bolder version.
SHAPES_SMALL = [
    (2, 6, 60, 44, 6, EDGE),
    (4, 8, 56, 40, 5, SCREEN),
    (8, 12, 23, 15, 2, SEATS[0]),
    (33, 12, 23, 15, 2, SEATS[1]),
    (8, 29, 23, 15, 2, SEATS[2]),
    (33, 29, 23, 15, 2, SEATS[3]),
    (16, 52, 32, 6, 2, SCREEN),
]


def inside(px, py, x, y, w, h, r):
    if px < x or py < y or px >= x + w or py >= y + h:
        return False
    r = min(r, w / 2, h / 2)
    cx = min(max(px, x + r), x + w - r)
    cy = min(max(py, y + r), y + h - r)
    return (px - cx) ** 2 + (py - cy) ** 2 <= r * r


def render(size):
    shapes = SHAPES_SMALL if size <= 24 else SHAPES
    ss = 4
    scale = 64.0 / size
    rows = []
    for j in range(size):
        row = bytearray()
        for i in range(size):
            acc = [0.0, 0.0, 0.0, 0.0]  # premultiplied colour + alpha
            for sj in range(ss):
                for si in range(ss):
                    px = (i + (si + 0.5) / ss) * scale
                    py = (j + (sj + 0.5) / ss) * scale
                    col = None
                    for (x, y, w, h, r, c) in shapes:
                        if inside(px, py, x, y, w, h, r):
                            col = c
                    if col:
                        acc[0] += col[0]; acc[1] += col[1]; acc[2] += col[2]; acc[3] += 1
            n = ss * ss
            a = acc[3] / n
            if a > 0:
                row += bytes((round(acc[0] / acc[3]), round(acc[1] / acc[3]), round(acc[2] / acc[3]), round(a * 255)))
            else:
                row += b"\0\0\0\0"
        rows.append(bytes(row))
    return rows


def png(size, rows):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
    raw = b"".join(b"\0" + r for r in rows)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def main():
    root = Path(__file__).resolve().parent.parent
    out = root / "src" / "app" / "res" / "splitseat.ico"
    out.parent.mkdir(parents=True, exist_ok=True)
    sizes = [16, 20, 24, 32, 40, 48, 64, 256]
    images = [png(s, render(s)) for s in sizes]
    header = struct.pack("<HHH", 0, 1, len(sizes))
    offset = 6 + 16 * len(sizes)
    entries = b""
    for s, data in zip(sizes, images):
        entries += struct.pack("<BBBBHHII", s % 256, s % 256, 0, 0, 1, 32, len(data), offset)
        offset += len(data)
    out.write_bytes(header + entries + b"".join(images))
    (out.parent / "splitseat-256.png").write_bytes(images[-1])
    print(f"wrote {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
