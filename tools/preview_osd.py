#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""本地预览 OSD 版式：解析 main/osd_font.h，把「加载中 / 故障 / 一切正常 / 正常播放」
四种状态叠加到真实视频帧上，检查字模清晰、文本不超界、区域互不遮挡。

与固件 main/osd.c 的布局保持一致：
  底部 26px 频道条 / 居中 28px 状态横幅 / 右上角电池电量
输出: tools/osd_preview.png（4 张 240x240 画面纵向拼图，2 倍放大）
"""
import os
import re
from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
FONT_H = os.path.join(ROOT, "main", "osd_font.h")
FRAME = r"D:/Documents/WorkBuddy/2026-11-23-17-21-32/tv_frame_check.jpg"
OUT = os.path.join(HERE, "osd_preview.png")

W = H = 240
BAR_H = 26
BANNER_H = 28
PAD = 4
GLYPH_H = 16
COL_WHITE = (255, 255, 255)
COL_YELLOW = (255, 224, 0)
COL_RED = (248, 0, 0)
COL_GREEN = (0, 224, 0)
COL_GREY = (132, 132, 132)

STATES = [
    ("加载中（一直显示）", "[加载中] 连接WiFi...", COL_YELLOW, "[央视频]-CCTV1综合", 87, False),
    ("故障（一直显示）", "[故障] 无信号 换台 12s", COL_RED, "[香港]-凤凰资讯", 12, False),
    ("一切正常（5 秒）", "一切正常 电量87%", COL_GREEN, "[卫视]-东方卫视", 87, False),
    ("正常播放（仅底部条）", None, None, "[广东]-大湾区卫视（海外版）", 87, True),
]


def parse_font(path):
    text = open(path, encoding="utf-8").read()
    glyphs = {}
    for m in re.finditer(r"\{0x([0-9A-Fa-f]{4,6}),(\d+),\{([^}]*)\}\}", text):
        glyphs[int(m.group(1), 16)] = (
            int(m.group(2)), bytes(int(x, 16) for x in m.group(3).split(","))
        )
    return glyphs


def text_width(text, glyphs):
    x = 0
    for ch in text:
        g = glyphs.get(ord(ch)) or glyphs.get(ord("?"))
        if g:
            x += g[0] + 1
    return max(0, x - 1)


def dim(img, box):
    region = img.crop(box).convert("RGBA")
    overlay = Image.new("RGBA", (box[2] - box[0], box[3] - box[1]), (0, 0, 0, 128))
    img.paste(Image.alpha_composite(region, overlay).convert("RGB"), (box[0], box[1]))


def draw_text(img, x, y, text, color, glyphs):
    px = img.load()
    for ch in text:
        g = glyphs.get(ord(ch)) or glyphs.get(ord("?"))
        if not g:
            continue
        gw, bits = g
        if x + gw > W - 2:
            return x, True
        for row in range(GLYPH_H):
            line = (bits[row * 2] << 8) | bits[row * 2 + 1]
            for col in range(gw):
                if line & (0x8000 >> col) and 0 <= x + col < W and 0 <= y + row < H:
                    px[x + col, y + row] = color
        x += gw + 1
    return x, False


def draw_battery(img, pct, charging, glyphs):
    txt = ("--%" if pct < 0 else "%d%%" % pct)
    tw = text_width(txt, glyphs) + (9 if charging else 0)
    box_w = 20 + 3 + tw + 8
    x0 = W - 2 - box_w
    dim(img, (x0, 2, W - 2, 20))
    d = ImageDraw.Draw(img)
    bx, by = x0 + 4, 7
    d.rectangle((bx, by, bx + 17, by + 9), outline=COL_WHITE)
    d.rectangle((bx + 18, by + 3, bx + 19, by + 6), fill=COL_WHITE)
    color = COL_GREY if pct < 0 else (COL_RED if pct <= 20 else (COL_YELLOW if charging else COL_GREEN))
    inner = 0 if pct < 0 else 16 * pct // 100
    if inner:
        d.rectangle((bx + 1, by + 1, bx + inner, by + 8), fill=color)
    draw_text(img, bx + 23, 4, txt, COL_WHITE, glyphs)
    if charging:
        draw_text(img, bx + 23 + text_width(txt, glyphs) + 1, 4, "+", COL_YELLOW, glyphs)


def render(base, banner, color, chan, pct, charging, glyphs):
    img = base.copy()
    notes = []

    # 底部频道条
    dim(img, (0, H - BAR_H, W, H))
    _, cut = draw_text(img, PAD, H - BAR_H + (BAR_H - GLYPH_H) // 2, chan, COL_WHITE, glyphs)
    notes.append("频道条 %dpx 截断=%s" % (text_width(chan, glyphs), cut))

    # 居中状态横幅
    if banner:
        tw = text_width(banner, glyphs)
        bw = min(tw + 16, W - 8)
        x0 = (W - bw) // 2
        y0 = max(24, (H - BANNER_H) // 2 - 10)
        dim(img, (x0, y0, x0 + bw, y0 + BANNER_H))
        _, cut = draw_text(img, x0 + 8, y0 + (BANNER_H - GLYPH_H) // 2, banner, color, glyphs)
        notes.append("横幅 %dpx 截断=%s" % (tw, cut))

    draw_battery(img, pct, charging, glyphs)
    return img, notes


def main():
    glyphs = parse_font(FONT_H)
    print("字模数:", len(glyphs))
    if os.path.exists(FRAME):
        base = Image.open(FRAME).convert("RGB").resize((W, H))
    else:
        print("缺少底图 %s，用灰底替代" % FRAME)
        base = Image.new("RGB", (W, H), (110, 130, 150))

    scale = 2
    panels = []
    for title, banner, color, chan, pct, charging in STATES:
        img, notes = render(base, banner, color, chan, pct, charging, glyphs)
        big = img.resize((W * scale, H * scale), Image.NEAREST)
        ImageDraw.Draw(big).text((8, 8), title, fill=COL_YELLOW)
        panels.append(big)
        print("  %-22s %s" % (title, " | ".join(notes)))

    sheet = Image.new("RGB", (W * scale, H * scale * len(panels)), (20, 20, 20))
    for i, p in enumerate(panels):
        sheet.paste(p, (0, i * H * scale))
    sheet.save(OUT)
    print("预览已保存:", OUT)


if __name__ == "__main__":
    main()
