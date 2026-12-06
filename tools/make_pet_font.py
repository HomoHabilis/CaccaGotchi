#!/usr/bin/env python3
"""Generate pet/src/pet_font.c: the accented letters and typographic marks Italian needs,
drawn in the style of LVGL's built-in unscii font (which is ASCII only).

The two fonts made here (pet_font_8, pet_font_16) hold only the extra glyphs and fall back
to lv_font_unscii_8 / lv_font_unscii_16 for everything else, so they add about 1 KB.

  python3 tools/make_pet_font.py /path/to/lvgl/src/font/lv_font_unscii_8.c > pet/src/pet_font.c

Glyphs are built from the unscii letters: a 2-pixel accent sits on the two free rows above
lowercase letters; capitals drop one of their repeated rows to make room for it.
"""
import re
import sys

GRAVE = {(2, 7), (3, 7), (3, 6), (4, 6)}
ACUTE = {(4, 7), (5, 7), (3, 6), (4, 6)}


def load(path):
    src = open(path).read()
    start = src.index("glyph_bitmap[] = {")
    data = [int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]+)", src[start:src.index("};", start)])]
    dscs = re.findall(r"\.bitmap_index = (\d+), \.adv_w = (\d+), \.box_w = (\d+), \.box_h = (\d+), "
                      r"\.ofs_x = (-?\d+), \.ofs_y = (-?\d+)", src)
    glyphs = {}
    for i, d in enumerate(dscs[1:]):  # id 0 is reserved; ids 1.. are U+0020..
        bi, _, w, h, ox, oy = map(int, d)
        pix = set()
        for k in range(w * h):
            byte, bit = divmod(k, 8)
            if data[bi + byte] & (0x80 >> bit):
                r, c = divmod(k, w)
                pix.add((ox + c, oy + h - 1 - r))  # x from the left, y up from the baseline
        glyphs[0x20 + i] = pix
    return glyphs


def lower(base, accent):
    return {p for p in base if p[1] <= 5} | accent  # drops the dot of i


def upper(base, accent):
    """Squeeze a capital one row shorter (drop a repeated row) and put the accent on top."""
    rows = {y: tuple(sorted(x for x, yy in base if yy == y)) for y in range(9)}
    drop = next(y for y in range(6, 1, -1) if rows[y] == rows[y - 1])
    pix = {(x, y if y < drop else y - 1) for x, y in base if y != drop}
    return pix | {(x, y + 1) for x, y in accent}


def build(g):
    out = {}
    for ch, base in zip("àèìòù", "aeiou"):
        out[ch] = lower(g[ord(base)], GRAVE)
    for ch, base in zip("áéíóú", "aeiou"):
        out[ch] = lower(g[ord(base)], ACUTE)
    for ch, base in zip("ÀÈÌÒÙ", "AEIOU"):
        out[ch] = upper(g[ord(base)], GRAVE)
    for ch, base in zip("ÁÉÍÓÚ", "AEIOU"):
        out[ch] = upper(g[ord(base)], ACUTE)
    out["’"] = g[ord("'")]
    out["‘"] = {(4, 7), (3, 6), (4, 6), (3, 5), (4, 5)}
    out["“"] = out["”"] = g[ord('"')]
    chevron = {(4, 6), (3, 5), (2, 4), (3, 3), (4, 2)}
    out["«"] = chevron | {(x + 3, y) for x, y in chevron}
    out["»"] = {(7 - x, y) for x, y in out["«"]}
    out["…"] = {(x, y) for x in (0, 3, 6) for y in (1,)} | {(x + 1, 1) for x in (0, 3, 6)}
    out["–"] = g[ord("-")]
    out["—"] = {(x, 4) for x in range(8)}
    out["°"] = {(3, 8), (4, 8), (2, 7), (5, 7), (3, 6), (4, 6)}
    return dict(sorted(out.items(), key=lambda kv: ord(kv[0])))


def emit(name, glyphs, scale, fallback, line_height):
    bitmap, dscs = [], []
    for ch, pix in glyphs.items():
        pix = {(x * scale + dx, y * scale + dy) for x, y in pix for dx in range(scale) for dy in range(scale)}
        x0, x1 = min(x for x, _ in pix), max(x for x, _ in pix)
        y0, y1 = min(y for _, y in pix), max(y for _, y in pix)
        w, h = x1 - x0 + 1, y1 - y0 + 1
        bits = [1 if (x0 + c, y1 - r) in pix else 0 for r in range(h) for c in range(w)]
        bits += [0] * (-len(bits) % 8)
        data = [int("".join(map(str, bits[i:i + 8])), 2) for i in range(0, len(bits), 8)]
        dscs.append((len(bitmap), 8 * scale * 16, w, h, x0, y0, ch))
        bitmap.extend(data)
    codes = [ord(c) for c in glyphs]
    o = []
    o.append(f"/* {name}: {''.join(glyphs)} (U+{codes[0]:04X}..U+{codes[-1]:04X}), "
             f"falls back to {fallback} */")
    o.append(f"static const uint8_t {name}_bitmap[] = {{")
    for i in range(0, len(bitmap), 16):
        o.append("    " + ", ".join(f"0x{b:02x}" for b in bitmap[i:i + 16]) + ",")
    o.append("};")
    o.append(f"static const lv_font_fmt_txt_glyph_dsc_t {name}_dsc[] = {{")
    o.append("    {.bitmap_index = 0, .adv_w = 0, .box_w = 0, .box_h = 0, .ofs_x = 0, .ofs_y = 0},")
    for bi, adv, w, h, ox, oy, ch in dscs:
        o.append(f"    {{.bitmap_index = {bi}, .adv_w = {adv}, .box_w = {w}, .box_h = {h}, "
                 f".ofs_x = {ox}, .ofs_y = {oy}}}, /* {ch} */")
    o.append("};")
    o.append(f"static const uint16_t {name}_list[] = {{"
             + ", ".join(f"0x{c - codes[0]:x}" for c in codes) + "};")
    o.append(f"static const lv_font_fmt_txt_cmap_t {name}_cmap = {{")
    o.append(f"    .range_start = 0x{codes[0]:x}, .range_length = {codes[-1] - codes[0] + 1}, "
             f".glyph_id_start = 1, .unicode_list = {name}_list, .glyph_id_ofs_list = NULL, "
             f".list_length = {len(codes)}, .type = LV_FONT_FMT_TXT_CMAP_SPARSE_TINY}};")
    o.append(f"static const lv_font_fmt_txt_dsc_t {name}_fmt = {{")
    o.append(f"    .glyph_bitmap = {name}_bitmap, .glyph_dsc = {name}_dsc, .cmaps = &{name}_cmap,")
    o.append("    .kern_dsc = NULL, .kern_scale = 0, .cmap_num = 1, .bpp = 1, .kern_classes = 0,")
    o.append("    .bitmap_format = 0};")
    o.append(f"const lv_font_t {name} = {{")
    o.append("    .get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt,")
    o.append("    .get_glyph_bitmap = lv_font_get_bitmap_fmt_txt,")
    o.append(f"    .line_height = {line_height}, .base_line = 0, .subpx = LV_FONT_SUBPX_NONE,")
    o.append(f"    .dsc = &{name}_fmt, .fallback = &{fallback}}};")
    return "\n".join(o)


def main():
    glyphs = build(load(sys.argv[1]))
    print("/* Generated by tools/make_pet_font.py from LVGL's unscii 8 font (public domain).")
    print(" * Do not edit; run the script again. */")
    print('#include "pet_ui.h"\n')
    print("LV_FONT_DECLARE(lv_font_unscii_8)\nLV_FONT_DECLARE(lv_font_unscii_16)\n")
    print(emit("pet_font_8", glyphs, 1, "lv_font_unscii_8", 9) + "\n")
    print(emit("pet_font_16", glyphs, 2, "lv_font_unscii_16", 17))


if __name__ == "__main__":
    main()
