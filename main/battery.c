/**
 * 电池电量轮询（每 2 秒一次，3 次滑动平均）
 * 引脚/换算表照抄小智官方板级 PowerManager，保证读数与官方固件一致。
 * ADC 读取失败（WiFi 射频忙等）时保持上次值，不影响播放。
 */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "esp_adc/adc_oneshot.h"
#include "battery.h"
#include "osd.h"

#define TAG           "BATT"
#define PIN_CHARGING  38
#define POLL_MS       2000
#define SAMPLE_COUNT  3

static adc_oneshot_unit_handle_t s_adc = NULL;
static int  s_values[SAMPLE_COUNT];
static int  s_count = 0;
static int  s_level = -1;
static bool s_charging = false;

static int adc_to_level(int avg)
{
    /* 官方 PowerManager 的电量区间表 */
    static const struct { int adc; int level; } levels[] = {
        {1970, 0}, {2062, 20}, {2154, 40},
        {2246, 60}, {2338, 80}, {2430, 100}
    };
    if (avg < levels[0].adc) return 0;
    if (avg >= levels[5].adc) return 100;
    for (int i = 0; i < 5; i++) {
        if (avg >= levels[i].adc && avg < levels[i + 1].adc) {
            return levels[i].level +
                   (avg - levels[i].adc) * (levels[i + 1].level - levels[i].level) /
                   (levels[i + 1].adc - levels[i].adc);
        }
    }
    return 0;
}

int  battery_level(void)    { return s_level; }
bool battery_charging(void) { return s_charging; }

static void battery_task(void* arg)
{
    uint32_t last_log = 0;
    while (1) {
        if (s_adc) {
            int raw = 0;
            if (adc_oneshot_read(s_adc, ADC_CHANNEL_6, &raw) == ESP_OK) {
                for (int i = 0; i < SAMPLE_COUNT - 1; i++) s_values[i] = s_values[i + 1];
                s_values[SAMPLE_COUNT - 1] = raw;
                if (s_count < SAMPLE_COUNT) s_count++;

                int sum = 0;
                for (int i = SAMPLE_COUNT - s_count; i < SAMPLE_COUNT; i++) sum += s_values[i];
                s_level = adc_to_level(sum / s_count);
            }
        }
        s_charging = (gpio_get_level(PIN_CHARGING) == 1);
        osd_set_battery(s_level, s_charging);

        uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
        if (now - last_log >= 30000) {
            ESP_LOGI(TAG, "电量 %d%% (%s)", s_level, s_charging ? "充电中" : "未充电");
            last_log = now;
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

void battery_init(void)
{
    memset(s_values, 0, sizeof(s_values));

    gpio_config_t io = {
        .pin_bit_mask = 1ULL << PIN_CHARGING,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));

    adc_oneshot_unit_init_cfg_t init = {
        .unit_id = ADC_UNIT_2,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    if (adc_oneshot_new_unit(&init, &s_adc) != ESP_OK) {
        ESP_LOGW(TAG, "ADC2 初始化失败，电量显示为 --%%");
        s_adc = NULL;
    } else {
        adc_oneshot_chan_cfg_t chan = {
            .atten = ADC_ATTEN_DB_12,
            .bitwidth = ADC_BITWIDTH_12,
        };
        ESP_ERROR_CHECK(adc_oneshot_config_channel(s_adc, ADC_CHANNEL_6, &chan));
    }

    xTaskCreate(battery_task, "battery", 2048, NULL, 3, NULL);
    ESP_LOGI(TAG, "电池检测已启动: ADC2_CH6 / 充电脚 GPIO%d", PIN_CHARGING);
}
