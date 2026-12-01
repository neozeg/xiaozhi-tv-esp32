#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成纯电视版 OSD 精简点阵字库 -> main/osd_font.h

字符集优先取自电视转码服务端 /api/channels?full=1 的全部频道名 + 组名
（覆盖未来调大 MAX_DEVICE_CHANNELS 的情况），失败时回退 tools/osd_chars.txt。

字模规格：16 行高；全角 16 列 / 半角 8 列；每行 2 字节，bit15 = 最左列。
数据来源：Windows 黑体 simhei.ttf，用 Pillow 渲染后二值化。
"""
import argparse
import json
import os
import sys
import unicodedata
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
GLYPH_H = 16
THRESHOLD = 110

# 状态提示横幅 / 电量提示用到的固定字符。
# 这些字不一定出现在频道名里，必须显式加入，否则烧录后会显示成 "?"。
EXTRA_CHARS = (
    "加载中连接读取频道列表缓冲画面正在重故障断开失败试卡住解码无信号换台一切常电量"
    "充网络服器请已等待秒静音恢复启动就绪完成检测百分比"
    "上下一组音量加减前后跳转动作键长按短"
    "升级功址错误"   # OTA 提示: [OTA] 升级中/成功/失败/正在重启
)


def fetch_chars(base_url):
    # 显式禁用代理，避免 Windows 上的 HTTP_PROXY 导致 502
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    with opener.open(base_url.rstrip("/") + "/api/channels?full=1", timeout=15) as resp:
        data = json.load(resp)
    chars = set()
    for c in data.get("channels", []):
        chars |= set(c.get("name", ""))
        chars |= set(c.get("group", ""))
    return chars


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--url", default="http://192.168.6.212:1906")
    ap.add_argument("--font", default="C:/Windows/Fonts/simhei.ttf")
    ap.add_argument("--out", default=os.path.join(ROOT, "main", "osd_font.h"))
    ap.add_argument("--chars", default=os.path.join(HERE, "osd_chars.txt"))
    args = ap.parse_args()

    # 基础 ASCII + OSD 固定符号，保证即使离线也能显示数字/字母
    chars = {chr(cp) for cp in range(0x20, 0x7F)}
    chars |= set("[]-?·")
    chars |= set(EXTRA_CHARS)
    try:
        chars |= fetch_chars(args.url)
        with open(args.chars, "w", encoding="utf-8") as f:
            f.write("".join(sorted(chars, key=ord)))
        print("字符集来源: 服务端 full 列表")
    except Exception as exc:
        print("服务端不可用 (%s)，回退本地字符集" % exc)
        if os.path.exists(args.chars):
            chars |= set(open(args.chars, encoding="utf-8").read())
        else:
            print("警告: 无本地字符集缓存，字库将只包含 ASCII", file=sys.stderr)

    try:
        from PIL import Image, ImageDraw, ImageFont
        font = ImageFont.truetype(args.font, GLYPH_H)
    except Exception as exc:
        print("字体加载失败: %s" % exc, file=sys.stderr)
        return 1

    try:
        resample = Image.Resampling.LANCZOS
    except AttributeError:
        resample = Image.LANCZOS

    glyphs = []
    for ch in sorted(chars, key=ord):
        cp = ord(ch)
        if cp < 0x20:
            continue
        wide = unicodedata.east_asian_width(ch) in ("W", "F")
        w = 16 if wide else 8

        canvas = Image.new("L", (64, 32), 0)
        ImageDraw.Draw(canvas).text((4, 4), ch, font=font, fill=255)
        bits = bytearray(32)
        bbox = canvas.getbbox()          # 非黑区域
        if bbox:
            crop = canvas.crop(bbox)
            cw, chh = crop.size
            # 不放大：旧版用 min(w/cw, H/chh) 会把 '.' 这种 2x2 的小标点
            # 拉成 8x8 实心方块（加载中省略号看起来像三个色块）。
            scale = min(w / cw, GLYPH_H / chh, 1.0)
            nw = max(1, int(round(cw * scale)))
            nh = max(1, int(round(chh * scale)))
            small = crop.resize((nw, nh), resample)
            glyph = Image.new("L", (w, GLYPH_H), 0)
            # 句读类小标点贴基线，其余居中
            oy = (GLYPH_H - nh - 2) if ch in ".,:;" else (GLYPH_H - nh) // 2
            if oy < 0: oy = 0
            glyph.paste(small, ((w - nw) // 2, oy))
            px = glyph.load()
            for y in range(GLYPH_H):
                row = 0
                for x in range(w):
                    if px[x, y] >= THRESHOLD:
                        row |= 0x8000 >> x
                bits[y * 2] = (row >> 8) & 0xFF
                bits[y * 2 + 1] = row & 0xFF
        glyphs.append((cp, w, bytes(bits)))

    os.makedirs(os.path.dirname(args.out), exist_ok=True)
    with open(args.out, "w", encoding="utf-8", newline="\n") as f:
        f.write("/* 自动生成，请勿手工编辑。\n")
        f.write(" * 生成脚本: tools/gen_osd_font.py\n")
        f.write(" * 字符集: %d 个 (服务端 /api/channels?full=1 的频道名+组名 + 基础 ASCII)\n" % len(glyphs))
        f.write(" * 字模: 16 行高, 全角16列/半角8列, 每行2字节, bit15=最左列\n")
        f.write(" */\n#ifndef OSD_FONT_H\n#define OSD_FONT_H\n#include <stdint.h>\n\n")
        f.write("#define OSD_GLYPH_H %d\n" % GLYPH_H)
        f.write("#define OSD_GLYPH_COUNT %d\n\n" % len(glyphs))
        f.write("typedef struct {\n"
                "    uint32_t cp;        /* Unicode 码点, 按升序排列便于二分查找 */\n"
                "    uint8_t  w;         /* 有效列宽: 8 或 16 */\n"
                "    uint8_t  bits[32];  /* 16 行 x 2 字节 */\n"
                "} osd_glyph_t;\n\n")
        f.write("static const osd_glyph_t OSD_GLYPHS[OSD_GLYPH_COUNT] = {\n")
        for cp, w, bits in glyphs:
            f.write("    {0x%04X,%d,{%s}},\n" % (
                cp, w, ",".join("0x%02X" % b for b in bits)))
        f.write("};\n\n#endif /* OSD_FONT_H */\n")

    print("字符数: %d" % len(glyphs))
    print("字模体积: %d 字节 (flash .rodata)" % (len(glyphs) * 40))
    print("输出: %s (%d 字节)" % (args.out, os.path.getsize(args.out)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
