#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// 启动纯电视播放器（永不返回，内部起播放任务）
void tv_app_start(void);

#ifdef __cplusplus
}
#endif
