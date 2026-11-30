#include "tv.h"

extern "C" void app_main(void)
{
    tv_app_start();
    // tv_app_start 会创建任务后返回，由 FreeRTOS 调度
}
