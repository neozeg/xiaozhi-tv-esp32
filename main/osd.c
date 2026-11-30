/**
 * OSD 叠加层：底部频道条 + 居中状态横幅 + 左上角动作提示 + 右上角电池电量。
 *
 * 关键设计：
 *  - 纯电视版没有 LVGL，帧缓冲每帧被 JPEG 解码覆盖；OSD 只在渲染时叠加。
 *  - 但「加载中 / 故障」时根本没有新帧，若只在解码后渲染就永远画不出来。
 *    因此 tv.c 保存一份干净的 base 帧缓冲，无帧时由 osd_task 从 base 恢复后
 *    重新叠加 OSD 并刷屏（osd_need_refresh 控制节奏），画面不会因反复叠加变脏。
 *  - 状态变化由独立 state 锁保护，渲染时先取快照再绘制，不阻塞换台/按键任务。
 *  - 所有 RGB565 读写都按大端(BE)：读回 ((fb[i]<<8)|fb[i+1])。
 */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "osd.h"
#include "osd_font.h"

#define OSD_CHANNEL_MS    3000   /* 底部频道条 3 秒 */
#define OSD_ACTION_MS     1800   /* 左上角动作提示 1.8 秒 */
#define OSD_ACTION_MAX_X  158    /* 动作条右边界，避开右上角电量 */
#define OSD_OK_MS         5000   /* 保留给二次开发，v9 起固件不再设置 OK 横幅 */
#define OSD_REFRESH_MS    200    /* 无帧时的补刷周期 */
#define OSD_NO_FRAME_MS   350    /* 视频超过此时长没出帧，交给 osd_task 补刷 */
#define OSD_BAR_H         26     /* 底部频道条高度 */
#define OSD_BANNER_H      28     /* 居中状态横幅高度 */
#define OSD_PAD           4

#ifndef OSD_BATTERY_ALWAYS_ON
#define OSD_BATTERY_ALWAYS_ON 1  /* 1=右上角电量常驻；0=只随状态提示显示 */
#endif

#define COL_WHITE   0xFFFF
#define COL_YELLOW  0xFFE0
#define COL_RED     0xF800
#define COL_GREEN   0x07E0
#define COL_GREY    0x8410
#define COL_CYAN    0x07FF

static SemaphoreHandle_t s_state_mux = NULL;
static SemaphoreHandle_t s_frame_mux = NULL;

/* --- 受 s_state_mux 保护的状态 --- */
static char          s_chan_text[96];
static uint32_t      s_chan_until;
static char          s_action_text[96];
static uint32_t      s_action_until;
static char          s_status_text[96];
static osd_status_t  s_status = OSD_ST_NONE;
static uint32_t      s_status_until;   /* 仅 OK 有效 */
static uint32_t      s_status_since;   /* ERROR 计时起点 */
static int           s_battery = -1;   /* -1 = ADC 尚未读到有效值 */
static bool          s_charging = false;

/* 仅 osd_task 调用 need_refresh，无需加锁 */
static uint32_t      s_last_refresh;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

void osd_init(void)
{
    s_state_mux = xSemaphoreCreateMutex();
    s_frame_mux = xSemaphoreCreateMutex();
    s_chan_text[0] = 0;
    s_action_text[0] = 0;
    s_action_until = 0;
    s_status_text[0] = 0;
}

void osd_frame_enter(void)
{
    if (s_frame_mux) xSemaphoreTake(s_frame_mux, portMAX_DELAY);
}

void osd_frame_leave(void)
{
    if (s_frame_mux) xSemaphoreGive(s_frame_mux);
}

osd_status_t osd_get_status(void)
{
    osd_status_t st;
    if (!s_state_mux) return OSD_ST_NONE;
    xSemaphoreTake(s_state_mux, portMAX_DELAY);
    st = s_status;
    xSemaphoreGive(s_state_mux);
    return st;
}

void osd_set_status(osd_status_t st, const char* text)
{
    if (!s_state_mux) return;
    xSemaphoreTake(s_state_mux, portMAX_DELAY);
    char buf[96];
    snprintf(buf, sizeof(buf), "%s", text ? text : "");
    /* 相同状态 + 相同文案（重连循环里会反复上报）不重置故障计时，秒数连续增长 */
    if (s_status != st || strcmp(s_status_text, buf) != 0) {
        s_status = st;
        snprintf(s_status_text, sizeof(s_status_text), "%s", buf);
        s_status_since = now_ms();
    }
    s_status_until = (st == OSD_ST_OK) ? (now_ms() + OSD_OK_MS) : 0;
    xSemaphoreGive(s_state_mux);
}

void osd_set_battery(int percent, bool charging)
{
    if (!s_state_mux) return;
    if (percent < 0) percent = -1;
    if (percent > 100) percent = 100;
    xSemaphoreTake(s_state_mux, portMAX_DELAY);
    s_battery = percent;
    s_charging = charging;
    xSemaphoreGive(s_state_mux);
}

void osd_show(const char* text)
{
    if (!s_state_mux) return;
    xSemaphoreTake(s_state_mux, portMAX_DELAY);
    snprintf(s_chan_text, sizeof(s_chan_text), "%s", text ? text : "");
    s_chan_until = now_ms() + OSD_CHANNEL_MS;
    xSemaphoreGive(s_state_mux);
}

/* 按键动作反馈：上一/下一频道、音量+/-、上一/下一组 */
void osd_show_action(const char* text)
{
    if (!s_state_mux) return;
    xSemaphoreTake(s_state_mux, portMAX_DELAY);
    snprintf(s_action_text, sizeof(s_action_text), "%s", text ? text : "");
    s_action_until = now_ms() + OSD_ACTION_MS;
    xSemaphoreGive(s_state_mux);
}

static bool active_until(uint32_t until)
{
    return (int32_t)(now_ms() - until) < 0;
}

static bool status_active(osd_status_t st, uint32_t until)
{
    if (st == OSD_ST_NONE) return false;
    if (st == OSD_ST_OK) return active_until(until);
    return true;   /* LOADING / ERROR 一直显示 */
}

bool osd_need_refresh(uint32_t last_video_frame_ms)
{
    uint32_t now = now_ms();
    /* 视频正常出帧时，每帧都会渲染 OSD，不需要补刷 */
    if ((int32_t)(now - last_video_frame_ms) < OSD_NO_FRAME_MS) return false;
    if ((int32_t)(now - s_last_refresh) < OSD_REFRESH_MS) return false;
    s_last_refresh = now;
    return true;
}

/* ---------- 点阵字库 ---------- */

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
        return ((uint32_t)(s[0] & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) |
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

/* ---------- RGB565_BE 绘制原语 ---------- */

static inline void put_px(uint8_t* fb, int w, int h, int x, int y, uint16_t color)
{
    if (x < 0 || x >= w || y < 0 || y >= h) return;
    int i = (y * w + x) * 2;
    fb[i]     = (uint8_t)(color >> 8);
    fb[i + 1] = (uint8_t)(color & 0xFF);
}

static void fill_rect(uint8_t* fb, int w, int h, int x0, int y0, int rw, int rh, uint16_t color)
{
    for (int y = y0; y < y0 + rh; y++)
        for (int x = x0; x < x0 + rw; x++)
            put_px(fb, w, h, x, y, color);
}

static void rect_outline(uint8_t* fb, int w, int h, int x0, int y0, int rw, int rh, uint16_t color)
{
    for (int x = x0; x < x0 + rw; x++) { put_px(fb, w, h, x, y0, color); put_px(fb, w, h, x, y0 + rh - 1, color); }
    for (int y = y0; y < y0 + rh; y++) { put_px(fb, w, h, x0, y, color); put_px(fb, w, h, x0 + rw - 1, y, color); }
}

/* 半透明黑底：RGB565_BE 读回，各通道减半 */
static void dim_rect(uint8_t* fb, int w, int h, int x0, int y0, int x1, int y1)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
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
}

static int text_width(const char* text)
{
    int x = 0;
    const char* p = text;
    while (*p) {
        uint32_t cp = utf8_next(&p);
        if (!cp) break;
        const osd_glyph_t* gl = find_glyph(cp);
        if (!gl) gl = find_glyph('?');
        if (!gl) continue;
        x += gl->w + 1;
    }
    return x ? x - 1 : 0;
}

/* 返回绘制结束的 x；超出右边界自动截断 */
static int draw_text(uint8_t* fb, int w, int h, int x, int y, const char* text, uint16_t color)
{
    const char* p = text;
    while (*p) {
        uint32_t cp = utf8_next(&p);
        if (!cp) break;
        const osd_glyph_t* gl = find_glyph(cp);
        if (!gl) gl = find_glyph('?');
        if (!gl) continue;
        if (x + gl->w > w - 2) break;
        for (int row = 0; row < OSD_GLYPH_H; row++) {
            uint16_t line = ((uint16_t)gl->bits[row * 2] << 8) | gl->bits[row * 2 + 1];
            if (!line) continue;
            for (int col = 0; col < gl->w; col++) {
                if (line & (0x8000u >> col)) put_px(fb, w, h, x + col, y + row, color);
            }
        }
        x += gl->w + 1;
    }
    return x;
}

/* ---------- 四个 OSD 区域 ---------- */

static void draw_channel_bar(uint8_t* fb, int w, int h, const char* text)
{
    if (!text[0]) return;
    int bar_y = h - OSD_BAR_H;
    if (bar_y < 0) bar_y = 0;
    dim_rect(fb, w, h, 0, bar_y, w, h);
    draw_text(fb, w, h, OSD_PAD, bar_y + (OSD_BAR_H - OSD_GLYPH_H) / 2, text, COL_WHITE);
}

static void draw_banner(uint8_t* fb, int w, int h, osd_status_t st,
                        const char* text, uint32_t since, uint32_t now)
{
    if (st == OSD_ST_NONE || !text[0]) return;

    char buf[128];
    if (st == OSD_ST_LOADING) {
        /* 动态省略号：每 300ms 变一次，让用户明确看到程序还在跑 */
        int dots = (int)((now / 300) % 4);
        snprintf(buf, sizeof(buf), "%s%.*s", text, dots, "...");
    } else if (st == OSD_ST_ERROR) {
        int sec = (int)((now - since) / 1000);
        if (sec > 999) sec = 999;
        snprintf(buf, sizeof(buf), "%s %ds", text, sec);
    } else {
        snprintf(buf, sizeof(buf), "%s", text);
    }

    int tw = text_width(buf);
    int bw = tw + 16;
    if (bw > w - 8) bw = w - 8;
    int x0 = (w - bw) / 2;
    int y0 = (h - OSD_BANNER_H) / 2 - 10;   /* 略偏上，避免压住底部频道条 */
    if (y0 < 24) y0 = 24;                    /* 给右上角电量让位 */

    dim_rect(fb, w, h, x0, y0, x0 + bw, y0 + OSD_BANNER_H);
    uint16_t color = (st == OSD_ST_ERROR)   ? COL_RED :
                     (st == OSD_ST_LOADING) ? COL_YELLOW : COL_GREEN;
    draw_text(fb, w, h, x0 + 8, y0 + (OSD_BANNER_H - OSD_GLYPH_H) / 2, buf, color);
}

static void draw_battery(uint8_t* fb, int w, int h, int pct, bool charging)
{
    char txt[12];
    if (pct < 0) snprintf(txt, sizeof(txt), "--%%");
    else snprintf(txt, sizeof(txt), "%d%%", pct);

    int tw = text_width(txt) + (charging ? 9 : 0);
    int box_w = 20 + 3 + tw + 8;
    int x0 = w - 2 - box_w;
    if (x0 < 0) x0 = 0;
    dim_rect(fb, w, h, x0, 2, w - 2, 20);

    int bx = x0 + 4, by = 7;
    rect_outline(fb, w, h, bx, by, 18, 10, COL_WHITE);
    fill_rect(fb, w, h, bx + 18, by + 3, 2, 4, COL_WHITE);
    uint16_t color = (pct < 0)    ? COL_GREY :
                     (pct <= 20)  ? COL_RED :
                     charging     ? COL_YELLOW : COL_GREEN;
    int inner = (pct < 0) ? 0 : (16 * pct / 100);
    if (inner > 0) fill_rect(fb, w, h, bx + 1, by + 1, inner, 8, color);

    int tx = bx + 20 + 3;
    draw_text(fb, w, h, tx, 4, txt, COL_WHITE);
    if (charging) draw_text(fb, w, h, tx + text_width(txt) + 1, 4, "+", COL_YELLOW);
}

/* 左上角动作提示：青色文字，1.8 秒后消失；右边界避开电量区 */
static void draw_action(uint8_t* fb, int w, int h, const char* text)
{
    if (!text[0]) return;
    int bw = text_width(text) + 12;
    if (bw > OSD_ACTION_MAX_X - 2) bw = OSD_ACTION_MAX_X - 2;
    dim_rect(fb, w, h, 2, 2, 2 + bw, 20);

    const char* p = text;
    int x = 6;
    while (*p) {
        uint32_t cp = utf8_next(&p);
        if (!cp) break;
        const osd_glyph_t* gl = find_glyph(cp);
        if (!gl) gl = find_glyph('?');
        if (!gl) continue;
        if (x + gl->w > OSD_ACTION_MAX_X) break;
        for (int row = 0; row < OSD_GLYPH_H; row++) {
            uint16_t line = ((uint16_t)gl->bits[row * 2] << 8) | gl->bits[row * 2 + 1];
            if (!line) continue;
            for (int col = 0; col < gl->w; col++) {
                if (line & (0x8000u >> col)) put_px(fb, w, h, x + col, 4 + row, COL_CYAN);
            }
        }
        x += gl->w + 1;
    }
}

/* ---------- 对外渲染入口 ---------- */

void osd_render(uint8_t* fb, int width, int height)
{
    /* 取状态快照，绘制期间不持 state 锁，避免阻塞换台/电池任务 */
    char chan[96], stext[96], action[96];
    uint32_t chan_until, st_until, st_since, action_until;
    osd_status_t st;
    int pct;
    bool charging;

    if (!s_state_mux) return;
    xSemaphoreTake(s_state_mux, portMAX_DELAY);
    snprintf(chan, sizeof(chan), "%s", s_chan_text);
    chan_until = s_chan_until;
    snprintf(stext, sizeof(stext), "%s", s_status_text);
    snprintf(action, sizeof(action), "%s", s_action_text);
    action_until = s_action_until;
    st = s_status;
    st_until = s_status_until;
    st_since = s_status_since;
    pct = s_battery;
    charging = s_charging;
    xSemaphoreGive(s_state_mux);

    uint32_t now = now_ms();
    bool st_on = status_active(st, st_until);

    draw_channel_bar(fb, width, height, active_until(chan_until) ? chan : "");
    if (st_on) draw_banner(fb, width, height, st, stext, st_since, now);
    if (active_until(action_until)) draw_action(fb, width, height, action);

#if OSD_BATTERY_ALWAYS_ON
    draw_battery(fb, width, height, pct, charging);
#else
    if (st_on || active_until(chan_until) || active_until(action_until))
        draw_battery(fb, width, height, pct, charging);
#endif
}
