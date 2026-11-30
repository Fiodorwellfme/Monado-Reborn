#!/usr/bin/env python3
"""Read pixel samples from XCDE_DUMP_HDR_RAW output (X C D E H D R 1 format)."""

import argparse
import math
import struct
from pathlib import Path


def uf(bits: int, mantissa_bits: int) -> float:
    mantissa_mask = (1 << mantissa_bits) - 1
    mantissa = bits & mantissa_mask
    exponent = (bits >> mantissa_bits) & 0x1F
    if exponent == 0:
        return math.ldexp(mantissa, 1 - 15 - mantissa_bits)
    if exponent == 0x1F:
        if mantissa == 0:
            return math.inf
        return math.nan
    return math.ldexp(1.0 + mantissa / (1 << mantissa_bits), exponent - 15)


def unpack_r11g11b10(word: int) -> tuple[float, float, float]:
    r = uf(word & 0x7FF, 6)
    g = uf((word >> 11) & 0x7FF, 6)
    b = uf((word >> 22) & 0x3FF, 5)
    return r, g, b


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("file", type=Path)
    parser.add_argument("x", type=int, help="pixel x in raw image coordinates")
    parser.add_argument("y", type=int, help="pixel y in raw image coordinates")
    parser.add_argument("--radius", type=int, default=2, help="square neighborhood radius (default: 2)")
    args = parser.parse_args()

    raw = args.file.read_bytes()
    if len(raw) < 44 or raw[:8] != b"XCDEHDR1":
        raise SystemExit("not an XCDE HDR raw dump")
    version, input_format, output_format, width, height = struct.unpack_from("<5I", raw, 8)
    input_bytes, output_bytes = struct.unpack_from("<2Q", raw, 28)
    formats = {
        37: ("VK_FORMAT_R8G8B8A8_UNORM", 4),
        122: ("VK_FORMAT_B10G11R11_UFLOAT_PACK32", 4),
        97: ("VK_FORMAT_R16G16B16A16_SFLOAT", 8),
    }
    if version != 1 or input_format not in (97, 122) or output_format not in (37, 97):
        raise SystemExit(f"unexpected header: v{version}, VkFormats {input_format}->{output_format}")
    input_name, input_pixel_size = formats[input_format]
    output_name, output_pixel_size = formats[output_format]
    expected = 44 + input_bytes + output_bytes
    if len(raw) != expected or input_bytes != width * height * input_pixel_size or output_bytes != width * height * output_pixel_size:
        raise SystemExit(f"size mismatch: header expects {expected} bytes, found {len(raw)}")
    if not (0 <= args.x < width and 0 <= args.y < height):
        raise SystemExit(f"pixel outside image {width}x{height}")

    in_offset = 44
    out_offset = in_offset + input_bytes
    x0, x1 = max(0, args.x - args.radius), min(width, args.x + args.radius + 1)
    y0, y1 = max(0, args.y - args.radius), min(height, args.y + args.radius + 1)
    print(f"image={width}x{height} input={input_name} output={output_name}")
    print("x,y,input_linear_rgb,output_rgba")
    for y in range(y0, y1):
        for x in range(x0, x1):
            i = y * width + x
            input_at = in_offset + i * input_pixel_size
            if input_format == 97:
                rgb = struct.unpack_from("<3e", raw, input_at)
            else:
                packed = struct.unpack_from("<I", raw, input_at)[0]
                rgb = unpack_r11g11b10(packed)
            output_at = out_offset + i * output_pixel_size
            if output_format == 97:
                rgba = struct.unpack_from("<4e", raw, output_at)
            else:
                rgba = tuple(v / 255.0 for v in raw[output_at:output_at + output_pixel_size])
            print(f"{x},{y},{rgb},{rgba}")


if __name__ == "__main__":
    main()
