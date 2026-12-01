#ifndef OTA_H
#define OTA_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 固件版本号：OTA 状态页与启动日志都会打印，每次发版手工 +1 */
#define TV_FW_VERSION "v10-ota"

/* 在 WiFi 连上后调用：启动 HTTP 升级服务，串口打印设备 IP,
 * OSD 短暂显示 5 秒升级地址。 */
void ota_init(void);

/* OTA 升级进行中返回 true。video/audio 任务据此暂停取流，避免
 * 擦写 Flash 时 XIP 卡顿，也避免旧流把故障状态覆盖到 OSD。 */
bool ota_is_busy(void);

#ifdef __cplusplus
}
#endif

#endif /* OTA_H */
