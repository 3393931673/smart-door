/* =====================================================================
 * 【所在层】服务层（components/ota_service）
 * 【职责】HTTP 下载固件 -> 分块写入 OTA 分区 -> 校验 -> 切换启动分区 -> 重启，
 *         并通过 MQTT 上报升级结果。
 * 【被谁调用】main/main.c（is_ota_partition）、main/app_servo.c
 *             （init；收到 OTA_START 后调用 start_upgrade）。
 * 【调用了谁】esp_http_client、esp_ota_ops、esp_partition、esp_system、
 *             bemfa_mqtt、wifi_service、FreeRTOS 任务。
 * 【关键函数】http_event_handler、ota_task、ota_report、
 *             ota_service_init / start_upgrade / is_ota_partition。
 * 【新手注意】
 *   1. 分区表必须含 factory + ota_0 + ota_1 + otadata，否则没有可写分区；
 *   2. 固件 URL 必须是设备能访问的 http 地址（不要填本机 localhost）；
 *   3. OTA 任务栈 10240、超时 120s，固件过大或网速过慢会失败；
 *   4. esp_ota_end 之后 handle 不可再 abort，代码用 ota_started 区分。
 * ===================================================================== */
#include "ota_service.h"
#include "bemfa_mqtt.h"
#include "wifi_service.h"
#include "diag_log.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define OTA_HTTP_TIMEOUT_S 120

static const char *TAG = "ota_svc";
static char       *s_report_topic = NULL;
static volatile bool s_ota_active = false;

/* OTA 升级过程中的上下文 */
typedef struct {
    esp_ota_handle_t       handle;
    const esp_partition_t *partition;
    uint32_t               written;
    uint32_t               last_log;
    int                    total_size;
    bool                   ota_started;
} ota_ctx_t;

/**
 * HTTP 事件回调：
 *   - ON_HEADER : 记录 Content-Length，用于打印进度
 *   - ON_DATA   : 每收到一块数据就写入 OTA 分区
 */
static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    ota_ctx_t *ctx = (ota_ctx_t *)evt->user_data;

    switch (evt->event_id) {
    case HTTP_EVENT_ON_HEADER:
        if (ctx && evt->header_key && evt->header_value &&
            strcasecmp(evt->header_key, "Content-Length") == 0) {
            ctx->total_size = atoi(evt->header_value);
        }
        break;

    case HTTP_EVENT_ON_DATA:
        /* 每收到一块固件数据就写入 OTA 分区 */
        if (!ctx || !ctx->ota_started || evt->data_len <= 0) {
            break;
        }
        if (esp_ota_write(ctx->handle, evt->data, evt->data_len) != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write failed");
            return ESP_FAIL;
        }
        ctx->written += (uint32_t)evt->data_len;
        /* 每累计 10KB 打印一次进度，避免刷屏 */
        if (ctx->written - ctx->last_log >= 10 * 1024) {
            ctx->last_log = ctx->written;
            if (ctx->total_size > 0) {
                uint32_t pct = ctx->written * 100 / (uint32_t)ctx->total_size;
                ESP_LOGI(TAG, "downloaded %lu/%d bytes (%lu%%)",
                         (unsigned long)ctx->written, ctx->total_size,
                         (unsigned long)pct);
            } else {
                ESP_LOGI(TAG, "downloaded %lu bytes",
                         (unsigned long)ctx->written);
            }
        }
        break;

    case HTTP_EVENT_ERROR:
        ESP_LOGE(TAG, "HTTP client error");
        break;

    default:
        break;
    }
    return ESP_OK;
}

static void ota_report(const char *json)
{
    if (s_report_topic && wifi_service_is_connected()) {
        bemfa_mqtt_publish(s_report_topic, json);
    }
}

/**
 * OTA 升级任务：
 *   HTTP 下载固件 -> 写入 OTA 分区 -> 校验 -> 切换启动分区 -> 重启
 */
static void ota_task(void *arg)
{
    char *firmware_url = (char *)arg;
    ota_ctx_t ctx = { 0 };
    esp_err_t ret = ESP_OK;
    char report[128];

    ESP_LOGI(TAG, "=== OTA upgrade started ===");
    ESP_LOGI(TAG, "firmware URL: %s", firmware_url);

    /* 1. 选择下一个 OTA 分区 */
    ctx.partition = esp_ota_get_next_update_partition(NULL);
    if (!ctx.partition) {
        /* 分区表没有 ota_0/ota_1，或都已被判为无效 */
        DIAG_E(DIAG_MOD_OTA, ESP_ERR_NOT_FOUND, "no available OTA partition");
        ESP_LOGE(TAG, "no available OTA partition");
        ret = ESP_ERR_NOT_FOUND;
        goto done;
    }
    ESP_LOGI(TAG, "target partition: %s, size=%lu",
             ctx.partition->label, (unsigned long)ctx.partition->size);

    /* 2. 开始 OTA 写入 */
    ret = esp_ota_begin(ctx.partition, OTA_SIZE_UNKNOWN, &ctx.handle);
    if (ret != ESP_OK) {
        /* 常见原因：分区太小、固件不合法、已有 OTA 在进行 */
        DIAG_E(DIAG_MOD_OTA, ret, "esp_ota_begin failed: %s", esp_err_to_name(ret));
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(ret));
        goto done;
    }
    ctx.ota_started = true;

    /* 3. 下载固件（支持 http 和 https；https 用内置根证书包校验） */
    esp_http_client_config_t http_cfg = {
        .url           = firmware_url,
        .timeout_ms    = OTA_HTTP_TIMEOUT_S * 1000,
        .event_handler = http_event_handler,
        .user_data     = &ctx,
        /* https 时用 ESP-IDF 内置的 Mozilla 根证书包验证服务器证书 */
        .crt_bundle_attach      = esp_crt_bundle_attach,
        /* 允许 3 次重定向（例如 http -> https） */
        .max_redirection_count  = 3,
    };

    esp_http_client_handle_t client = esp_http_client_init(&http_cfg);
    if (!client) {
        DIAG_E(DIAG_MOD_OTA, ESP_FAIL, "HTTP client init failed");
        ESP_LOGE(TAG, "HTTP client init failed");
        ret = ESP_FAIL;
        goto done;
    }

    ret = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (ret != ESP_OK) {
        /* 网络错误/超时：下载过程中断 */
        DIAG_E(DIAG_MOD_OTA, ret, "HTTP download failed: %s", esp_err_to_name(ret));
        ESP_LOGE(TAG, "HTTP download failed: %s", esp_err_to_name(ret));
        goto done;
    }
    if (status != 200) {
        /* 服务器返回非 200（404/403 等），不能当作固件 */
        DIAG_E(DIAG_MOD_OTA, status, "HTTP status %d", status);
        ESP_LOGE(TAG, "HTTP status %d", status);
        ret = ESP_FAIL;
        goto done;
    }

    ESP_LOGI(TAG, "download complete, %lu bytes", (unsigned long)ctx.written);

    /* 4. 结束 OTA 写入（会校验镜像） */
    ret = esp_ota_end(ctx.handle);
    if (ret != ESP_OK) {
        DIAG_E(DIAG_MOD_OTA, ret, "esp_ota_end failed: %s", esp_err_to_name(ret));
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(ret));
        goto done;
    }
    ctx.ota_started = false;   /* handle 已被消费，不能再 abort */

    /* 5. 设置新的启动分区 */
    ret = esp_ota_set_boot_partition(ctx.partition);
    if (ret != ESP_OK) {
        DIAG_E(DIAG_MOD_OTA, ret, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(ret));
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s",
                 esp_err_to_name(ret));
        goto done;
    }

    DIAG_I(DIAG_MOD_OTA, 0, "OTA 升级成功，%lu 字节",
           (unsigned long)ctx.written);
    ESP_LOGI(TAG, "=== OTA upgrade success, rebooting ===");
    snprintf(report, sizeof(report),
             "{\"cmd\":\"OTA_SUCCESS\",\"size\":%lu}",
             (unsigned long)ctx.written);
    ota_report(report);

    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();

done:
    /* 只有真正处于写入中才需要 abort；成功后 handle 已被 end 消费 */
    if (ctx.ota_started) {
        esp_ota_abort(ctx.handle);
    }
    snprintf(report, sizeof(report),
             "{\"cmd\":\"OTA_FAIL\",\"error\":\"%s\"}", esp_err_to_name(ret));
    ota_report(report);

    ESP_LOGW(TAG, "OTA stopped: %s", esp_err_to_name(ret));
    s_ota_active = false;
    free(firmware_url);
    vTaskDelete(NULL);
}

esp_err_t ota_service_init(const char *report_topic)
{
    if (s_report_topic) {
        free(s_report_topic);
        s_report_topic = NULL;
    }
    if (report_topic) {
        s_report_topic = strdup(report_topic);
        if (!s_report_topic) {
            return ESP_ERR_NO_MEM;
        }
    }
    ESP_LOGI(TAG, "OTA service initialized");
    return ESP_OK;
}

esp_err_t ota_service_start_upgrade(const char *firmware_url)
{
    if (!firmware_url) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_ota_active) {
        /* 已有升级任务在跑，直接拒绝，避免并发写同一分区 */
        ESP_LOGW(TAG, "OTA already in progress, ignoring");
        return ESP_ERR_INVALID_STATE;
    }
    if (!wifi_service_is_connected()) {
        /* 没有网络无法下载，提前返回 */
        ESP_LOGE(TAG, "WiFi not connected, cannot start OTA");
        return ESP_ERR_INVALID_STATE;
    }

    /* 复制 URL 交给新任务，任务结束时自行 free */
    char *url_copy = strdup(firmware_url);
    if (!url_copy) {
        return ESP_ERR_NO_MEM;
    }

    s_ota_active = true;
    /* 升级是耗时流程（HTTPS 握手较吃栈），单独起 10240 字节栈的任务执行 */
    if (xTaskCreate(ota_task, "ota_task", 10240, url_copy, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "failed to create OTA task");
        s_ota_active = false;
        free(url_copy);
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "OTA task started");
    return ESP_OK;
}

bool ota_service_is_ota_partition(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running) {
        return false;
    }
    return (strncmp(running->label, "ota_", 4) == 0);
}
