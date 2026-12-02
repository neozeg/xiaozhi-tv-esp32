/**
 * 纯电视直播播放器 —— 无小智语音栈、无 LVGL、无 MQTT
 * 直接把 RGB565 帧刷到 ST7789，PCM 送 I2S，资源占用最小
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_psram.h"
#include "esp_http_client.h"
#include "esp_wifi.h"
#include "esp_netif_types.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_ops.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "nvs_flash.h"

#include "esp_jpeg_common.h"
#include "esp_jpeg_dec.h"

#include "osd.h"          // 频道条 / 状态横幅 / 右上角电量
#include "battery.h"      // ADC2_CH6 电池电量 + GPIO38 充电状态
#include "boot_logo.h"    // 开机画面（RGB565 大端 const 数组，flash 直读）
#include "ota.h"          // OTA 在线烧录 HTTP 服务 + 版本号

#define TAG "TV"

/* ---------- 硬件引脚（星智 Cube 1.54TFT WiFi） ---------- */
#define PIN_LCD_SCK     9
#define PIN_LCD_MOSI    10
#define PIN_LCD_DC      8
#define PIN_LCD_CS      14
#define PIN_LCD_RST     18
#define PIN_LCD_BL      13
#define LCD_WIDTH       240
#define LCD_HEIGHT      240
// 屏幕方向：ST7789 MADCTL 的 MV(swap_xy)/MX/MY 组合。
// 逆时针 90° = swap_xy(true) + mirror_x(false) + mirror_y(true)。
// 240x240 正方形屏，旋转不改变帧缓冲尺寸，绘制代码无需改动。
#define LCD_ROTATE_CCW90 1
#define LCD_SPI_HOST    SPI3_HOST
#define LCD_SPI_CLK     (40 * 1000 * 1000)

#define PIN_I2S_DOUT    7
#define PIN_I2S_BCLK    15
#define PIN_I2S_LRCK    16
#define AUDIO_RATE      24000

// 按键引脚与小智原版 config.h 保持一致（星智 Cube 1.54TFT）
#define PIN_KEY_BOOT    0    // 短按切换频道组 / 长按静音
#define PIN_KEY_VOLUP   40   // 下一台
#define PIN_KEY_VOLDN   39   // 上一台

/* ---------- 服务配置 ---------- */
#ifndef TV_SERVER_URL
#define TV_SERVER_URL "http://192.168.6.212:1906"
#endif
// 服务端 /api/channels 默认只发前 200 台（7 组），会把广东组之后的组全截掉。
// 设备改用 ?full=1 读完整列表（实测 1258 台 / 63 组 / 约 258KB JSON），
// /video/<id> 与 /audio/<id> 本来就是按服务端全量列表的索引取流，无需改服务端。
#define CHANNEL_MAX     1400
#define GROUP_MAX       96
#define CHANNELS_JSON_MAX  (320 * 1024)   // 全量 JSON 放 PSRAM，留足余量
#define CHANNELS_URL_SUFFIX "/api/channels?full=1"
#define FRAME_MIN_MS    80   // 最高约 12fps
// 部分直播源失效时，服务端会建立 HTTP 连接却迟迟不发帧（ffmpeg 拉不到流）。
// 旧版 timeout_ms=20000 让 video_task 卡在 esp_http_client_read 里，
// 期间无法感知 s_channel 变化：画面冻结、按键无效，看起来像死机。
#define VIDEO_HTTP_TIMEOUT_MS 1500   // 单次 socket read 超时（换台响应上限）
#define VIDEO_STALL_MS        5000   // 连续无数据判定为卡流，主动重连

/* ---------- 全局状态 ---------- */
static esp_lcd_panel_handle_t s_panel = NULL;
static esp_lcd_panel_io_handle_t s_lcd_io = NULL;   // 用于刷屏后等待 SPI DMA 传输完成
static SemaphoreHandle_t s_lcd_done = NULL;         // DMA 传输完成信号（回调 ISR 给出）
static i2s_chan_handle_t s_tx_chan = NULL;
static volatile int s_channel = 0;
static volatile bool s_playing = true;
static uint8_t* s_frame_buf = NULL;      // RGB565 PSRAM（当前显示帧，含 OSD）
static uint8_t* s_base_buf = NULL;       // 干净帧副本（无 OSD），无帧时用于补刷
static volatile uint32_t s_last_frame_ms = 0;   // 最近一次成功出帧时间
static uint16_t s_channel_count = 0;
static char s_channel_names[CHANNEL_MAX][40];
// 频道分组：服务端精简列表按 group 连续排列，记录每组首个频道 index 即可
static uint16_t s_group_start[GROUP_MAX];
static char s_group_names[GROUP_MAX][24];
static uint16_t s_group_count = 0;

/* ============ WiFi ============ */
// 小智的 SsidManager 会在 NVS 里保存多达 10 组凭据：
//   ssid/ssid1/.../ssid9   password/password1/.../password9
// 小智连接时会逐组尝试。这里照做，避免只读第 0 组（可能是当前不可达的旧 SSID）。
#define WIFI_CRED_MAX 10
typedef struct { char ssid[33]; char pass[65]; } wifi_cred_t;
static EventGroupHandle_t s_wifi_events;
static wifi_cred_t s_creds[WIFI_CRED_MAX];
static int s_cred_count = 0;
static int s_cred_index = 0;     // 当前正在尝试的凭据索引
static int s_retry_count = 0;    // 当前凭据的失败次数
#define WIFI_MAX_RETRY_PER_CRED 3
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

static void wifi_apply_cred(int idx)
{
    wifi_config_t wifi_config;
    memset(&wifi_config, 0, sizeof(wifi_config));
    snprintf((char*)wifi_config.sta.ssid, sizeof(wifi_config.sta.ssid), "%s", s_creds[idx].ssid);
    snprintf((char*)wifi_config.sta.password, sizeof(wifi_config.sta.password), "%s", s_creds[idx].pass);
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_LOGI(TAG, "尝试 WiFi[%d/%d]: %s", idx + 1, s_cred_count, s_creds[idx].ssid);
}

static void wifi_event_handler(void* arg, esp_event_base_t base, int32_t id, void* data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_cred_count > 0) wifi_apply_cred(0);
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        osd_set_status(OSD_ST_ERROR, "[故障] WiFi断开 重连中");
        if (s_cred_count == 0) { esp_wifi_connect(); return; }
        s_retry_count++;
        if (s_retry_count >= WIFI_MAX_RETRY_PER_CRED) {
            // 当前凭据连续失败，切换到下一组
            s_retry_count = 0;
            s_cred_index = (s_cred_index + 1) % s_cred_count;
            wifi_apply_cred(s_cred_index);
        }
        esp_wifi_connect();
        if (s_cred_index == s_cred_count - 1 && s_retry_count >= WIFI_MAX_RETRY_PER_CRED) {
            xEventGroupSetBits(s_wifi_events, WIFI_FAIL_BIT);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*)data;
        ESP_LOGI(TAG, "WiFi 已连接: %s, IP:" IPSTR,
                 s_creds[s_cred_index].ssid, IP2STR(&event->ip_info.ip));
        s_retry_count = 0;
        if (osd_get_status() == OSD_ST_ERROR) {
            osd_set_status(OSD_ST_LOADING, "[加载中] 正在重连");
        }
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

static void wifi_init(void)
{
    s_wifi_events = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, NULL);

    // 从 NVS namespace "wifi" 读取小智保存的全部凭据（ssid/ssid1..、password/password1..）
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READONLY, &nvs) == ESP_OK) {
        for (int i = 0; i < WIFI_CRED_MAX; i++) {
            char key_s[16], key_p[16];
            snprintf(key_s, sizeof(key_s), "ssid%d", i);
            snprintf(key_p, sizeof(key_p), "password%d", i);
            if (i == 0) { snprintf(key_s, sizeof(key_s), "ssid"); snprintf(key_p, sizeof(key_p), "password"); }
            size_t len = sizeof(s_creds[i].ssid);
            if (nvs_get_str(nvs, key_s, s_creds[i].ssid, &len) != ESP_OK) continue;
            len = sizeof(s_creds[i].pass);
            if (nvs_get_str(nvs, key_p, s_creds[i].pass, &len) != ESP_OK) continue;
            if (s_creds[i].ssid[0]) s_cred_count++;
            ESP_LOGI(TAG, "读到凭据[%d]: %s", i, s_creds[i].ssid);
        }
        nvs_close(nvs);
    }
    if (s_cred_count == 0) {
        ESP_LOGE(TAG, "NVS 中无 WiFi 配置！请用小智固件配网后再烧录本程序");
    }

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());

    EventBits_t bits = xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
                                           pdFALSE, pdFALSE, pdMS_TO_TICKS(30000));
    if (!(bits & WIFI_CONNECTED_BIT)) {
        ESP_LOGE(TAG, "WiFi 连接失败：已尝试全部 %d 组凭据", s_cred_count);
    }
}

/* ============ LCD ============ */
/* SPI DMA 传完一帧的中断回调，在 ISR 上下文给出完成信号 */
static bool IRAM_ATTR lcd_trans_done_cb(esp_lcd_panel_io_handle_t io,
                                        esp_lcd_panel_io_event_data_t* edata,
                                        void* user_ctx)
{
    BaseType_t need_yield = pdFALSE;
    if (s_lcd_done) xSemaphoreGiveFromISR(s_lcd_done, &need_yield);
    return need_yield == pdTRUE;
}

static void lcd_init(void)
{
    ESP_LOGI(TAG, "初始化 ST7789 240x240 SPI 屏");
    esp_lcd_panel_io_handle_t io = NULL;

    spi_bus_config_t buscfg = {
        .mosi_io_num = PIN_LCD_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = PIN_LCD_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_WIDTH * LCD_HEIGHT * 2,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(LCD_SPI_HOST, &buscfg, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_spi_config_t io_config = {
        .dc_gpio_num = PIN_LCD_DC,
        .cs_gpio_num = PIN_LCD_CS,
        .pclk_hz = LCD_SPI_CLK,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = 3,
        .trans_queue_depth = 4,
        .flags = {
            // GDMA 直接从 PSRAM 帧缓冲取数。不开启时驱动每次刷屏都要在内部 RAM
            // 临时分配 115KB DMA 缓冲再 memcpy，v10 加入 HTTP 服务后内部 RAM 紧张，
            // 分配失败会导致整屏刷不出去（spicommon: Failed to allocate priv TX buffer）。
            // 开启后要求帧缓冲满足 PSRAM EDMA/cache 对齐（这里统一按 64 字节对齐）。
            .psram_dma_direct = 1,
        },
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_SPI_HOST, &io_config, &io));
    s_lcd_io = io;   // 保存句柄

    // 注册 DMA 完成回调：刷屏后帧缓冲不能马上被覆盖，必须等 SPI 把整帧发完。
    // 否则 draw_bitmap 异步返回 → 下一帧 memcpy 覆盖同一块 PSRAM → DMA 发到一半的
    // 帧上下两截来自不同画面，即「上半部分变化、下半部分卡住」的画面分裂。
    s_lcd_done = xSemaphoreCreateBinary();
    esp_lcd_panel_io_callbacks_t cbs = {
        .on_color_trans_done = lcd_trans_done_cb,
    };
    ESP_ERROR_CHECK(esp_lcd_panel_io_register_event_callbacks(io, &cbs, NULL));

    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = PIN_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io, &panel_config, &s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
#if LCD_ROTATE_CCW90
    // 逆时针旋转 90°：MADCTL MV=1, MX=0, MY=1 (0xA0)。
    // ST7789 内部 RAM 为 240x320，而面板只有 240 行可见。MV=1 时 CASET 变成行地址，
    // MY=1 会让硬件把行地址反转成 (319 - CASET)。若 CASET 从 0 开始，前 80 个地址
    // 落在物理行 240..319（面板外），只会显示画面右侧 160 列（即 2/3）。
    // 因此把 CASET 起点偏移 80：CASET 80..319 -> 物理行 239..0，完整显示且方向仍为逆时针。
    ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(s_panel, true));
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(s_panel, false, true));
    ESP_ERROR_CHECK(esp_lcd_panel_set_gap(s_panel, 80, 0));
#endif
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(s_panel, true));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel, true));

    // 背光
    gpio_config_t bl = {
        .pin_bit_mask = 1ULL << PIN_LCD_BL,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&bl);
    gpio_set_level(PIN_LCD_BL, 1);

    // 帧缓冲：PSRAM，64 字节对齐（psram_dma_direct 要求 EDMA/cache 对齐，JPEG 解码的 16 对齐自然满足）。
    // 注意：malloc 多申请 64 字节后立刻把指针本身对齐——所有使用点必须用同一个指针，
    // 否则「首刷用对齐地址、osd 补刷用原始地址」会让画面整体横移几十像素（开机 logo 看似不居中）。
    uint8_t* fb_raw = heap_caps_malloc(LCD_WIDTH * LCD_HEIGHT * 2 + 64,
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    assert(fb_raw);
    s_frame_buf = (uint8_t*)(((uintptr_t)fb_raw + 63) & ~63);
    // 干净底图：无视频帧时（加载中/故障）从这里恢复再叠加 OSD，
    // 否则反复叠加半透明黑底和文字会把静止画面越画越脏。同样 64 对齐。
    uint8_t* base_raw = heap_caps_malloc(LCD_WIDTH * LCD_HEIGHT * 2 + 64,
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    assert(base_raw);
    s_base_buf = (uint8_t*)(((uintptr_t)base_raw + 63) & ~63);
    memset(s_base_buf, 0, LCD_WIDTH * LCD_HEIGHT * 2);
    // 开机画面：logo 已按 RGB565 大端 baked 进 flash，直接拷入底图，
    // 开机即显示，状态横幅（加载中/连接WiFi）叠加其上，首帧视频到来后被覆盖。
    memcpy(s_base_buf, s_boot_logo, sizeof(s_boot_logo));
    ESP_LOGI(TAG, "帧缓冲已分配(PSRAM): %p / 底图: %p", s_frame_buf, s_base_buf);
}

/* 刷屏：draw_bitmap 只是把传输挂到 SPI DMA 队列就立即返回，
 * 若此刻 frame 锁释放、下一帧 memcpy 覆盖同一块 buffer，DMA 只发出去一半旧帧、
 * 另一半变成新帧 —— 表现为「上半部分在变、下半部分卡住」的画面分裂。
 * 因此刷屏后必须等 DMA 传输真正完成，再让调用方释放 frame 锁 / 复用 buffer。
 * 240*240*2=115200 字节 @40MHz 约 23ms，等一帧远小于帧间隔，不影响帧率。 */
static void lcd_flush(const uint8_t* fb)
{
    esp_lcd_panel_draw_bitmap(s_panel, 0, 0, LCD_WIDTH, LCD_HEIGHT, fb);
    // 等待 DMA 真正把这一帧发完，之后调用方才释放 frame 锁 / 复用 buffer。
    // 240*240*2=115200 字节 @40MHz 约 23ms，远小于帧间隔，不影响帧率。
    if (s_lcd_done) xSemaphoreTake(s_lcd_done, pdMS_TO_TICKS(100));
}

/* ============ I2S 音频 ============ */
static void audio_init(void)
{
    // IDF 6.1 用整数 I2S 控制器编号；用 1 与主项目喇叭通道一致
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(1, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 6;
    chan_cfg.dma_frame_num = 240;
    chan_cfg.auto_clear_after_cb = true;
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &s_tx_chan, NULL));

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = PIN_I2S_BCLK,
            .ws = PIN_I2S_LRCK,
            .dout = PIN_I2S_DOUT,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
        },
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(s_tx_chan, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(s_tx_chan));
    ESP_LOGI(TAG, "I2S 音频输出已启动 24kHz mono");
}

/* ============ 音量（设备端本地增益，长按实时生效） ============ */
// 服务端音量保持满幅(1.0)，音量大小完全由本设备控制，互不干扰。
static volatile int s_volume = 5;   // 0~100，默认 5%
static volatile bool s_muted = false;

static void volume_load(void)
{
    nvs_handle_t nvs;
    if (nvs_open("tv", NVS_READONLY, &nvs) == ESP_OK) {
        int32_t v = 0;
        if (nvs_get_i32(nvs, "volume", &v) == ESP_OK && v >= 0 && v <= 100) {
            s_volume = v;
        }
        nvs_close(nvs);
    }
    ESP_LOGI(TAG, "音量已加载: %d%%", s_volume);
}

static void volume_save(void)
{
    nvs_handle_t nvs;
    if (nvs_open("tv", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_i32(nvs, "volume", s_volume);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

static int volume_step(int delta)
{
    int v = s_volume + delta;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    if (v != s_volume) {
        s_volume = v;
        s_muted = false;
        volume_save();
    }
    ESP_LOGI(TAG, "音量 -> %d%%", s_volume);
    return s_volume;
}

/* ============ 按键（短按换台 / 长按调音量） ============ */
// 轮询状态机：20ms 扫描，按下<800ms=短按换台；>=800ms=长按连续调音量
typedef struct {
    int gpio;
    int id;              // -1=BOOT, 1=VOL+, 0=VOL-
    bool pressed;        // 当前是否按下（低电平）
    uint32_t press_ms;   // 按下时刻
    bool long_fired;     // 本次长按是否已触发过
    uint32_t last_repeat_ms;
} key_state_t;

static key_state_t s_keys[3];

static void switch_channel(int delta)
{
    if (s_channel_count <= 0) return;
    int new_ch = s_channel + delta;
    if (new_ch < 0) new_ch = s_channel_count - 1;
    if (new_ch >= s_channel_count) new_ch = 0;
    if (new_ch != s_channel) {
        s_channel = new_ch;
        ESP_LOGI(TAG, "短按换台 -> %d: %s", new_ch, s_channel_names[new_ch]);
    }
}

static int group_of(int ch);   // 定义在下方 OSD 段，这里先声明

// BOOT 切组：delta=+1 下一组 / -1 上一组（循环）。返回目标组索引，失败返回 -1。
static int switch_group(int delta)
{
    if (s_channel_count <= 0) return -1;
    if (s_group_count <= 1) {          // 没有有效分组，沿用旧行为
        if (s_channel != 0) {
            s_channel = 0;
            ESP_LOGI(TAG, "BOOT 切组 -> 频道 0: %s", s_channel_names[0]);
        }
        return -1;
    }
    int cur = group_of(s_channel);
    if (cur < 0) cur = 0;
    int next = (cur + delta + s_group_count) % s_group_count;
    int ch = s_group_start[next];
    s_channel = ch;
    ESP_LOGI(TAG, "BOOT 切组 -> 组[%d/%d] %s, 频道 %d: %s",
             next + 1, s_group_count, s_group_names[next], ch, s_channel_names[ch]);
    return next;
}

/* ---------- 频道 OSD ---------- */
// 返回频道所属组索引；无分组信息返回 -1
static int group_of(int ch)
{
    if (s_group_count <= 0) return -1;
    int g = -1;
    for (int i = 0; i < s_group_count; i++) {
        if (s_group_start[i] <= ch) g = i;
        else break;
    }
    return g;
}

// 组装「[频道组]-[频道名]」并启动 3 秒 OSD
static void osd_show_channel(int ch)
{
    if (ch < 0 || ch >= s_channel_count) return;
    int g = group_of(ch);
    char text[96];
    if (g >= 0 && s_group_names[g][0]) {
        snprintf(text, sizeof(text), "[%s]-%s", s_group_names[g], s_channel_names[ch]);
    } else {
        snprintf(text, sizeof(text), "%s", s_channel_names[ch]);
    }
    osd_show(text);
    ESP_LOGI(TAG, "OSD: %s", text);
}

/* 按键动作反馈：统一在左上角显示 1.8 秒 */
static void osd_action_group(const char* label, int g)
{
    char t[64];
    if (g >= 0 && s_group_names[g][0])
        snprintf(t, sizeof(t), "%s [%s]", label, s_group_names[g]);
    else
        snprintf(t, sizeof(t), "%s", label);
    osd_show_action(t);
    ESP_LOGI(TAG, "动作 OSD: %s", t);
}

static void osd_action_volume(const char* label, int v)
{
    char t[48];
    snprintf(t, sizeof(t), "%s %d%%", label, v);
    osd_show_action(t);
    ESP_LOGI(TAG, "动作 OSD: %s", t);
}

static void key_task(void* arg)
{
    const uint32_t LONG_MS = 800;     // 长按阈值
    const uint32_t REPEAT_MS = 180;   // 长按后音量连续调整间隔
    const int VOL_STEP = 5;           // 每次调整 5%
    s_keys[0] = (key_state_t){ PIN_KEY_BOOT,  -1, false, 0, false, 0 };
    s_keys[1] = (key_state_t){ PIN_KEY_VOLUP,  1, false, 0, false, 0 };
    s_keys[2] = (key_state_t){ PIN_KEY_VOLDN,  0, false, 0, false, 0 };

    while (1) {
        uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
        for (int i = 0; i < 3; i++) {
            key_state_t* k = &s_keys[i];
            bool down = (gpio_get_level(k->gpio) == 0);   // 上拉，按下为低
            if (down && !k->pressed) {
                // 刚按下
                k->pressed = true;
                k->press_ms = now;
                k->long_fired = false;
                k->last_repeat_ms = now;
            } else if (down && k->pressed) {
                // 持续按住
                if (!k->long_fired && now - k->press_ms >= LONG_MS) {
                    k->long_fired = true;
                    k->last_repeat_ms = now;
                    if (k->id == 1) {
                        osd_action_volume("音量+", volume_step(VOL_STEP));
                    } else if (k->id == 0) {
                        osd_action_volume("音量-", volume_step(-VOL_STEP));
                    } else {
                        osd_action_group("上一组", switch_group(-1));  // BOOT 长按：上一组
                    }
                } else if (k->long_fired && now - k->last_repeat_ms >= REPEAT_MS) {
                    k->last_repeat_ms = now;
                    if (k->id == 1) osd_action_volume("音量+", volume_step(VOL_STEP));
                    else if (k->id == 0) osd_action_volume("音量-", volume_step(-VOL_STEP));
                    // BOOT 长按只切一次组，不随 REPEAT_MS 连续跳组
                }
            } else if (!down && k->pressed) {
                // 松开
                k->pressed = false;
                if (!k->long_fired) {
                    if (k->id == -1) {
                        osd_action_group("下一组", switch_group(1));   // BOOT 短按：下一组
                    } else if (k->id == 1) {
                        switch_channel(1);                             // VOL+ 短按：下一频道
                        osd_show_action("下一频道");
                        ESP_LOGI(TAG, "动作 OSD: 下一频道");
                    } else {
                        // 修复：旧代码把按键 id(0) 当作换台步长，switch_channel(0) 什么都不做
                        switch_channel(-1);                            // VOL- 短按：上一频道
                        osd_show_action("上一频道");
                        ESP_LOGI(TAG, "动作 OSD: 上一频道");
                    }
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

static void keys_init(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << PIN_KEY_BOOT) | (1ULL << PIN_KEY_VOLUP) | (1ULL << PIN_KEY_VOLDN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,   // 轮询方式，不用中断
    };
    gpio_config(&cfg);
    volume_load();
    xTaskCreate(key_task, "key_task", 2048, NULL, 5, NULL);
    ESP_LOGI(TAG, "按键就绪: BOOT=GPIO%d VOL+=GPIO%d VOL-=GPIO%d | 短按: BOOT下一组/VOL±换台 | 长按: VOL±调音量/BOOT上一组",
             PIN_KEY_BOOT, PIN_KEY_VOLUP, PIN_KEY_VOLDN);
}

/* ============ 频道列表 ============ */
static bool fetch_channels(void)
{
    char url[128];
    snprintf(url, sizeof(url), "%s%s", TV_SERVER_URL, CHANNELS_URL_SUFFIX);
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 8000,
        .buffer_size = 2048,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) { esp_http_client_cleanup(client); return false; }
    esp_http_client_fetch_headers(client);

    // 全量列表约 258KB，直接读进 PSRAM 一次性解析（设备有 8MB PSRAM，足够）。
    // 服务端 json.dumps 在冒号后带空格，也可能不带，两种都要兼容。
    int total = 0;
    const int JSON_MAX = CHANNELS_JSON_MAX;
    char* json = (char*)heap_caps_malloc(JSON_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!json) { esp_http_client_close(client); esp_http_client_cleanup(client); return false; }
    int wlen = 0;
    while (wlen < JSON_MAX - 1) {
        int len = esp_http_client_read(client, json + wlen, JSON_MAX - 1 - wlen);
        if (len <= 0) break;
        wlen += len;
    }
    json[wlen] = 0;
    esp_http_client_close(client);

    char* p = strstr(json, "\"count\"");
    if (p) { p = strchr(p, ':'); if (p) total = atoi(p + 1); }
    s_channel_count = 0;
    s_group_count = 0;
    char last_group[sizeof(s_group_names[0])] = "";
    char* cursor = json;
    while ((cursor = strstr(cursor, "\"name\"")) != NULL && s_channel_count < CHANNEL_MAX) {
        char* q = cursor + 6;
        while (*q == ' ' || *q == '\t' || *q == ':') q++;
        if (*q != '"') { cursor++; continue; }
        q++;
        char* end = strchr(q, '"');
        if (!end) break;
        int n = end - q;
        if (n >= (int)sizeof(s_channel_names[0])) n = sizeof(s_channel_names[0]) - 1;
        memcpy(s_channel_names[s_channel_count], q, n);
        s_channel_names[s_channel_count][n] = 0;
        int idx = s_channel_count;

        // 提取本对象的 "group"（限定在下一个 "name" 之前，避免跨对象误取）
        char grp[sizeof(s_group_names[0])] = "";
        char* next_name = strstr(end, "\"name\"");
        char* g = strstr(end, "\"group\"");
        if (g && (!next_name || g < next_name)) {
            char* v = g + 7;
            while (*v == ' ' || *v == '\t' || *v == ':') v++;
            if (*v == '"') {
                v++;
                char* ge = strchr(v, '"');
                if (ge && (!next_name || ge < next_name)) {
                    int gn = ge - v;
                    if (gn >= (int)sizeof(grp)) gn = sizeof(grp) - 1;
                    memcpy(grp, v, gn);
                    grp[gn] = 0;
                }
            }
        }
        // group 变化 => 新的一组，记录其起始频道 index
        if (idx == 0 || strcmp(grp, last_group) != 0) {
            if (s_group_count < GROUP_MAX) {
                s_group_start[s_group_count] = (uint16_t)idx;
                snprintf(s_group_names[s_group_count], sizeof(s_group_names[0]), "%s", grp);
                s_group_count++;
            }
            snprintf(last_group, sizeof(last_group), "%s", grp);
        }
        s_channel_count++;
        cursor = end + 1;
    }
    heap_caps_free(json);
    esp_http_client_cleanup(client);
    ESP_LOGI(TAG, "频道列表加载: %d 个 (服务端共 %d), 分为 %d 个组",
             s_channel_count, total, s_group_count);
    for (int i = 0; i < s_group_count; i++) {
        ESP_LOGI(TAG, "  组[%d] %s -> 频道 %d", i + 1, s_group_names[i], s_group_start[i]);
    }
    return s_channel_count > 0;
}

/* ============ 视频任务 ============ */
/* 可中断的精确读取。
 * - esp_http_client_read 在服务端无数据时会因 timeout_ms 返回 -1，不能立刻判定断线，
 *   否则切台首帧慢（部分源 2~3 秒）会被误杀；改用连续无数据时长 VIDEO_STALL_MS 判定。
 * - 每次读超时都检查 s_channel，换台后最多一个超时周期就能退出，按键不再被卡住。
 * - r == 0 表示对端关闭连接，立即返回。
 */
static bool read_exact(esp_http_client_handle_t client, uint8_t* dst, int len, int ch)
{
    int off = 0;
    uint32_t last_data = (uint32_t)(esp_timer_get_time() / 1000);
    while (off < len) {
        int r = esp_http_client_read(client, (char*)dst + off, len - off);
        if (r > 0) {
            off += r;
            last_data = (uint32_t)(esp_timer_get_time() / 1000);
            continue;
        }
        if (r == 0) return false;                 // 对端关闭
        if (s_channel != ch) return false;        // 换台：立刻放弃当前流
        uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
        if (now - last_data >= VIDEO_STALL_MS) {
            ESP_LOGW(TAG, "频道 %d 连续 %dms 无数据，重连", ch, VIDEO_STALL_MS);
            return false;
        }
    }
    return true;
}

static void video_task(void* arg)
{
    uint8_t* fb = s_frame_buf;   // 已在 lcd_init 中对齐，勿再二次对齐
    int last_ch = -1;
    uint32_t last_show = 0;

    while (s_playing) {
        // OTA 升级期间暂停取流：擦写 Flash 会卡住 XIP 取指，且视频故障提示
        // 会覆盖 OTA 进度条。交给 osd_task 持续刷新 OTA 状态即可。
        if (ota_is_busy()) {
            vTaskDelay(pdMS_TO_TICKS(300));
            continue;
        }
        if (s_channel != last_ch) {
            last_ch = s_channel;
            ESP_LOGI(TAG, "切换频道 %d: %s", last_ch,
                     (last_ch >= 0 && last_ch < s_channel_count) ? s_channel_names[last_ch] : "?");
            // 所有换台路径（VOL 短按、BOOT 切组、开机首播）都汇聚到这里。
            // 同时切到「加载中」，首帧成功解码后清除（v9 起不再显示「一切正常」）。
            osd_set_status(OSD_ST_LOADING, "[加载中] 缓冲画面");
            osd_show_channel(last_ch);
        }

        char url[128];
        snprintf(url, sizeof(url), "%s/video/%d", TV_SERVER_URL, s_channel);

        esp_http_client_config_t cfg = { .url = url, .timeout_ms = VIDEO_HTTP_TIMEOUT_MS, .buffer_size = 4096 };
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        esp_http_client_set_header(client, "Accept", "application/octet-stream");
        if (esp_http_client_open(client, 0) != ESP_OK) {
            osd_set_status(OSD_ST_ERROR, "[故障] 连接失败 重试中");
            esp_http_client_cleanup(client);
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        if (esp_http_client_fetch_headers(client) < 0) {
            ESP_LOGW(TAG, "频道 %d 响应头超时", last_ch);
            osd_set_status(OSD_ST_ERROR, "[故障] 画面卡住 重连中");
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        jpeg_dec_handle_t dec = NULL;
        jpeg_dec_config_t dcfg;
        memset(&dcfg, 0, sizeof(dcfg));
        // ST7789 走 SPI 期望 RGB565 大端字节序（先高字节）。
        // 集成版经 LVGL (LV_COLOR_16_SWAP=y) 中转所以 LE 正常；纯电视版直刷屏必须用 BE，
        // 否则字节序颠倒 → 颜色错乱/花屏。
        dcfg.output_type = JPEG_PIXEL_FORMAT_RGB565_BE;
        dcfg.scale.width = 0; dcfg.scale.height = 0;
        dcfg.clipper.width = 0; dcfg.clipper.height = 0;
        dcfg.rotate = JPEG_ROTATE_0D;
        dcfg.block_enable = false;
        if (jpeg_dec_open(&dcfg, &dec) != JPEG_ERR_OK) {
            osd_set_status(OSD_ST_ERROR, "[故障] 解码失败 重试中");
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        while (s_playing && s_channel == last_ch && !ota_is_busy()) {
            uint8_t header[4];
            if (!read_exact(client, header, 4, last_ch)) break;
            uint32_t jlen = ((uint32_t)header[0] << 24) | ((uint32_t)header[1] << 16) |
                            ((uint32_t)header[2] << 8) | header[3];
            if (jlen < 100 || jlen > 120 * 1024) break;
            uint8_t* jpeg = malloc(jlen);
            if (!jpeg) break;
            if (!read_exact(client, jpeg, jlen, last_ch)) { free(jpeg); break; }

            uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
            if (now - last_show < FRAME_MIN_MS) { free(jpeg); continue; }

            jpeg_dec_io_t io;
            memset(&io, 0, sizeof(io));
            io.inbuf = jpeg; io.inbuf_len = jlen;
            jpeg_dec_header_info_t info;
            if (jpeg_dec_parse_header(dec, &io, &info) == JPEG_ERR_OK) {
                int out_len = 0;
                if (jpeg_dec_get_outbuf_len(dec, &out_len) == JPEG_ERR_OK &&
                    out_len <= LCD_WIDTH * LCD_HEIGHT * 2) {
                    io.outbuf = fb; io.out_size = out_len;
                    if (jpeg_dec_process(dec, &io) == JPEG_ERR_OK) {
                        // 首帧到达：清掉「加载中 / 故障」。v9 起不显示
                        // 「一切正常 电量NN%」，右上角电量常驻即可。
                        if (osd_get_status() != OSD_ST_NONE) {
                            osd_set_status(OSD_ST_NONE, "");
                            ESP_LOGI(TAG, "首帧就绪，状态提示已清除");
                        }
                        osd_frame_enter();
                        memcpy(s_base_buf, fb, LCD_WIDTH * LCD_HEIGHT * 2);
                        osd_render(fb, LCD_WIDTH, LCD_HEIGHT);
                        lcd_flush(fb);
                        osd_frame_leave();
                        s_last_frame_ms = (uint32_t)(esp_timer_get_time() / 1000);
                        last_show = now;
                    }
                }
            }
            free(jpeg);
        }
        // 只有「非换台、非 OTA」导致的断流才报故障；换台时下一轮会重新置为「加载中」。
        // OTA 期间不要覆盖升级进度提示。
        if (s_channel == last_ch && !ota_is_busy()) {
            osd_set_status(OSD_ST_ERROR, "[故障] 无信号 换台");
        }
        jpeg_dec_close(dec);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    vTaskDelete(NULL);
}

/* ============ 音频任务 ============ */
static void audio_task(void* arg)
{
    vTaskDelay(pdMS_TO_TICKS(1000));  // 错开视频连接
    int last_ch = -1;
    while (s_playing) {
        if (last_ch != -1) vTaskDelay(pdMS_TO_TICKS(300));
        last_ch = s_channel;
        char url[128];
        snprintf(url, sizeof(url), "%s/audio/%d", TV_SERVER_URL, s_channel);
        esp_http_client_config_t cfg = { .url = url, .timeout_ms = 3000, .buffer_size = 2048 };
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (esp_http_client_open(client, 0) != ESP_OK) {
            esp_http_client_cleanup(client);
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        esp_http_client_fetch_headers(client);

        int16_t buf[1200];  // 100ms @ 24kHz
        uint32_t audio_last = (uint32_t)(esp_timer_get_time() / 1000);
        while (s_playing && s_channel == last_ch) {
            // OTA 擦写 Flash 期间不读流，让出网络与 CPU；连接保留，结束后续播
            if (ota_is_busy()) { vTaskDelay(pdMS_TO_TICKS(300)); continue; }
            int r = esp_http_client_read(client, (char*)buf, sizeof(buf));
            if (r > 0) {
                audio_last = (uint32_t)(esp_timer_get_time() / 1000);
            } else {
                if (r == 0 || s_channel != last_ch) break;
                if ((uint32_t)(esp_timer_get_time() / 1000) - audio_last >= VIDEO_STALL_MS) break;
                continue;
            }
            // 设备端本地音量增益：服务端给满幅 PCM，这里按 s_volume% 缩放，长按实时生效
            int vol = s_muted ? 0 : s_volume;
            if (vol < 100) {
                int n = r / 2;
                for (int i = 0; i < n; i++) {
                    buf[i] = (int16_t)((int32_t)buf[i] * vol / 100);
                }
            }
            size_t written = 0;
            i2s_channel_write(s_tx_chan, buf, r, &written, pdMS_TO_TICKS(1000));
        }
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    vTaskDelete(NULL);
}

/* ============ 启动 ============ */
/* 无视频帧时补刷 OSD：从干净底图恢复后重新叠加并刷屏。
 * 加载中/故障提示、动画省略号、故障计时、右上角电量因此在开机和卡流阶段
 * 也能持续刷新 —— 用户能明确看到设备还在响应，而不是死机。 */
static void osd_task(void* arg)
{
    uint8_t* fb = s_frame_buf;   // 已在 lcd_init 中对齐，勿再二次对齐
    while (s_playing) {
        vTaskDelay(pdMS_TO_TICKS(100));
        if (!osd_need_refresh(s_last_frame_ms)) continue;
        osd_frame_enter();
        memcpy(fb, s_base_buf, LCD_WIDTH * LCD_HEIGHT * 2);
        osd_render(fb, LCD_WIDTH, LCD_HEIGHT);
        lcd_flush(fb);
        osd_frame_leave();
    }
    vTaskDelete(NULL);
}

void tv_app_start(void)
{
    // NVS（沿用已有分区，WiFi 配置已持久化在里面）
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // 屏幕先于 WiFi 初始化：连 WiFi 的几十秒里就能显示「[加载中] 连接WiFi」
    lcd_init();
    osd_init();
    battery_init();
    // 首刷：显示开机画面（lcd_init 里已把 logo 拷入底图；s_base_buf 本身已 64 对齐）
    lcd_flush(s_base_buf);
    xTaskCreatePinnedToCore(osd_task, "tv_osd", 4096, NULL, 4, NULL, 0);

    osd_set_status(OSD_ST_LOADING, "[加载中] 连接WiFi");
    wifi_init();
    ota_init();           // WiFi 就绪后启动在线升级服务（串口/OSD 会显示升级地址）
    audio_init();
    keys_init();

    osd_set_status(OSD_ST_LOADING, "[加载中] 读取频道列表");
    if (!fetch_channels()) {
        ESP_LOGE(TAG, "无法获取频道列表，将尝试直接播放 0 台");
        osd_set_status(OSD_ST_ERROR, "[故障] 频道列表失败");
        s_channel_count = 1;
    }

    xTaskCreatePinnedToCore(video_task, "tv_video", 8192, NULL, 5, NULL, 1);
    xTaskCreatePinnedToCore(audio_task, "tv_audio", 6144, NULL, 5, NULL, 0);
    ESP_LOGI(TAG, "纯电视播放器已启动。OSD: 加载中/故障常驻, 动作提示1.8秒, 右上角电量常驻");
}
