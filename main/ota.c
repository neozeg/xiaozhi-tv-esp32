/**
 * OTA 在线烧录：设备端起一个轻量 HTTP 服务，浏览器打开设备 IP 即可上传
 * 新固件（.bin）。固件流式写入另一个 app 分区，校验通过后切换启动分区并重启。
 *
 *   A/B 分区：ota_0 <-> ota_1，当前运行的分区永远不被覆盖，
 *   升级失败可重新上传；只有 esp_ota_set_boot_partition 成功才切换。
 *
 * 接口：
 *   GET  /                 上传页面（浏览器）
 *   POST /api/ota          上传固件二进制（Content-Length = 文件大小）
 *   GET  /api/ota/status   返回 JSON：版本 / 当前分区 / 启动分区 / busy
 *
 * 上传示例（命令行）：
 *   curl --data-binary @xingzhi-tv.bin http://<设备IP>/api/ota
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_system.h"
#include "esp_netif.h"
#include "esp_http_server.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"

#include "osd.h"
#include "ota.h"

#define TAG "OTA"

#define OTA_BUF_SIZE     4096
#define OTA_MAX_SIZE     (4 * 1024 * 1024)   // app 分区 4MB，留一点余量

static httpd_handle_t s_server = NULL;
static volatile bool s_busy = false;

bool ota_is_busy(void)
{
    return s_busy;
}

/* ---------------- 上传页面 ---------------- */
static const char* OTA_PAGE =
    "<!doctype html><html lang='zh'><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>星智电视 在线升级</title>"
    "<style>body{font-family:sans-serif;margin:32px;max-width:520px}"
    "h2{color:#0a7}button{background:#0a7;color:#fff;border:0;padding:10px 20px;"
    "font-size:16px;border-radius:6px;cursor:pointer}#msg{margin-top:16px;color:#444}"
    "input{margin:12px 0}</style></head><body>"
    "<h2>星智电视 在线升级</h2>"
    "<p>选择编译生成的 app bin 文件（约 1~4MB），点击升级。设备会自动重启。</p>"
    "<input type='file' id='f' accept='.bin'><br>"
    "<button onclick='up()'>开始升级</button>"
    "<div id='msg'></div>"
    "<script>"
    "function up(){"
    " var f=document.getElementById('f').files[0];"
    " if(!f){document.getElementById('msg').innerText='请先选择 bin 文件';return;}"
    " var x=new XMLHttpRequest();"
    " x.open('POST','/api/ota');"
    " x.upload.onprogress=function(e){if(e.lengthComputable)"
    "  document.getElementById('msg').innerText='上传 '+Math.round(e.loaded*100/e.total)+'%';};"
    " x.onload=function(){document.getElementById('msg').innerText=x.responseText;};"
    " x.onerror=function(){document.getElementById('msg').innerText='网络错误';};"
    " x.send(f);"
    "}"
    "</script></body></html>";

static esp_err_t page_handler(httpd_req_t* req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, OTA_PAGE, strlen(OTA_PAGE));
}

/* ---------------- 状态查询 ---------------- */
static esp_err_t status_handler(httpd_req_t* req)
{
    const esp_partition_t* run = esp_ota_get_running_partition();
    const esp_partition_t* boot = esp_ota_get_boot_partition();
    char json[256];
    snprintf(json, sizeof(json),
             "{\"version\":\"%s\",\"running\":\"%s\",\"boot\":\"%s\",\"busy\":%s}",
             TV_FW_VERSION,
             run ? (const char*)run->label : "?",
             boot ? (const char*)boot->label : "?",
             s_busy ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json, strlen(json));
}

/* ---------------- 固件上传 ---------------- */
static esp_err_t ota_post_handler(httpd_req_t* req)
{
    if (s_busy) {
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "OTA busy");
        return ESP_OK;
    }
    s_busy = true;

    int total = req->content_len;
    if (total <= 0 || total > OTA_MAX_SIZE) {
        s_busy = false;
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad firmware size");
        return ESP_OK;
    }

    const esp_partition_t* target = esp_ota_get_next_update_partition(NULL);
    if (!target) {
        s_busy = false;
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no ota partition");
        return ESP_OK;
    }
    ESP_LOGI(TAG, "开始 OTA: %d 字节 -> 分区 %s", total, (const char*)target->label);

    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(target, OTA_SIZE_UNKNOWN, &handle);
    if (err != ESP_OK) {
        s_busy = false;
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota begin failed");
        return ESP_OK;
    }

    char text[64];
    snprintf(text, sizeof(text), "[OTA] 升级中 0%%");
    osd_set_status(OSD_ST_LOADING, text);

    char* buf = (char*)malloc(OTA_BUF_SIZE);
    if (!buf) {
        esp_ota_abort(handle);
        s_busy = false;
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
        return ESP_OK;
    }

    int got = 0;
    int last_step = -1;
    while (got < total) {
        int want = total - got;
        if (want > OTA_BUF_SIZE) want = OTA_BUF_SIZE;
        int r = httpd_req_recv(req, buf, want);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) { err = ESP_FAIL; break; }
        err = esp_ota_write(handle, buf, r);
        if (err != ESP_OK) break;
        got += r;
        int step = (got * 20) / total;   // 0..20，每 5% 刷新一次 OSD
        if (step != last_step) {
            last_step = step;
            snprintf(text, sizeof(text), "[OTA] 升级中 %d%%", got * 100 / total);
            osd_set_status(OSD_ST_LOADING, text);
        }
    }
    free(buf);

    if (err == ESP_OK && got == total) {
        err = esp_ota_end(handle);
    } else {
        esp_ota_abort(handle);
    }

    if (err != ESP_OK || got != total) {
        snprintf(text, sizeof(text), "[OTA] 失败 %s", esp_err_to_name(err));
        osd_set_status(OSD_ST_ERROR, text);
        ESP_LOGE(TAG, "OTA 失败: %s (收到 %d/%d)", esp_err_to_name(err), got, total);
        s_busy = false;
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota write failed");
        return ESP_OK;
    }

    err = esp_ota_set_boot_partition(target);
    if (err != ESP_OK) {
        snprintf(text, sizeof(text), "[OTA] 切换分区失败");
        osd_set_status(OSD_ST_ERROR, text);
        s_busy = false;
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "set boot failed");
        return ESP_OK;
    }

    osd_set_status(OSD_ST_OK, "[OTA] 成功 正在重启");
    httpd_resp_sendstr(req, "OTA 成功，设备即将重启…");
    ESP_LOGI(TAG, "OTA 成功，切换到 %s，3 秒后重启", (const char*)target->label);
    vTaskDelay(pdMS_TO_TICKS(3000));
    esp_restart();
    return ESP_OK;
}

/* ---------------- 启动 ---------------- */
void ota_init(void)
{
    /* 新分区首次启动处于 PENDING_VERIFY，主动标记有效，避免异常回滚 */
    const esp_partition_t* running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (running && esp_ota_get_state_partition(running, &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_ota_mark_app_valid_cancel_rollback();
        ESP_LOGI(TAG, "已确认当前固件有效，取消回滚标记");
    }

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192;
    cfg.max_uri_handlers = 6;
    cfg.recv_wait_timeout = 15;
    cfg.send_wait_timeout = 15;

    if (httpd_start(&s_server, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "HTTP 服务启动失败，OTA 不可用");
        return;
    }

    httpd_uri_t page = { .uri = "/",             .method = HTTP_GET,  .handler = page_handler };
    httpd_uri_t post = { .uri = "/api/ota",      .method = HTTP_POST, .handler = ota_post_handler };
    httpd_uri_t stat = { .uri = "/api/ota/status", .method = HTTP_GET, .handler = status_handler };
    httpd_register_uri_handler(s_server, &page);
    httpd_register_uri_handler(s_server, &post);
    httpd_register_uri_handler(s_server, &stat);

    esp_netif_ip_info_t ip;
    esp_netif_t* sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta && esp_netif_get_ip_info(sta, &ip) == ESP_OK) {
        ESP_LOGI(TAG, "OTA 升级地址: http://" IPSTR "/", IP2STR(&ip.ip));
        char text[64];
        snprintf(text, sizeof(text), "[OTA] " IPSTR, IP2STR(&ip.ip));
        osd_set_status(OSD_ST_OK, text);   // 显示 5 秒升级地址
    }
    ESP_LOGI(TAG, "OTA 就绪，固件版本 %s", TV_FW_VERSION);
}
