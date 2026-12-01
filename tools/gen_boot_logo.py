# -*- coding: utf-8 -*-
"""生成开机画面 boot_logo.h（240x240 RGB565 大端字节序，直刷 ST7789）。
用法: python gen_boot_logo.py
输出: ../main/boot_logo.h  +  boot_logo_preview.png
"""
from PIL import Image, ImageDraw, ImageFont
import struct

W = H = 240

BG_TOP = (18, 24, 38)
BG_BOT = (36, 20, 52)      # 深蓝->深紫渐变
ACCENT = (0, 200, 255)     # 青
ACCENT2 = (255, 140, 0)    # 橙（天线）

img = Image.new("RGB", (W, H), BG_TOP)
d = ImageDraw.Draw(img)

# 竖直渐变背景
for y in range(H):
    t = y / (H - 1)
    c = tuple(int(a + (b - a) * t) for a, b in zip(BG_TOP, BG_BOT))
    d.line([(0, y), (W, y)], fill=c)

# TV 图标：圆角矩形屏幕 + 底座 + 两根天线
cx, cy, sw, sh = 120, 100, 132, 92
# 天线
d.line([(cx - 34, cy - sh // 2 - 4), (cx - 6, cy - sh // 2 - 40)], fill=ACCENT2, width=7)
d.line([(cx + 34, cy - sh // 2 - 4), (cx + 6, cy - sh // 2 - 40)], fill=ACCENT2, width=7)
for x, y in ((cx - 34, cy - sh // 2 - 4), (cx + 34, cy - sh // 2 - 4)):
    d.ellipse([x - 7, y - 7, x + 7, y + 7], fill=ACCENT2)
# 机身
d.rounded_rectangle([cx - sw // 2, cy - sh // 2, cx + sw // 2, cy + sh // 2],
                    radius=14, outline=ACCENT, width=4, fill=(10, 14, 24))
# 屏幕内部微光
d.rounded_rectangle([cx - sw // 2 + 10, cy - sh // 2 + 10, cx + sw // 2 - 10, cy + sh // 2 - 10],
                    radius=8, fill=(16, 34, 52))
d.ellipse([cx + 18, cy - 22, cx + 44, cy + 4], fill=(0, 120, 170))   # 装饰光斑
d.ellipse([cx - 40, cy + 2, cx - 4, cy + 30], fill=(0, 90, 130))

# 文字
f_big = ImageFont.truetype("C:/Windows/Fonts/msyh.ttc", 34)
f_small = ImageFont.truetype("C:/Windows/Fonts/msyh.ttc", 16)
t = "小智电视"
tw = d.textlength(t, font=f_big)
d.text(((W - tw) / 2, 168), t, font=f_big, fill=(240, 244, 255))
v = "v10"
vw = d.textlength(v, font=f_small)
d.text(((W - vw) / 2, 212), v, font=f_small, fill=ACCENT)

img.save("boot_logo_preview.png")

# RGB565 大端（高字节在前）
px = img.load()
barr = bytearray()
for y in range(H):
    for x in range(W):
        r, g, b = px[x, y]
        v565 = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)
        barr += struct.pack(">H", v565)

lines = []
lines.append("// 自动生成：tools/gen_boot_logo.py，请勿手改。240x240 RGB565 大端，直刷 ST7789。")
lines.append("#pragma once")
lines.append("#include <stdint.h>")
lines.append("#define BOOT_LOGO_W 240")
lines.append("#define BOOT_LOGO_H 240")
lines.append("static const uint8_t s_boot_logo[BOOT_LOGO_W * BOOT_LOGO_H * 2] = {")
for i in range(0, len(barr), 16):
    lines.append("    " + ",".join("0x%02x" % b for b in barr[i:i + 16]) + ",")
lines.append("};")

with open("../main/boot_logo.h", "w", encoding="utf-8") as f:
    f.write("\n".join(lines) + "\n")
print("生成完成: main/boot_logo.h (%d bytes) + boot_logo_preview.png" % len(barr))
