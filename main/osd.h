#ifndef OSD_H
#define OSD_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 状态提示优先级/生命周期：
 *   LOADING  一直显示，直到被 OK / ERROR 覆盖（切台、开机、重连）
 *   ERROR    一直显示，直到重新出帧或换台（坏源、断网、连接失败）
 *   OK       只显示 5 秒，内容含电池电量
 *   NONE     不显示状态横幅
 */
typedef enum {
    OSD_ST_NONE = 0,
    OSD_ST_LOADING,
    OSD_ST_ERROR,
    OSD_ST_OK,
} osd_status_t;

/* 初始化互斥锁，必须在 lcd_init() 之后、任何 osd_* 调用之前 */
void osd_init(void);

/* 帧缓冲 + SPI 刷屏的互斥。渲染与刷屏必须成对包在这两个调用之间：
 *   osd_frame_enter();
 *   memcpy(fb, base, ...); osd_render(fb, w, h); esp_lcd_panel_draw_bitmap(...);
 *   osd_frame_leave();
 * 状态设置函数内部用另一把锁，可在任意任务、任意时刻调用。 */
void osd_frame_enter(void);
void osd_frame_leave(void);

osd_status_t osd_get_status(void);
void osd_set_status(osd_status_t st, const char* text);
void osd_set_battery(int percent, bool charging);

/* 底部频道条「[组]-[频道名]」，3 秒后自动消失 */
void osd_show(const char* text);

/* 视频超过 350ms 没出新帧时返回 true，由 osd_task 用干净底图补刷 OSD。
 * 这样「加载中 / 故障」在没有视频帧时也能持续刷新（含动画与计时）。 */
bool osd_need_refresh(uint32_t last_video_frame_ms);

/* 在 RGB565 大端(BE) 帧缓冲上绘制：底部频道条、居中状态横幅、右上角电量。
 * 调用方必须持有 frame 锁。 */
void osd_render(uint8_t* fb, int width, int height);

#ifdef __cplusplus
}
#endif

#endif /* OSD_H */
