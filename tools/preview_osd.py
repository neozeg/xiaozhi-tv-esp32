#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""本地预览 OSD 效果：解析 main/osd_font.h，把几种代表性文字叠加到真实视频帧上。

用于烧录前确认点阵字模清晰、最宽文本不被截断、位置合适。
输出: tools/osd_preview.png
"""
import os
import re
import sys
from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
FONT_H = os.path.join(ROOT, "main", "osd_font.h")
FRAME = r"D:/Documents/WorkBuddy/2026-11-23-17-21-32/tv_frame_check.jpg"
OUT = os.path.join(HERE, "osd_preview.png")

SAMPLES = [
    "[央视频]-CCTV1综合",
    "[广东]-大湾区卫视（海外版）",   # 最宽的一条
    "[香港]-凤凰资讯",
    "[少儿]-嘉佳卡通",
]

BAR_H = 26
PAD = 4
GLYPH_H = 16


def parse_font(path):
    text = open(path, encoding="utf-8").read()
    glyphs = {}
    for m in re.finditer(r"\{0x([0-9A-Fa-f]{4,6}),(\d+),\{([^}]*)\}\}", text):
        cp = int(m.group(1), 16)
        w = int(m.group(2))
        bits = bytes(int(x, 16) for x in m.group(3).split(","))
        glyphs[cp] = (w, bits)
    return glyphs


def draw_osd(img, text, glyphs):
    w, h = img.size
    bar_y = h - BAR_H
    # 50% 黑底
    region = img.crop((0, bar_y, w, h)).convert("RGBA")
    overlay = Image.new("RGBA", (w, BAR_H), (0, 0, 0, 128))
    img.paste(Image.alpha_composite(region, overlay).convert("RGB"), (0, bar_y))
    px = img.load()

    x = PAD
    ty = bar_y + (BAR_H - GLYPH_H) // 2
    truncated = False
    for ch in text:
        g = glyphs.get(ord(ch))
        if g is None:
            g = glyphs.get(ord("?"))
        if g is None:
            continue
        gw, bits = g
        if x + gw > w - PAD:
            truncated = True
            break
        for row in range(GLYPH_H):
            line = (bits[row * 2] << 8) | bits[row * 2 + 1]
            for col in range(gw):
                if line & (0x8000 >> col):
                    xx, yy = x + col, ty + row
                    if 0 <= xx < w and 0 <= yy < h:
                        px[xx, yy] = (255, 255, 255)
        x += gw + 1
    return x, truncated


def main():
    glyphs = parse_font(FONT_H)
    print("字模数:", len(glyphs))
    if not os.path.exists(FRAME):
        print("缺少底图 %s，用灰底替代" % FRAME)
        base = Image.new("RGB", (240, 240), (110, 130, 150))
    else:
        base = Image.open(FRAME).convert("RGB").resize((240, 240))

    scale = 2
    panels = []
    for s in SAMPLES:
        img = base.copy()
        width, truncated = draw_osd(img, s, glyphs)
        print("  %-28s 文字宽度=%3d px  截断=%s" % (s, width, truncated))
        img = img.resize((240 * scale, 240 * scale), Image.NEAREST)
        d = ImageDraw.Draw(img)
        d.text((8, 8), s, fill=(255, 255, 0))
        panels.append(img)

    sheet = Image.new("RGB", (240 * scale, 240 * scale * len(panels)), (20, 20, 20))
    for i, p in enumerate(panels):
        sheet.paste(p, (0, i * 240 * scale))
    sheet.save(OUT)
    print("预览已保存:", OUT)


if __name__ == "__main__":
    sys.exit(main())
