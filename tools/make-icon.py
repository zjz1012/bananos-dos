#!/usr/bin/env python3
"""Draw the Bananos-DOS icon (256x256) and its 32x32 tile copy.

  python3 tools/make-icon.py
Writes app/assets/icon-256.png and app/assets/icon.png.  The lettering reuses the Spleen 8x16
bitmap the emulator draws its own menus with (third_party/spleen/spleen_ascii_8x16.h).
"""
import os
import re

from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
FONT_H = os.path.join(ROOT, "third_party", "spleen", "spleen_ascii_8x16.h")


def load_spleen():
    text = open(FONT_H, encoding="utf-8").read()
    glyphs = []
    for m in re.finditer(r"\{((?:0x[0-9a-fA-F]{2},\s*){15}0x[0-9a-fA-F]{2})\}", text):
        glyphs.append([int(v, 16) for v in re.findall(r"0x[0-9a-fA-F]{2}", m.group(1))])
    if len(glyphs) < 95:
        raise SystemExit("spleen font parse failed: %d glyphs" % len(glyphs))
    return glyphs


def blend(c1, c2, t):
    return tuple(int(round(a + (b - a) * t)) for a, b in zip(c1, c2))


def draw_text(dr, glyphs, text, x, y, scale, color):
    for ch in text:
        g = glyphs[max(0, min(94, ord(ch) - 0x20))]
        for row in range(16):
            bits = g[row]
            if not bits:
                continue
            for col in range(8):
                if bits & (0x80 >> col):
                    x0 = x + col * scale
                    y0 = y + row * scale
                    dr.rectangle([x0, y0, x0 + scale - 1, y0 + scale - 1], fill=color)
        x += 8 * scale
    return x


def main():
    W = H = 256
    card = Image.new("L", (W, H), 0)
    ImageDraw.Draw(card).rounded_rectangle([4, 4, W - 5, H - 5], radius=46, fill=255)
    top, bot = (8, 16, 30), (16, 38, 62)
    bg = Image.new("RGB", (W, H), (0, 0, 0))
    bp = bg.load()
    for y in range(H):
        c = blend(top, bot, y / (H - 1))
        for x in range(W):
            bp[x, y] = c
    out = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    out.paste(bg.convert("RGBA"), (0, 0), card)
    dr = ImageDraw.Draw(out)
    dr.rounded_rectangle([4, 4, W - 5, H - 5], radius=46, outline=(58, 104, 148, 255), width=3)

    # monitor bezel
    dr.rounded_rectangle([20, 40, 236, 196], radius=18, fill=(24, 40, 58), outline=(70, 104, 140), width=4)
    # screen: dark CRT gradient with scanlines
    sx0, sy0, sx1, sy1 = 34, 54, 222, 172
    for y in range(sy0, sy1 + 1):
        t = (y - sy0) / (sy1 - sy0)
        c = blend((4, 14, 16), (12, 44, 46), t)
        if (y - sy0) % 4 == 2:
            c = tuple(max(0, v - 5) for v in c)
        dr.line([sx0, y, sx1, y], fill=c)
    dr.rectangle([sx0, sy0, sx1, sy1], outline=(44, 74, 88), width=2)

    glyphs = load_spleen()
    # a DOS prompt line above the big letters, like the screen of a booted machine
    draw_text(dr, glyphs, "C:\\>", sx1 - 4 - 4 * 8 * 2, sy0 + 6, 2, (110, 226, 138))
    text = "DOS"
    scale = 4
    tw = len(text) * 8 * scale
    tx = (W - tw) // 2
    ty = sy0 + (sy1 - sy0 - 16 * scale) // 2 + 8
    draw_text(dr, glyphs, text, tx + 3, ty + 3, scale, (10, 58, 34))
    draw_text(dr, glyphs, text, tx, ty, scale, (126, 240, 150))
    # blinking cursor block after the big letters
    dr.rectangle([tx + tw + 6, ty + 16 * scale - 14, tx + tw + 6 + 12, ty + 16 * scale], fill=(126, 240, 150))
    # power LED on the bezel
    dr.ellipse([214, 180, 224, 190], fill=(224, 120, 78))
    dr.ellipse([217, 182, 220, 185], fill=(255, 200, 170))

    # pixel keyboard along the bottom
    ky = 208
    key_fill, key_edge = (40, 60, 84), (74, 104, 136)
    rows = [
        [10] * 12,
        [10] * 12,
        [10, 10, 10, 58, 10, 10, 10],
    ]
    for r, widths in enumerate(rows):
        y = ky + r * 13
        total = sum(widths) + 3 * (len(widths) - 1)
        x = (W - total) // 2
        for w in widths:
            dr.rounded_rectangle([x, y, x + w, y + 9], radius=2, fill=key_fill, outline=key_edge)
            x += w + 3

    os.makedirs(os.path.join(ROOT, "app", "assets"), exist_ok=True)
    out.save(os.path.join(ROOT, "app", "assets", "icon-256.png"))
    out.resize((32, 32), Image.LANCZOS).save(os.path.join(ROOT, "app", "assets", "icon.png"))
    print("wrote app/assets/icon-256.png and app/assets/icon.png")


if __name__ == "__main__":
    main()
