#ifndef OSD_H
#define OSD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 设置 OSD 文本并启动 3 秒倒计时（可在任意任务调用，线程安全非必需：目前仅 video_task 调用） */
void osd_show(const char* text);

/* 在 RGB565 大端(BE) 帧缓冲上绘制 OSD；已过期则不做任何事。
 * 必须在每帧 JPEG 解码之后、esp_lcd_panel_draw_bitmap() 之前调用。 */
void osd_render(uint8_t* fb, int width, int height);

#ifdef __cplusplus
}
#endif

#endif /* OSD_H */
