#!/usr/bin/env python3
"""Summarize a Frame Capture rt-glass.raw and write its positive-depth mask as PNG."""

import argparse
import math
from pathlib import Path
import struct
import zlib


def png_chunk(kind, data):
    body = kind + data
    return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path, help="FrameCapture.*.rt-glass.raw")
    parser.add_argument("--mask", type=Path, help="output mask PNG (default: alongside capture)")
    args = parser.parse_args()
    data = args.capture.read_bytes()
    if len(data) < 22 or data[:6] != b"FFRAW1":
        parser.error("not an FFRAW1 capture")
    width, height, fmt, bpp = struct.unpack_from("<4I", data, 6)
    if not width or not height or fmt != 113 or bpp != 8 or len(data) != 22 + width * height * bpp:
        parser.error("expected a complete A16B16G16R16F (D3DFMT 113) capture")

    rows = bytearray()
    covered = 0
    rgb_sum = [0.0, 0.0, 0.0]
    nonfinite = 0
    stamp = None
    for y in range(height):
        rows.append(0)  # PNG filter: none
        for x in range(width):
            rgba = struct.unpack_from("<4e", data, 22 + (y * width + x) * 8)
            if x == 0 and y == 0:
                stamp = rgba
                rows.append(0)  # the helper reserves this pixel for the frame stamp
                continue
            valid = all(math.isfinite(value) for value in rgba)
            if not valid:
                nonfinite += 1
            hit = valid and rgba[3] > 0.0
            rows.append(255 if hit else 0)
            if hit:
                covered += 1
                for channel in range(3):
                    rgb_sum[channel] += rgba[channel]

    mask = args.mask or args.capture.with_suffix(".mask.png")
    header = struct.pack(">IIBBBBB", width, height, 8, 0, 0, 0, 0)
    mask.write_bytes(b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", header) +
                     png_chunk(b"IDAT", zlib.compress(bytes(rows))) + png_chunk(b"IEND", b""))
    total = width * height - 1
    print(f"{width}x{height}, frame stamp {stamp}")
    print(f"reflected hits (positive depth): {covered}/{total} ({100 * covered / total if total else 0:.2f}%), non-finite: {nonfinite}")
    if covered:
        print("mean RGB at positive-depth pixels:", *(f"{v / covered:.5g}" for v in rgb_sum))
    print(f"mask: {mask}")


if __name__ == "__main__":
    main()
