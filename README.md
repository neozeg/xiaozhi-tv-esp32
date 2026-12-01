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

分区表 `partitions.csv`：nvs / phy_init / otadata / **ota_0(4MB)** / **ota_1(4MB)**，没有 assets 分区。
v10 起采用 OTA A/B 双 app 分区（无 factory 分区），app 分区各 4MB，NVS 仍在 0x9000 不受影响。

## 在线升级（OTA，v10 起）

固件内置 HTTP 升级服务，**刷一次 v10 之后不再需要 USB 烧录**：

1. 设备开机连上 WiFi 后，串口打印升级地址，屏幕中间也会短暂显示 5 秒：

   ```
   OTA: OTA 升级地址: http://192.168.x.x/
   ```

2. 电脑浏览器打开 `http://<设备IP>/`，选择编译生成的 `xiaozhi_tv_standalone.bin`，点「开始升级」；
   或命令行：`curl --data-binary @xiaozhi_tv_standalone.bin http://<设备IP>/api/ota`
3. 设备屏幕显示 `[OTA] 升级中 NN%`，写完自动校验、切换启动分区并重启。

接口：

| 接口 | 说明 |
|---|---|
| `GET /` | 上传页面 |
| `POST /api/ota` | 固件二进制（Content-Length = 文件大小） |
| `GET /api/ota/status` | JSON：`{"version":"v10-ota","running":"ota_0","boot":"ota_0","busy":false}` |

实现细节（`main/ota.c`）：

- A/B 分区：当前运行的分区永远不被覆盖，升级写到另一个分区，`esp_ota_end` 校验
  通过才 `esp_ota_set_boot_partition`；失败时旧固件原样保留，重新上传即可。
- 升级期间 `ota_is_busy()` 为真，video/audio 任务暂停取流（避免擦写 Flash 时 XIP
  卡顿、视频故障提示覆盖进度条），OSD 由 `osd_task` 持续补刷 `[OTA] 升级中 NN%`。
- 新分区首次启动处于 `PENDING_VERIFY`，`ota_init()` 会主动
  `esp_ota_mark_app_valid_cancel_rollback()`，避免意外回滚。
- 无鉴权，仅限可信局域网使用。固件版本号在 `main/ota.h` 的 `TV_FW_VERSION`，发版手工 +1。

## 编译与烧录

环境：ESP-IDF 5.4+（开发时用 6.1.0），目标 `esp32s3`。

```bash
idf.py set-target esp32s3
idf.py build
idf.py -p <串口> flash monitor
```

> **v10 分区表变了（factory → ota_0/ota_1）**：从 v9 及更早版本升级时，
> `idf.py flash` 会自动写入 bootloader / 分区表 / `ota_data_initial.bin`(0x10000) / app(0x20000)，
> NVS(0x9000) 不会被碰。手动 esptool 等价命令：
>
> ```bash
> python -m esptool --chip esp32s3 --port COM4 --baud 921600 write_flash \
>   0x0 bootloader.bin 0x8000 partition-table.bin 0x10000 ota_data_initial.bin 0x20000 xiaozhi_tv_standalone.bin
> ```
>
> **app 必须写到 0x20000（ota_0），otadata 必须写 0x10000**；沿用旧地址 0x10000 会把
> 固件当成 otadata 覆盖掉，设备无法启动。之后升级都走上面的 OTA，不再动 USB。

`sdkconfig.defaults` 已配好 OPI PSRAM、16MB Flash、240MHz、自定义分区表，
无需手工 menuconfig。组件依赖只有 `espressif/esp_new_jpeg`（见 `main/idf_component.yml`），
首次构建会自动下载到 `managed_components/`（不入库）。`main/CMakeLists.txt` 需要
`esp_adc`（电池采样）、`esp_http_server` + `app_update`（OTA）。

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

| 按键 | 短按 | 长按（800ms，VOL 连续调整） |
|---|---|---|
| VOL+ (GPIO40) | 下一频道 | 音量 +5% |
| VOL- (GPIO39) | 上一频道 | 音量 -5% |
| BOOT (GPIO0) | 下一组 | 上一组 |

六个功能（上一/下一频道、音量+/−、上一/下一组）**触发时都会在左上角 OSD 显示 1.8 秒**：
`上一频道`、`下一频道`、`音量+ 15%`、`音量- 10%`、`上一组 [卫视]`、`下一组 [香港]`。
每次换台还会在底部显示 `[频道组]-[频道名]`，3 秒后消失。

> v9 起 BOOT 长按由「静音」改为「上一组」，这样 3 个按键的短/长按正好对应 6 个动作。
> 需要静音的话在 `key_task` 长按分支里把 `switch_group(-1)` 换回 `s_muted = !s_muted`。

## 屏幕 OSD（状态提示 + 电量）

四个互不重叠的区域：

| 区域 | 内容 | 生命周期 |
|---|---|---|
| 底部 26px 黑条 | `[频道组]-[频道名]` | 3 秒 |
| 居中 28px 横幅 | 黄色 `[加载中] …`（带动态省略号）<br>红色 `[故障] …`（带持续秒数） | **一直显示**，直到状态被覆盖 |
| 左上角 | 青色按键动作：`上一频道` / `下一频道` / `音量+ NN%` / `音量- NN%` / `上一组 [组名]` / `下一组 [组名]` | **1.8 秒** |
| 右上角 | 电池图标 + 百分比（≤20% 红、充电黄、正常绿；未就绪显示 `--%`） | 默认常驻 |

**v9 起不再显示「一切正常 电量NN%」横幅**：首帧成功解码后直接清掉状态横幅，
正常播放时屏幕只有画面和右上角电量。

状态迁移：开机/切台 → `LOADING`；首帧成功解码 → `NONE`（无横幅）；
卡流、HTTP 失败、解码失败、WiFi 断开、频道列表失败 → `ERROR`（常驻，直到重新出帧）。
编译开关 `main/osd.c` 的 `OSD_BATTERY_ALWAYS_ON`（默认 1）改成 0 可让右上角电量
只在有提示/换台条/动作条时显示。

**关键实现**：无视频帧时 JPEG 不会覆盖帧缓冲，OSD 若只在解码后渲染就永远画不出来。
因此 `tv.c` 保存一份干净底图 `s_base_buf`，独立的 `osd_task` 在视频超过 350ms 没出帧时
（每 200ms）从底图恢复、重新叠加 OSD 并刷屏 —— 这就是「加载中 / 故障」能一直显示、
且带动画和计时的原因。`osd_frame_enter/leave()` 保护帧缓冲与 SPI 刷屏的并发。

状态文案见 `main/tv.c` 的 `osd_set_status()` 调用，动作文案见 `osd_show_action()` /
`osd_action_group()` / `osd_action_volume()`；串口会打印 `动作 OSD: …` 便于验证。

## OSD 中文字库

字库是生成物，新增频道名或状态文案用字时重新跑一次：

```bash
# 1. 若改了状态文案，把新汉字加进 tools/gen_osd_font.py 的 EXTRA_CHARS
# 2. 从服务端取全部频道名并生成 main/osd_font.h（同时刷新 tools/osd_chars.txt 缓存）
python tools/gen_osd_font.py --url http://<服务器IP>:1906
# 3. 本地预览六种状态版式 + 检查文本是否超界
python tools/preview_osd.py
```

`EXTRA_CHARS` 专门收录状态/动作提示用到的汉字（加载中/故障/上下一组/音量/上一频道等），
避免只依赖频道名字符集时烧录后显示成 `?`。生成脚本按 4~6 位 hex 码点解析。

## 目录

```
CMakeLists.txt / sdkconfig.defaults / partitions.csv / dependencies.lock
main/
  main.cc            app_main 入口
  tv.c / tv.h        WiFi、HTTP 拉流、JPEG 解码、刷屏、I2S、按键、OSD 状态迁移
  osd.c / osd.h      频道条 / 状态横幅 / 动作提示 / 电量绘制、互斥锁、无帧补刷判定
  battery.c / h      ADC2_CH6 + GPIO38 电量轮询
  ota.c / ota.h      OTA 在线烧录 HTTP 服务（A/B 分区切换、进度 OSD、版本接口）
  osd_font.h         生成的点阵字库
  CMakeLists.txt / idf_component.yml
tools/
  gen_osd_font.py / preview_osd.py / osd_chars.txt / osd_preview.png / osd_bars.png
docs/
  纯电视版说明.md    完整开发日志（v1~v9 的改动、踩坑、烧录与回退）
```

## 已知坑（改代码前先看）

- **画面上下分裂（上半在变、下半卡住）= SPI DMA 撕裂**：`esp_lcd_panel_draw_bitmap()` 只是把传输挂进 DMA 队列就返回，若不等传输完成就复用/覆盖帧缓冲，DMA 发到一半的帧会上下两截来自不同画面。v10 起 `lcd_flush()` 注册 `on_color_trans_done` 回调，刷屏后用信号量等 DMA 真正发完（约 23ms）才释放 frame 锁。所有刷屏点必须走 `lcd_flush()`，不要直接调 `esp_lcd_panel_draw_bitmap()`。
- **刷屏报 `spicommon_dma_setup_priv_buffer: Failed to allocate priv TX buffer`（整屏冻结）**：io_config 未开 `flags.psram_dma_direct` 时，驱动每次刷屏都要在**内部 RAM** 临时分配 115KB DMA 缓冲再 memcpy——平时勉强够用，v10 加入 HTTP 服务（httpd 任务栈 + lwIP 缓冲）后内部 RAM 紧张，连续分配失败、整屏刷不出去。修复：`.flags.psram_dma_direct = 1` 让 GDMA 直读 PSRAM（不再需要临时缓冲），同时**帧缓冲必须按 64 字节对齐**（PSRAM EDMA/cache 对齐要求，`heap_caps_malloc` 默认只有 8/16 对齐，代码里手动 `+63 & ~63`）。注意 IDF 6.1 的 `esp_lcd_panel_io_wait_all_done()` 已被移除，等 DMA 只能用 `on_color_trans_done` 回调。
- **失效直播源会让设备"假死"**：服务端对拉不到流的频道会建立 HTTP 连接但不发帧。若 `read_exact()` 直接阻塞在 `esp_http_client_read()`（旧版 `timeout_ms=20000`），`video_task` 无法感知 `s_channel` 变化，画面冻结、按键无效。现在用 `VIDEO_HTTP_TIMEOUT_MS=1500` + 可中断的 `read_exact()` + `VIDEO_STALL_MS=5000` 连续无数据重连；音频任务同样处理。
- **无帧时不能反复叠加 OSD**：半透明黑底和文字会在静止画面上累积变脏，必须先 `memcpy(fb, s_base_buf, …)` 从干净底图恢复。
- JPEG 输出必须是 `JPEG_PIXEL_FORMAT_RGB565_BE`；用 LE 会花屏。RGB565_BE 做半透明混合读回要按 `(fb[i]<<8)|fb[i+1]`。
- 频道列表 JSON 里 `"name": "..."` 冒号后可能有空格，解析要跳过空白。
- 频道列表响应不能太大，服务端**默认**已限制 200 条；设备端用**数组索引**请求 `/video/<id>`，服务端单方面剔除频道会导致索引错位。
- **切组绕回第一组不一定是逻辑错**：服务端 `/api/channels` 默认只发前 200 台（实测 7 组，广东组之后被截断），BOOT 切组到了最后一组自然循环回央视频。v9 起固件改请求 `/api/channels?full=1`（1258 台 / 63 组，约 258KB JSON 放 PSRAM 流式解析），并把 `CHANNEL_MAX` / `GROUP_MAX` / `CHANNELS_JSON_MAX` 提到 1400 / 96 / 320KB。`/video/<id>` 一直按服务端全量列表取流，索引天然对齐，无需改服务端。
- **按键 id 不能当换台步长用**：`key_state_t.id` 用 `-1/1/0` 区分 BOOT/VOL+/VOL−，旧代码短按直接 `switch_channel(k->id)`，VOL− 的 id=0 导致「上一频道」完全无动作。现在显式传 `+1/-1`。
- 按键引脚按小智原版 `config.h`：GPIO0/40/39，不是 GPIO1/2。
- 帧缓冲和干净底图都必须放 PSRAM（各 115KB），SRAM 放不下。
- ADC 读取偶尔会失败（射频忙），`battery.c` 保持上次值而不 abort。

## 注意

`docs/纯电视版说明.md` 是开发过程日志，里面保留了一些当时的本机路径、
串口号和局域网 IP 示例，实际使用时按自己的环境替换。
