#!/usr/bin/env python3
"""Summarize a Frame Capture DXR reflection and write its depth mask as PNG."""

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
    parser.add_argument("capture", type=Path, help="FrameCapture.*.rt-glass.raw or *.rt-reflection.raw")
    parser.add_argument("--kind", choices=("glass", "world"), help="texture kind (default: infer from file name)")
    parser.add_argument("--mask", type=Path, help="output mask PNG (default: alongside capture)")
    args = parser.parse_args()
    kind = args.kind or ("world" if args.capture.name.endswith(".rt-reflection.raw") else "glass")
    data = args.capture.read_bytes()
    if len(data) < 22 or data[:6] != b"FFRAW1":
        parser.error("not an FFRAW1 capture")
    width, height, fmt, bpp = struct.unpack_from("<4I", data, 6)
    if not width or not height or fmt != 113 or bpp != 8 or len(data) != 22 + width * height * bpp:
        parser.error("expected a complete A16B16G16R16F (D3DFMT 113) capture")

    rows = bytearray()
    covered = 0
    no_hit = 0
    sky_glows = 0
    rgb_sum = [0.0, 0.0, 0.0]
    nonfinite = 0
    stamp = None
    for y in range(height):
        rows.append(0)  # PNG filter: none
        for x in range(width):
            rgba = struct.unpack_from("<4e", data, 22 + (y * width + x) * 8)
            if x == 0 and y == 0 and (kind == "glass" or rgba[3] == 0 and any(rgba[:3])):
                stamp = rgba
                rows.append(0)  # the helper reserves this pixel for the frame stamp
                continue
            valid = all(math.isfinite(value) for value in rgba)
            if not valid:
                nonfinite += 1
            hit = valid and rgba[3] > 0.0
            missed = kind == "world" and valid and rgba[3] < 0.0
            glow = missed and any(value > 0.0 for value in rgba[:3])
            rows.append(255 if hit else 192 if glow else 128 if missed else 0)
            no_hit += missed
            sky_glows += glow
            if hit:
                covered += 1
                for channel in range(3):
                    rgb_sum[channel] += rgba[channel]

    mask = args.mask or args.capture.with_suffix(".mask.png")
    header = struct.pack(">IIBBBBB", width, height, 8, 0, 0, 0, 0)
    mask.write_bytes(b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", header) +
                     png_chunk(b"IDAT", zlib.compress(bytes(rows))) + png_chunk(b"IEND", b""))
    total = width * height - (stamp is not None)
    if stamp and all(math.isfinite(v) and v.is_integer() and 0 <= v < 2048 for v in stamp[:3]):
        print("scene frame", int(stamp[0]) | int(stamp[1]) << 11 | int(stamp[2]) << 22)
    print(f"{kind} reflection {width}x{height}" + (f", frame stamp {stamp}" if stamp is not None else ""))
    print(f"reflected hits (positive depth): {covered}/{total} ({100 * covered / total if total else 0:.2f}%), non-finite: {nonfinite}")
    if kind == "world":
        print(f"negative depth {no_hit}, including {sky_glows} sky glows, untraced/empty {total - covered - no_hit - nonfinite}")
        print("White indicates a hit, light grey an additive glow, grey open sky and black empty or non-finite pixels.")
    if covered:
        print("mean RGB at positive-depth pixels:", *(f"{v / covered:.5g}" for v in rgb_sum))
    print(f"mask: {mask}")


if __name__ == "__main__":
    main()
