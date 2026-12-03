#!/usr/bin/env python3
"""Build a local Monado overlay skin from the user's extracted XCDE assets."""
import argparse
import struct
import zlib
from pathlib import Path

from PIL import Image

# Keep in the same order as OverlayArt in runtime/ui/overlay_skin.h.
SPRITES = (
    ("common_window_b", range(9)),
    ("common_window_menu", (7, 4)),
    ("common_change_button", range(3)),
    ("common_present_button", range(3)),
    ("common_scrollbar_hr_base", range(3)),
    ("common_scrollbar_hr_body", range(3)),
    ("common_window_sub_under", (0,)),
    ("mnu030_cont03", (1,)),
    ("common_window_menu", (0,)),
    ("common_menu_brown", (0,)),
    ("icon_button_hud", (0,)),
)


def sprites(menu):
    for name, indices in SPRITES:
        for index in indices:
            path = menu / "image" / f"{name}.wilay" / f"{name}.{index}.dds"
            with Image.open(path) as source:
                image = source.convert("RGBA")
            if name == "mnu030_cont03":
                image = image.crop(image.getchannel("A").getbbox())
            if name == "icon_button_hud":
                image = image.crop((336, 0, 384, 48))
            if name == "common_window_sub_under":
                image = image.crop((0, 5, image.width, 8))
            yield image

    # Reuse the controller icon's circular silhouette with the neutral button colors.
    hud = menu / "image/icon_button_hud.wilay/icon_button_hud.0.dds"
    neutral = menu / "image/common_change_button.wilay/common_change_button.2.dds"
    with Image.open(hud) as source:
        alpha = source.convert("RGBA").crop((336, 0, 384, 48)).getchannel("A")
    alpha = alpha.crop(alpha.getbbox()).resize((32, 32), Image.Resampling.LANCZOS)
    with Image.open(neutral) as source:
        strip = source.convert("RGBA")
    center = strip.getpixel((strip.width // 2, strip.height // 2))
    edge = strip.getpixel((strip.width // 2, 3))
    inset = alpha.resize((28, 28), Image.Resampling.LANCZOS)
    mask = Image.new("L", alpha.size)
    mask.paste(inset, (2, 2))
    circle = Image.composite(Image.new("RGBA", alpha.size, center),
                             Image.new("RGBA", alpha.size, edge), mask)
    circle.putalpha(alpha)
    yield circle

    selected = menu / "image/common_window_menu.wilay/common_window_menu.0.dds"
    with Image.open(selected) as source:
        tab = source.convert("RGBA")
    green = Image.new("RGBA", alpha.size, tab.getpixel((55, 20)))
    green.putalpha(alpha)
    yield green


def font_atlas(menu, romfs):
    font = (romfs / "menu/font/standard.wifnt").read_bytes()
    if font[:4] == b"xbc1":
        font = zlib.decompress(font[48:])
    if font[:4] != b"LAFT":
        raise ValueError("standard.wifnt is missing its LAFT header")
    info, _, count = struct.unpack_from("<3I", font, 12)
    settings, reduction = struct.unpack_from("<2I", font, 44)
    width, height, cell_w, cell_h, columns, _ = struct.unpack_from("<6I", font, settings)
    cell_w += 1
    cell_h += 1
    dds = (menu / "font/standard.wifnt.dds").read_bytes()
    if dds[:4] != b"DDS " or struct.unpack_from("<I", dds, 128)[0] != 61:
        raise ValueError("expected the standard font atlas in DXGI R8_UNORM DDS format")
    atlas = Image.frombytes("L", (width, height), dds[148:])
    metrics = [struct.unpack_from("<HBB", font, info + 4*i) for i in range(count)]
    return atlas, metrics, cell_w, cell_h, columns, reduction


def title_layers(atlas, metrics, cell_w, cell_h, columns, reduction):
    # The vanilla frame-1130 capture draws a 161 px-high sword. The O face
    # spans 44 px and begins 22 px below the sword's top edge.
    title_labels = ("Monado Options", "Opciones de Monado", "HUD Scaling", "Escala del HUD")
    cells = {}
    for i, (code, left, advance) in enumerate(metrics):
        if chr(code) in "".join(title_labels):
            x, y = i % columns * cell_w, i // columns * cell_h
            cells[chr(code)] = (atlas.crop((x, y, x + cell_w, y + cell_h)), left, advance)

    def smoothstep(value):
        t = min(1.0, max(0.0, value))
        return t * t * (3.0 - 2.0 * t)

    # layFont ccc3653e158b51c9 and 01d12398c94b9eef. Evaluate the original
    # coverage ramps on the unthresholded atlas; keep the two colors separate.
    ramp = [smoothstep((value / 255.0 - 0.4) / 0.175) for value in range(256)]
    face_lut = [round(255 * min(1.0, 3.0 * value)) for value in ramp]
    shadow_lut = [round(255 * min(1.0, value + smoothstep(2.0 * i / 255.0)))
                  for i, value in enumerate(ramp)]
    o_box = cells["O"][0].point(face_lut).getbbox()
    scale = 44 / (o_box[3] - o_box[1])
    cell_size = round(cell_w * scale), round(cell_h * scale)
    resized = {char: (tile.resize(cell_size, Image.Resampling.BILINEAR), left, advance)
               for char, (tile, left, advance) in cells.items()}
    y = 22 - resized["O"][0].point(face_lut).getbbox()[1]

    for label in title_labels:
        pen = 15.0
        glyph_layers = []
        for char in label:
            tile, left, advance = resized[char]
            if char != " ":
                glyph_layers.append((tile, round(pen - left * scale)))
            pen += (advance - reduction) * scale
        width = max(x + cell_size[0] for _, x in glyph_layers)
        for lookup, rgb in ((shadow_lut, (62, 51, 45)), (face_lut, (252, 252, 252))):
            layer = Image.new("RGBA", (width, y + cell_size[1]), (*rgb, 0))
            for tile, x in glyph_layers:
                glyph = Image.new("RGBA", cell_size, (*rgb, 0))
                glyph.putalpha(tile.point(lookup))
                layer.alpha_composite(glyph, (x, y))
            yield layer


def glyphs(atlas, metrics, cell_w, cell_h, columns, reduction):
    coverage = [max(0, min(255, (v - 112) * 9)) for v in range(256)]
    for i, (code, left, advance) in enumerate(metrics):
        if not (32 <= code <= 255 or code in (0x2013, 0x2014, 0x2019, 0x2026, 0x2190, 0x2192)):
            continue
        x, y = i % columns * cell_w + left, i // columns * cell_h
        mask = atlas.crop((x, y, x + max(advance, 1), y + cell_h)).point(coverage)
        box = mask.getbbox()
        if box:
            mask = mask.crop(box)
            advance = mask.width + max(1, 7 - reduction)
        else:
            mask = Image.new("L", (1, 1))
            box = (0, 0)
            advance = max(1, advance - reduction)
        yield struct.pack("<5H", code, *mask.size, box[1], advance), mask.tobytes()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exports", type=Path, help="xcde-textures directory containing menu/")
    parser.add_argument("romfs", type=Path, help="extracted XCDE RomFS")
    parser.add_argument("output", type=Path, help="destination for overlay-skin.bin")
    args = parser.parse_args()
    menu = args.exports / "menu"
    font = font_atlas(menu, args.romfs)
    images = [*sprites(menu), *title_layers(*font)]
    letters = list(glyphs(*font))
    with args.output.open("wb") as stream:
        stream.write(struct.pack("<4sHH", b"XUI7", len(images), len(letters)))
        for image in images:
            stream.write(struct.pack("<2H", *image.size))
            stream.write(image.tobytes())
        for header, pixels in letters:
            stream.write(header)
            stream.write(pixels)


if __name__ == "__main__":
    main()
