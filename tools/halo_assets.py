"""Resources for the Halo library: fonts, one-color icons and color images — into Halo's formats, pixel for pixel.

Usage (from the repository root):
  $PY tools/halo_assets.py experiments/HaloFirst
Reads <sketch>/assets/halo.conf, writes <sketch>/src/halo_assets.h and .cpp. Previews — build/halo_assets/<sketch>/.

halo.conf — one line per resource (# — a comment; font paths are from tools/fonts, image paths from the sketch folder):
  font  NAME  FILE.ttf  SIZE_PX  SET…         # set: digits latin cyrillic punct, "your own letters" or codes 0xF004
                                              # (Font Awesome icons as a font: placed in a line of text, like letters)
                                              # variable font: @wght=500,ROND=100 — axes (opsz defaults to font size)
  icon  NAME  FILE.ttf  SIZE_PX  0xCODE       # an icon from a font (Font Awesome) → a mask, tinted when drawn
  mask  NAME  FILE.png  [WIDTH]               # a one-color icon from an image (its alpha is used)
  image NAME  FILE.png  [WIDTH]               # a color image

Why this way (and not SVG on the board): parsing curves and antialiasing them every frame is expensive. On a Mac,
FreeType and Pillow draw a letter or an icon at exactly the needed size, antialiased; the board is left to copy the
ready pixels.
Formats (lib/Halo/src/Halo.h):
  mask (letter, icon) — 4 bits per pixel, a row is (w+1)/2 bytes; each row has its first and last non-empty column;
  image — color × alpha in RGB565 (the display's byte order) + the same 4-bit alpha.
"""
import os
import re
import shlex
import sys
import urllib.request

import numpy as np
from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FONTS = os.path.join(ROOT, "tools/fonts")

SETS = {
    "digits": "0123456789",
    "latin": "".join(chr(c) for c in range(0x20, 0x7F)),
    "cyrillic": "АБВГДЕЁЖЗИЙКЛМНОПРСТУФХЦЧШЩЪЫЬЭЮЯабвгдеёжзийклмнопрстуфхцчшщъыьэюя",
    "punct": " .,:;!?-–—+−%°«»…·/()",
}


def q4(a):
    """0..255 → 0..15, rounded."""
    return np.clip((a.astype(np.int32) * 15 + 127) // 255, 0, 15).astype(np.uint8)


def pack4(a4):
    """Rows of (w+1)/2 bytes, the left pixel in the high 4 bits; and ext: each row's first/last non-empty column."""
    h, w = a4.shape
    pad = np.zeros((h, w + (w & 1)), np.uint8)
    pad[:, :w] = a4
    bits = (pad[:, 0::2] << 4) | pad[:, 1::2]
    ext = []
    for row in a4:
        nz = np.nonzero(row)[0]
        ext += [int(nz[0]), int(nz[-1])] if len(nz) else [1, 0]
    return bits.flatten().tolist(), ext


def render_glyph(font, ch):
    x0, y0, x1, y1 = font.getbbox(ch, anchor="ls")
    w, h = max(1, x1 - x0), max(1, y1 - y0)
    img = Image.new("L", (w, h), 0)
    ImageDraw.Draw(img).text((-x0, -y0), ch, font=font, fill=255, anchor="ls")
    return np.array(img), x0, y0


def trim(a):
    """Trim a mask's empty edges: (mask, x offset, y offset)."""
    ys, xs = np.nonzero(a)
    if not len(ys):
        return np.zeros((1, 1), np.uint8), 0, 0
    return a[ys.min():ys.max() + 1, xs.min():xs.max() + 1], int(xs.min()), int(ys.min())


class Out:
    def __init__(self):
        self.h, self.c = [], []

    def arr(self, ctype, name, data, per_line=24):
        lines = []
        for i in range(0, len(data), per_line):
            lines.append("  " + ", ".join(str(v) for v in data[i:i + per_line]) + ",")
        self.c.append(f"static const {ctype} {name}[] = {{\n" + "\n".join(lines) + "\n};")


# Fonts are not kept in git (tools/fonts/ is in .gitignore): no file — download it from the source (all are OFL)
GSF = "https://raw.githubusercontent.com/google/fonts/main/ofl/googlesansflex/"
KNOWN_FONTS = {
    "GoogleSansFlex.ttf": GSF + "GoogleSansFlex%5BROND%2Copsz%2Cslnt%2Cwdth%2Cwght%5D.ttf",
    "GoogleSansFlex-OFL.txt": GSF + "OFL.txt",
    "Montserrat-Medium.ttf": "https://raw.githubusercontent.com/JulietaUla/Montserrat/master/fonts/ttf/Montserrat-Medium.ttf",
    "Montserrat-SemiBold.ttf": "https://raw.githubusercontent.com/JulietaUla/Montserrat/master/fonts/ttf/Montserrat-SemiBold.ttf",
    "fa-solid-900.ttf": "https://raw.githubusercontent.com/FortAwesome/Font-Awesome/6.x/webfonts/fa-solid-900.ttf",
}


def font_path(name):
    path = os.path.join(FONTS, name)
    if not os.path.exists(path) and name in KNOWN_FONTS:
        os.makedirs(FONTS, exist_ok=True)
        print(f"  downloading {name}")
        urllib.request.urlretrieve(KNOWN_FONTS[name], path)
        if name == "GoogleSansFlex.ttf":
            urllib.request.urlretrieve(KNOWN_FONTS["GoogleSansFlex-OFL.txt"], os.path.join(FONTS, "GoogleSansFlex-OFL.txt"))
    return path


AXES = {"opsz": "Optical Size", "wdth": "Width", "wght": "Weight", "ROND": "Roundness", "slnt": "Slant"}


def set_axes(font, size, spec):
    """Variable font (Google Sans Flex): axes from a string "wght=500,ROND=100"; the optical size is the font size."""
    try:
        axes = font.get_variation_axes()
    except Exception:
        return
    want = {"opsz": size}
    for part in filter(None, spec.split(",")):
        k, v = part.split("=")
        want[k.strip()] = float(v)
    vals = []
    for a in axes:
        name = a["name"].decode() if isinstance(a["name"], bytes) else a["name"]
        tag = next((t for t, n in AXES.items() if n == name), None)
        v = want.get(tag, a["default"])
        vals.append(min(max(v, a["minimum"]), a["maximum"]))
    font.set_variation_by_axes(vals)


def do_font(out, name, path, size, chars, preview, axes=""):
    font = ImageFont.truetype(path, size)
    set_axes(font, size, axes)
    ascent, descent = font.getmetrics()
    line = ascent + descent
    codes = sorted(set(ord(c) for c in chars))
    bits, ext, glyphs, missing = [], [], [], []
    sheet = []
    for cp in codes:
        ch = chr(cp)
        if ch != " " and not font.getmask(ch).getbbox():
            missing.append(ch)
            continue
        a, x0, y0 = render_glyph(font, ch)
        a, tx, ty = trim(a)
        a4 = q4(a)
        b, e = pack4(a4)
        adv = int(round(font.getlength(ch)))
        glyphs.append((cp, a4.shape[1], a4.shape[0], x0 + tx, ascent + y0 + ty, adv, len(bits), len(ext)))
        bits += b
        ext += e
        sheet.append(a)
    out.arr("uint8_t", f"{name}_bits", bits)
    out.arr("uint8_t", f"{name}_ext", ext)
    out.c.append(f"static const uint32_t {name}_codes[] = {{{', '.join(str(g[0]) for g in glyphs)}}};")
    rows = [f"  {{{w}, {h}, {ox}, {oy}, {adv}, {name}_bits + {bo}, {name}_ext + {eo}}},"
            for cp, w, h, ox, oy, adv, bo, eo in glyphs]
    out.c.append(f"static const HaloMask {name}_glyphs[] = {{\n" + "\n".join(rows) + "\n};")
    out.c.append(f"const HaloFont {name} = {{{size}, {line}, {ascent}, {len(glyphs)}, {name}_codes, {name}_glyphs}};")
    out.h.append(f"extern const HaloFont {name};  // {os.path.basename(path)} {size} px, {len(glyphs)} glyphs, "
                 f"line {line}, baseline {ascent}")
    if missing:
        print(f"  {name}: glyphs missing from the font: {''.join(missing)}")
    # Preview: a strip of all the glyphs
    W = sum(a.shape[1] + 4 for a in sheet) + 4
    H = max((a.shape[0] for a in sheet), default=1) + 8
    im = Image.new("L", (min(W, 4000), H), 0)
    x = 4
    for a in sheet:
        if x + a.shape[1] > im.width:
            break
        im.paste(Image.fromarray(a), (x, 4))
        x += a.shape[1] + 4
    im.save(os.path.join(preview, f"font_{name}.png"))
    return len(bits) + len(ext) + len(glyphs) * 20


def mask_out(out, name, a, preview, note):
    a, _, _ = trim(a)
    a4 = q4(a)
    b, e = pack4(a4)
    out.arr("uint8_t", f"{name}_bits", b)
    out.arr("uint8_t", f"{name}_ext", e)
    out.c.append(f"const HaloMask {name} = {{{a4.shape[1]}, {a4.shape[0]}, 0, 0, {a4.shape[1]}, {name}_bits, {name}_ext}};")
    out.h.append(f"extern const HaloMask {name};  // {note}, {a4.shape[1]}×{a4.shape[0]}")
    Image.fromarray(a).save(os.path.join(preview, f"mask_{name}.png"))
    return len(b) + len(e)


def do_icon(out, name, path, size, code, preview):
    font = ImageFont.truetype(path, size)
    a, _, _ = render_glyph(font, chr(code))
    if not a.any():
        sys.exit(f"{name}: {os.path.basename(path)} has no icon {hex(code)}")
    return mask_out(out, name, a, preview, f"{os.path.basename(path)} {hex(code)} {size} px")


def load_png(path, width):
    im = Image.open(path).convert("RGBA")
    if width:
        im = im.resize((width, max(1, round(im.height * width / im.width))), Image.LANCZOS)
    return np.array(im)


def do_image(out, name, path, width, preview):
    rgba = load_png(path, width)
    a = rgba[:, :, 3]
    ys, xs = np.nonzero(a)
    rgba = rgba[ys.min():ys.max() + 1, xs.min():xs.max() + 1]
    a = rgba[:, :, 3].astype(np.float32) / 255
    rgb = rgba[:, :, :3].astype(np.float32) * a[:, :, None]  # color × alpha ("as on black")
    r = np.clip(np.round(rgb[:, :, 0] * 31 / 255), 0, 31).astype(np.uint16)
    g = np.clip(np.round(rgb[:, :, 1] * 63 / 255), 0, 63).astype(np.uint16)
    b = np.clip(np.round(rgb[:, :, 2] * 31 / 255), 0, 31).astype(np.uint16)
    px = (r << 11) | (g << 5) | b
    px = ((px & 0xFF) << 8) | (px >> 8)  # display byte order: high byte first
    a4 = q4(rgba[:, :, 3])
    px[a4 == 0] = 0
    bits, ext = pack4(a4)
    h, w = a4.shape
    out.arr("uint16_t", f"{name}_px", px.flatten().tolist(), 16)
    out.arr("uint8_t", f"{name}_alpha", bits)
    out.arr("uint8_t", f"{name}_ext", ext)
    out.c.append(f"const HaloImage {name} = {{{w}, {h}, {name}_px, {name}_alpha, {name}_ext}};")
    out.h.append(f"extern const HaloImage {name};  // {os.path.basename(path)}, {w}×{h}")
    Image.fromarray(rgba).save(os.path.join(preview, f"image_{name}.png"))
    return w * h * 2 + len(bits) + len(ext)


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    sketch = os.path.abspath(sys.argv[1])
    conf = os.path.join(sketch, "assets/halo.conf")
    preview = os.path.join(ROOT, "build/halo_assets", os.path.basename(sketch))
    os.makedirs(preview, exist_ok=True)
    out = Out()
    total = 0
    for raw in open(conf, encoding="utf-8"):
        p = shlex.split(raw, comments=True)  # # — a comment (inside quotes — an ordinary character)
        if not p:
            continue
        kind, name = p[0], p[1]
        if kind == "font":
            chars, axes = "", ""
            for s in p[4:]:
                if s.startswith("@"):
                    axes = s[1:]
                else:
                    chars += chr(int(s, 16)) if re.fullmatch(r"0x[0-9a-fA-F]+", s) else SETS.get(s, s)
            n = do_font(out, name, font_path(p[2]), int(p[3]), chars, preview, axes)
        elif kind == "icon":
            n = do_icon(out, name, font_path(p[2]), int(p[3]), int(p[4], 16), preview)
        elif kind == "mask":
            a = load_png(os.path.join(sketch, p[2]), int(p[3]) if len(p) > 3 else 0)[:, :, 3]
            n = mask_out(out, name, a, preview, os.path.basename(p[2]))
        elif kind == "image":
            n = do_image(out, name, os.path.join(sketch, p[2]), int(p[3]) if len(p) > 3 else 0, preview)
        else:
            sys.exit(f"unrecognized line: {raw}")
        total += n
        print(f"  {kind:5} {name:14} {n / 1024:6.1f} KB")
    src = os.path.join(sketch, "src")
    os.makedirs(src, exist_ok=True)
    head = "// Generated by tools/halo_assets.py from assets/halo.conf — do not edit by hand.\n"
    with open(os.path.join(src, "halo_assets.h"), "w") as f:
        f.write(head + "#pragma once\n#include <Halo.h>\n\n" + "\n".join(out.h) + "\n")
    with open(os.path.join(src, "halo_assets.cpp"), "w") as f:
        f.write(head + '#include "halo_assets.h"\n\n' + "\n\n".join(out.c) + "\n")
    print(f"total {total / 1024:.0f} KB in flash → {os.path.relpath(src, ROOT)}/halo_assets.*, previews — "
          f"{os.path.relpath(preview, ROOT)}/")


if __name__ == "__main__":
    main()
