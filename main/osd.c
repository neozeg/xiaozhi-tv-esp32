/**
 * 频道 OSD：切换频道时在画面底部叠加「[频道组]-[频道名]」，3 秒后自动消失。
 *
 * 纯电视版没有 LVGL / 字库，这里用 tools/gen_osd_font.py 生成的精简点阵字库
 * （覆盖服务端全部频道名 + 组名，约 53KB flash），运行时只做位图拷贝，开销极小。
 * 帧缓冲每帧都会被 JPEG 解码覆盖，所以到期后停止绘制，OSD 自然消失，无需清屏。
 */
#include <stdio.h>
#include <string.h>
#include "esp_timer.h"
#include "osd.h"
#include "osd_font.h"

#define OSD_DURATION_MS  3000
#define OSD_BAR_H        26      /* 底部信息条高度 */
#define OSD_PAD          4       /* 左右 / 上下留白 */
#define OSD_TEXT_WHITE   0xFFFF  /* RGB565 白色（BE/LE 相同） */

static char     s_osd_text[96];
static uint32_t s_osd_until_ms = 0;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

void osd_show(const char* text)
{
    snprintf(s_osd_text, sizeof(s_osd_text), "%s", text ? text : "");
    s_osd_until_ms = now_ms() + OSD_DURATION_MS;
}

/* UTF-8 -> Unicode 码点，指针前进；非法字节回退为 '?' */
static uint32_t utf8_next(const char** pp)
{
    const unsigned char* s = (const unsigned char*)*pp;
    if (!s[0]) return 0;
    if (s[0] < 0x80) { *pp += 1; return s[0]; }
    if ((s[0] & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
        *pp += 2;
        return ((uint32_t)(s[0] & 0x1F) << 6) | (s[1] & 0x3F);
    }
    if ((s[0] & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        *pp += 3;
        return ((uint32_t)(s[0] & 0x0F) << 12) |
               ((uint32_t)(s[1] & 0x3F) << 6) | (s[2] & 0x3F);
    }
    if ((s[0] & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 &&
        (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) {
        *pp += 4;
        return ((uint32_t)(s[0] & 0x07) << 18) |
               ((uint32_t)(s[1] & 0x3F) << 12) |
               ((uint32_t)(s[2] & 0x3F) << 6) | (s[3] & 0x3F);
    }
    *pp += 1;
    return '?';
}

/* 字库按码点升序，二分查找 */
static const osd_glyph_t* find_glyph(uint32_t cp)
{
    int lo = 0, hi = OSD_GLYPH_COUNT - 1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        uint32_t c = OSD_GLYPHS[mid].cp;
        if (c == cp) return &OSD_GLYPHS[mid];
        if (c < cp) lo = mid + 1; else hi = mid - 1;
    }
    return NULL;
}

static inline void put_white(uint8_t* fb, int w, int h, int x, int y)
{
    if (x < 0 || x >= w || y < 0 || y >= h) return;
    int i = (y * w + x) * 2;
    fb[i]     = (uint8_t)(OSD_TEXT_WHITE >> 8);
    fb[i + 1] = (uint8_t)(OSD_TEXT_WHITE & 0xFF);
}

void osd_render(uint8_t* fb, int w, int h)
{
    /* 用有符号差判断，兼容 uint32 回绕 */
    if ((int32_t)(now_ms() - s_osd_until_ms) >= 0) return;
    if (!s_osd_text[0]) return;

    int bar_y = h - OSD_BAR_H;
    if (bar_y < 0) bar_y = 0;

    /* 底部半透明黑条：RGB565_BE 读回，各通道减半 */
    for (int y = bar_y; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int i = (y * w + x) * 2;
            uint16_t px = ((uint16_t)fb[i] << 8) | fb[i + 1];
            uint16_t r = (px >> 11) & 0x1F;
            uint16_t g = (px >> 5)  & 0x3F;
            uint16_t b = px & 0x1F;
            uint16_t out = (uint16_t)(((r >> 1) << 11) | ((g >> 1) << 5) | (b >> 1));
            fb[i]     = (uint8_t)(out >> 8);
            fb[i + 1] = (uint8_t)(out & 0xFF);
        }
    }

    /* 白字叠加，逐字符 UTF-8 解码 */
    int x = OSD_PAD;
    int ty = bar_y + (OSD_BAR_H - OSD_GLYPH_H) / 2;
    const char* p = s_osd_text;
    while (*p) {
        uint32_t cp = utf8_next(&p);
        if (!cp) break;
        const osd_glyph_t* gl = find_glyph(cp);
        if (!gl) gl = find_glyph('?');
        if (!gl) continue;
        if (x + gl->w > w - OSD_PAD) break;   /* 超宽则截断，避免越界 */
        for (int row = 0; row < OSD_GLYPH_H; row++) {
            uint16_t line = ((uint16_t)gl->bits[row * 2] << 8) | gl->bits[row * 2 + 1];
            if (!line) continue;
            for (int col = 0; col < gl->w; col++) {
                if (line & (0x8000u >> col)) put_white(fb, w, h, x + col, ty + row);
            }
        }
        x += gl->w + 1;   /* 1px 字间距 */
    }
}
