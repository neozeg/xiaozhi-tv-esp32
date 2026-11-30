#ifndef BATTERY_H
#define BATTERY_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 电池检测：ADC2_CH6（电池分压）+ GPIO38（充电状态，高电平=充电中）
 * 与小智官方板级 PowerManager 使用同一套引脚和电量换算表。 */
void battery_init(void);
int  battery_level(void);      /* 0~100，ADC 尚未就绪返回 -1 */
bool battery_charging(void);

#ifdef __cplusplus
}
#endif

#endif /* BATTERY_H */
