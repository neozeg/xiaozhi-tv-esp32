# xiaozhi-tv-esp32

星智 Cube 1.54TFT WiFi（小智 AI）板子的**纯电视直播固件**：只做电视，不含小智语音对话。

配套的服务端源码在独立仓库：<https://github.com/neozeg/xiaozhi-tv-server>。

## 为什么要独立一版

集成版（小智 + 电视）里 LVGL 动画、AFE 唤醒词、MQTT/WebSocket/TTS 会持续抢 CPU 和 I2S，
实测"有画面但卡"。本工程把这些全部去掉：

- 无 Application / AFE / MCP / MQTT / LVGL / assets / 语音模型
- JPEG 解码到 PSRAM 单缓冲，`esp_lcd_panel_draw_bitmap()` 直刷 ST7789（**RGB565_BE**）
- PCM 直写 I2S，24kHz mono
- 中文 OSD 用随固件编译的精简点阵字库，不依赖 LVGL
- 固件约 1.1MB；实测稳定 10fps

## 硬件

| 项 | 值 |
|---|---|
| 主控 | ESP32-S3，16MB Flash，8MB OPI PSRAM |
| 屏幕 | ST7789 240×240 7PIN SPI，40MHz |
| LCD | SCK=9, MOSI=10, DC=8, CS=14, RST=18, BL=13 |
| I2S | DOUT=7, BCLK=15, LRCK=16 |
| 按键 | BOOT=GPIO0, VOL+=GPIO40, VOL-=GPIO39 |
| 电池 | ADC2_CH6 分压采样；充电状态 GPIO38（高电平=充电中） |

电池换算表照抄小智官方 `PowerManager`（1970→0% … 2430→100%，3 次滑动平均，2 秒轮询）。

## 前置条件

**本工程不含配网功能**，它直接读取小智固件保存在 NVS 里的 WiFi 凭据
（namespace `wifi`，key `ssid`/`password` 及 `ssid1`/`password1`… 最多 10 组，逐组尝试）。
请先用小智固件配好网，再烧录本程序；烧录时**不要擦除 NVS 分区**（0x9000）。

分区表 `partitions.csv` 只有 nvs / phy_init / factory(2MB)，没有 assets 分区。

## 编译与烧录

环境：ESP-IDF 5.4+（开发时用 6.1.0），目标 `esp32s3`。

```bash
idf.py set-target esp32s3
idf.py build
idf.py -p <串口> flash monitor
```

`sdkconfig.defaults` 已配好 OPI PSRAM、16MB Flash、240MHz、自定义分区表，
无需手工 menuconfig。组件依赖只有 `espressif/esp_new_jpeg`（见 `main/idf_component.yml`），
首次构建会自动下载到 `managed_components/`（不入库）。`main/CMakeLists.txt` 需要
`esp_adc` 组件（电池采样）。

### 改服务器地址

`main/tv.c` 顶部：

```c
#ifndef TV_SERVER_URL
#define TV_SERVER_URL "http://192.168.6.212:1906"
#endif
```

支持编译时覆盖（推荐，方便多环境开发）：

```bash
idf.py build -DTV_SERVER_URL='"http://192.168.6.100:1906"'
```

也可以在 `CMakeLists.txt` 里加 `add_compile_definitions(TV_SERVER_URL="...")`。

## 按键

| 按键 | 短按 | 长按（800ms） |
|---|---|---|
| VOL+ (GPIO40) | 下一台 | 音量 +5% |
| VOL- (GPIO39) | 上一台 | 音量 -5% |
| BOOT (GPIO0) | 切换频道组 | 静音 |

每次换台（含切组和开机首播）会在画面底部显示 `[频道组]-[频道名]`，3 秒后自动消失。

## 屏幕 OSD（状态提示 + 电量）

三个互不重叠的区域：

| 区域 | 内容 | 生命周期 |
|---|---|---|
| 底部 26px 黑条 | `[频道组]-[频道名]` | 3 秒 |
| 居中 28px 横幅 | 黄色 `[加载中] …`（带动态省略号）<br>红色 `[故障] …`（带持续秒数） | **一直显示**，直到状态被覆盖 |
| 居中 28px 横幅 | 绿色 `一切正常 电量NN%` | **5 秒**后消失 |
| 右上角 | 电池图标 + 百分比（≤20% 红、充电黄、正常绿；未就绪显示 `--%`） | 默认常驻 |

状态迁移：开机/切台 → `LOADING`；首帧成功解码 → `OK`（5 秒）；
卡流、HTTP 失败、解码失败、WiFi 断开、频道列表失败 → `ERROR`（常驻，直到重新出帧）。
编译开关 `main/osd.c` 的 `OSD_BATTERY_ALWAYS_ON`（默认 1）改成 0 可让右上角电量
只在有提示/换台条时显示。

**关键实现**：无视频帧时 JPEG 不会覆盖帧缓冲，OSD 若只在解码后渲染就永远画不出来。
因此 `tv.c` 保存一份干净底图 `s_base_buf`，独立的 `osd_task` 在视频超过 350ms 没出帧时
（每 200ms）从底图恢复、重新叠加 OSD 并刷屏 —— 这就是「加载中 / 故障」能一直显示、
且带动画和计时的原因。`osd_frame_enter/leave()` 保护帧缓冲与 SPI 刷屏的并发。

所有状态文案见 `main/tv.c` 里的 `osd_set_status()` 调用；串口会打印 `OSD 状态: …` 便于验证。

## OSD 中文字库

字库是生成物，新增频道名或状态文案用字时重新跑一次：

```bash
# 1. 若改了状态文案，把新汉字加进 tools/gen_osd_font.py 的 EXTRA_CHARS
# 2. 从服务端取全部频道名并生成 main/osd_font.h（同时刷新 tools/osd_chars.txt 缓存）
python tools/gen_osd_font.py --url http://<服务器IP>:1906
# 3. 本地预览四种状态版式 + 检查文本是否超界
python tools/preview_osd.py
```

`EXTRA_CHARS` 专门收录状态提示用到的汉字（加载中/故障/一切正常/电量等），
避免只依赖频道名字符集时烧录后显示成 `?`。生成脚本按 4~6 位 hex 码点解析。

## 目录

```
CMakeLists.txt / sdkconfig.defaults / partitions.csv / dependencies.lock
main/
  main.cc            app_main 入口
  tv.c / tv.h        WiFi、HTTP 拉流、JPEG 解码、刷屏、I2S、按键、OSD 状态迁移
  osd.c / osd.h      频道条 / 状态横幅 / 电量绘制、互斥锁、无帧补刷判定
  battery.c / h      ADC2_CH6 + GPIO38 电量轮询
  osd_font.h         生成的点阵字库
  CMakeLists.txt / idf_component.yml
tools/
  gen_osd_font.py / preview_osd.py / osd_chars.txt / osd_preview.png / osd_bars.png
docs/
  纯电视版说明.md    完整开发日志（v1~v8 的改动、踩坑、烧录与回退）
```

## 已知坑（改代码前先看）

- **失效直播源会让设备"假死"**：服务端对拉不到流的频道会建立 HTTP 连接但不发帧。若 `read_exact()` 直接阻塞在 `esp_http_client_read()`（旧版 `timeout_ms=20000`），`video_task` 无法感知 `s_channel` 变化，画面冻结、按键无效。现在用 `VIDEO_HTTP_TIMEOUT_MS=1500` + 可中断的 `read_exact()` + `VIDEO_STALL_MS=5000` 连续无数据重连；音频任务同样处理。
- **无帧时不能反复叠加 OSD**：半透明黑底和文字会在静止画面上累积变脏，必须先 `memcpy(fb, s_base_buf, …)` 从干净底图恢复。
- JPEG 输出必须是 `JPEG_PIXEL_FORMAT_RGB565_BE`；用 LE 会花屏。RGB565_BE 做半透明混合读回要按 `(fb[i]<<8)|fb[i+1]`。
- 频道列表 JSON 里 `"name": "..."` 冒号后可能有空格，解析要跳过空白。
- 频道列表响应不能太大，服务端已限制 200 条；设备端用**数组索引**请求 `/video/<id>`，服务端单方面剔除频道会导致索引错位。
- 按键引脚按小智原版 `config.h`：GPIO0/40/39，不是 GPIO1/2。
- 帧缓冲和干净底图都必须放 PSRAM（各 115KB），SRAM 放不下。
- ADC 读取偶尔会失败（射频忙），`battery.c` 保持上次值而不 abort。

## 注意

`docs/纯电视版说明.md` 是开发过程日志，里面保留了一些当时的本机路径、
串口号和局域网 IP 示例，实际使用时按自己的环境替换。
