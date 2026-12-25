/* =====================================================================
 * 【所在层】服务层（components/diag_log）
 * 【职责】把诊断日志发到巴法云 servo004，并把 E 级告警发到飞书机器人。
 * 【被谁调用】main/app_servo.c 的 app_servo_start() 调用 diag_upload_start()。
 * 【调用了谁】wifi_service、bemfa_mqtt、esp_http_client、esp_crt_bundle。
 * 【新手注意】
 *   1. 上传任务独立运行，不能阻塞 MQTT 回调；
 *   2. 飞书 webhook 只从 NVS 读取，不打印；
 *   3. E 级飞书告警 5 分钟最多一条，测试消息不受限。
 * ===================================================================== */
#include "diag_log.h"
#include "diag_internal.h"
#include "bemfa_mqtt.h"
#include "wifi_service.h"

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include <stdio.h>
#include <string.h>

#ifndef APP_DIAG_FW_VERSION
#define APP_DIAG_FW_VERSION "V3.9.0"
#endif
#ifndef APP_BEMFA_TOPIC_LOG
#define APP_BEMFA_TOPIC_LOG "servo004"
#endif

static const char *TAG = "diag_up";
static QueueHandle_t s_queue = NULL;
static TaskHandle_t  s_task = NULL;
static uint32_t      s_last_feishu_ms = 0;
/* 诊断模式截止时刻（0 = 未进入诊断模式，日志只进内存，不发巴法云） */
static uint32_t      s_session_deadline_ms = 0;

static const char *module_name(uint8_t m)
{
    switch (m) {
    case DIAG_MOD_WIFI:  return "WiFi";
    case DIAG_MOD_MQTT:  return "巴法云";
    case DIAG_MOD_OTA:   return "OTA";
    case DIAG_MOD_FP:    return "指纹";
    case DIAG_MOD_SERVO: return "舵机";
    case DIAG_MOD_CFG:   return "配置";
    default:             return "系统";
    }
}

static void json_escape(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) return;
    size_t o = 0;
    if (!src) src = "";
    for (; *src && o + 1 < cap; src++) {
        unsigned char c = (unsigned char)*src;
        if (c == '"' || c == '\\') {
            if (o + 2 >= cap) break;
            dst[o++] = '\\';
            dst[o++] = (char)c;
        } else if (c == '\n') {
            if (o + 2 >= cap) break;
            dst[o++] = '\\';
            dst[o++] = 'n';
        } else if (c == '\r') {
            if (o + 2 >= cap) break;
            dst[o++] = '\\';
            dst[o++] = 'r';
        } else if (c == '\t') {
            if (o + 2 >= cap) break;
            dst[o++] = '\\';
            dst[o++] = 't';
        } else if (c < 0x20) {
            if (o + 1 >= cap) break;
            dst[o++] = '?';
        } else {
            dst[o++] = (char)c;
        }
    }
    dst[o] = '\0';
}

static bool feishu_send(const char *text)
{
    char url[256];
    if (!diag_get_webhook(url, sizeof(url))) {
        return false;
    }

    char escaped[800];
    json_escape(escaped, sizeof(escaped), text ? text : "");

    char body[1000];
    int n = snprintf(body, sizeof(body),
                     "{\"msg_type\":\"text\",\"content\":{\"text\":\"%s\"}}",
                     escaped);
    if (n <= 0 || (size_t)n >= sizeof(body)) {
        return false;
    }

    for (int attempt = 0; attempt < 2; attempt++) {
        esp_http_client_config_t cfg = {
            .url = url,
            .method = HTTP_METHOD_POST,
            .timeout_ms = 10000,
            .crt_bundle_attach = esp_crt_bundle_attach,
        };
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (!client) {
            return false;
        }
        esp_http_client_set_header(client, "Content-Type", "application/json");
        esp_http_client_set_post_field(client, body, (int)strlen(body));

        esp_err_t err = esp_http_client_perform(client);
        int status = esp_http_client_get_status_code(client);
        esp_http_client_cleanup(client);

        if (err == ESP_OK && status == 200) {
            return true;
        }
        ESP_LOGD(TAG, "feishu attempt %d failed: %s, status=%d",
                 attempt + 1, esp_err_to_name(err), status);
    }
    return false;
}

static void publish_record(const diag_rec_t *rec)
{
    /* 诊断模式没开就不往外发：日志照常进内存环形缓冲，需要时再拉 */
    if (!rec || !wifi_service_is_connected() || !diag_session_active()) {
        return;
    }

    /*
     * 只推这一条日志，不要再把整页重发一遍。
     * 原来这里调 diag_dump_page(0, "push", ...) 把第 0 页整体推出去：
     * 每产生一条日志就多发约 1KB，servo004 很快被重复内容刷满，
     * 既费流量，也让 App 拉取时混进大量用不上的副本。
     */
    char msg[160];
    json_escape(msg, sizeof(msg), rec->msg);
    char file[24];
    json_escape(file, sizeof(file), rec->file);

    char payload[400];
    int n = snprintf(payload, sizeof(payload),
                     "{\"cmd\":\"LOG\",\"v\":1,\"push\":1,\"lv\":\"%c\",\"mod\":\"%s\","
                     "\"msg\":\"%s\",\"file\":\"%s\",\"line\":%u,\"code\":%ld,\"up\":%lu}",
                     rec->level == DIAG_LV_E ? 'E' : (rec->level == DIAG_LV_W ? 'W' : 'I'),
                     module_name(rec->module), msg, file,
                     (unsigned)rec->line, (long)rec->code,
                     (unsigned long)(rec->uptime_ms / 1000));
    if (n <= 0 || (size_t)n >= sizeof(payload)) {
        return;
    }
    esp_err_t ret = bemfa_mqtt_publish(APP_BEMFA_TOPIC_LOG, payload);
    if (ret != ESP_OK) {
        ESP_LOGD(TAG, "publish log failed: %s", esp_err_to_name(ret));
    }
}

static void maybe_feishu(const diag_rec_t *rec, bool force)
{
    if (!rec || rec->level != DIAG_LV_E || !diag_webhook_configured()) {
        return;
    }

    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
    if (!force && s_last_feishu_ms != 0 &&
        (uint32_t)(now_ms - s_last_feishu_ms) < 300000u) {
        return;
    }

    char text[420];
    snprintf(text, sizeof(text),
             "【智能门禁告警】%s\n模块：%s\n位置：%s:%u\n错误码：%ld\n原因：%s",
             APP_DIAG_FW_VERSION, module_name(rec->module),
             rec->file, (unsigned)rec->line, (long)rec->code, rec->msg);

    if (feishu_send(text)) {
        s_last_feishu_ms = now_ms;
    }
}

static void diag_upload_task(void *arg)
{
    (void)arg;
    diag_rec_t rec;
    bool boot_done = false;

    while (1) {
        if (!boot_done && wifi_service_is_connected()) {
            diag_rec_t boot;
            if (diag_log_get_boot(&boot)) {
                publish_record(&boot);
                if (boot.level == DIAG_LV_E) {
                    maybe_feishu(&boot, true);
                }
            }
            boot_done = true;
        }

        if (xQueueReceive(s_queue, &rec, pdMS_TO_TICKS(2000)) == pdTRUE) {
            publish_record(&rec);
            if (rec.level == DIAG_LV_E) {
                maybe_feishu(&rec, false);
            }
        }
    }
}

void diag_upload_notify(const diag_rec_t *rec)
{
    if (!s_queue || !rec) return;
    (void)xQueueSend(s_queue, rec, 0);
}

bool diag_session_active(void)
{
    if (s_session_deadline_ms == 0) {
        return false;
    }
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    return (int32_t)(s_session_deadline_ms - now) > 0;
}

void diag_session_open(uint32_t seconds)
{
    if (seconds == 0) {
        diag_session_close();
        return;
    }
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    s_session_deadline_ms = now + seconds * 1000u;
}

void diag_session_close(void)
{
    s_session_deadline_ms = 0;
}

esp_err_t diag_upload_start(void)
{
    if (s_task) return ESP_OK;

    s_queue = xQueueCreate(8, sizeof(diag_rec_t));
    if (!s_queue) return ESP_ERR_NO_MEM;

    if (xTaskCreate(diag_upload_task, "diag_up", 10240, NULL, 3, &s_task) != pdPASS) {
        vQueueDelete(s_queue);
        s_queue = NULL;
        s_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t diag_test_webhook(void)
{
    if (!diag_webhook_configured()) {
        return ESP_ERR_INVALID_STATE;
    }
    char text[220];
    snprintf(text, sizeof(text),
             "【智能门禁】测试消息\n远程诊断已配置成功。\n固件：%s",
             APP_DIAG_FW_VERSION);
    return feishu_send(text) ? ESP_OK : ESP_FAIL;
}
