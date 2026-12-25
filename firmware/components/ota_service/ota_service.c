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
#include "mbedtls/sha256.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define OTA_HTTP_TIMEOUT_S 120
#define OTA_REQ_MAX_LEN    40
/* 备用下载源：jsDelivr 对 @release 标签的解析结果会长期缓存，purge 失败时
   主源仍会返回旧 bin（HTTP 200 但版本号没变）。raw 直连不吃 CDN 缓存。
   放在本文件而不是 app_config.h：组件默认看不到 main/ 目录下的头文件。 */
#define OTA_FIRMWARE_URL_FALLBACK \
    "https://raw.githubusercontent.com/3393931673/smart-door/release/firmware.bin"

static const char *TAG = "ota_svc";
static char       *s_report_topic = NULL;
static volatile bool s_ota_active = false;

/* OTA 升级任务参数（由 start_upgrade 分配，任务结束时释放） */
typedef struct {
    char *url;
    char  sha256[65];
    char  req[OTA_REQ_MAX_LEN + 1];
} ota_task_args_t;

/* OTA 升级过程中的上下文 */
typedef struct {
    esp_ota_handle_t       handle;
    const esp_partition_t *partition;
    uint32_t               written;
    uint32_t               last_log;
    int                    total_size;
    bool                   ota_started;
    bool                   sha_active;
    mbedtls_sha256_context sha_ctx;
    char                   expected_sha[65];
    char                   req[OTA_REQ_MAX_LEN + 1];
} ota_ctx_t;

static bool is_hex64(const char *s)
{
    if (!s || strlen(s) != 64) return false;
    for (int i = 0; i < 64; i++) {
        char c = s[i];
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!ok) return false;
    }
    return true;
}

/* 清空并重新开始计算 SHA-256（重试备用下载源时也要重置） */
static void sha_reset(ota_ctx_t *ctx)
{
    if (ctx->sha_active) {
        mbedtls_sha256_free(&ctx->sha_ctx);
        ctx->sha_active = false;
    }
    mbedtls_sha256_init(&ctx->sha_ctx);
    mbedtls_sha256_starts(&ctx->sha_ctx, 0);
    ctx->sha_active = true;
}

/* 计算最终摘要并与发布清单里的 SHA-256 比较 */
static bool sha_verify(ota_ctx_t *ctx)
{
    if (!ctx->sha_active) return false;
    uint8_t digest[32];
    mbedtls_sha256_finish(&ctx->sha_ctx, digest);
    mbedtls_sha256_free(&ctx->sha_ctx);
    ctx->sha_active = false;

    char got[65];
    for (int i = 0; i < 32; i++) {
        snprintf(got + i * 2, 3, "%02x", digest[i]);
    }
    got[64] = '\0';
    ESP_LOGI(TAG, "sha256=%s", got);
    return strcasecmp(got, ctx->expected_sha) == 0;
}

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
        if (ctx->sha_active) {
            mbedtls_sha256_update(&ctx->sha_ctx,
                                  (const unsigned char *)evt->data,
                                  (size_t)evt->data_len);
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
    ota_task_args_t *args = (ota_task_args_t *)arg;
    char *firmware_url = args->url;
    ota_ctx_t ctx = { 0 };
    esp_err_t ret = ESP_OK;
    char report[220];
    const char *fail_code = NULL;

    strlcpy(ctx.req, args->req, sizeof(ctx.req));
    strlcpy(ctx.expected_sha, args->sha256, sizeof(ctx.expected_sha));

    ESP_LOGI(TAG, "=== OTA upgrade started ===");
    ESP_LOGI(TAG, "firmware URL: %s, expect sha256=%s", firmware_url, ctx.expected_sha);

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
    sha_reset(&ctx);   /* 开始计算固件 SHA-256 */

    /* 3. 下载固件（支持 http 和 https；https 用内置根证书包校验）。
       主源 jsDelivr 失败（网络/非 200）时回退 raw.githubusercontent，
       避免 CDN 标签解析缓存导致设备始终下到旧包。 */
    const char *mirrors[2] = { firmware_url, OTA_FIRMWARE_URL_FALLBACK };
    int status = 0;
    for (int i = 0; i < 2; i++) {
        ESP_LOGI(TAG, "download source %d: %s", i + 1, mirrors[i]);

        esp_http_client_config_t http_cfg = {
            .url           = mirrors[i],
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
        status = esp_http_client_get_status_code(client);
        esp_http_client_cleanup(client);

        if (ret == ESP_OK && status == 200) break;

        /* 本次源失败：丢弃已写入的半包，换下一个源从头发起 */
        ESP_LOGW(TAG, "source %d failed (%s / HTTP %d)", i + 1,
                 esp_err_to_name(ret), status);
        if (i == 0) {
            esp_ota_abort(ctx.handle);
            ctx.ota_started = false;
            ctx.written     = 0;
            ret = esp_ota_begin(ctx.partition, OTA_SIZE_UNKNOWN, &ctx.handle);
            if (ret != ESP_OK) {
                DIAG_E(DIAG_MOD_OTA, ret, "esp_ota_begin retry failed: %s",
                       esp_err_to_name(ret));
                ESP_LOGE(TAG, "esp_ota_begin retry failed: %s", esp_err_to_name(ret));
                goto done;
            }
            ctx.ota_started = true;
            sha_reset(&ctx);   /* 重试下载源，哈希也要从头算 */
        }
    }

    if (ret != ESP_OK) {
        /* 网络错误/超时：所有源都失败，下载过程中断 */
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

    /* 3.5 校验固件 SHA-256 与发布清单一致，防止下载到被篡改/损坏/旧缓存固件 */
    if (!sha_verify(&ctx)) {
        ret = ESP_ERR_INVALID_CRC;
        fail_code = "SHA_MISMATCH";
        DIAG_E(DIAG_MOD_OTA, ret, "OTA 固件 SHA-256 与发布清单不一致，拒绝写入");
        ESP_LOGE(TAG, "firmware sha256 mismatch, refuse to boot it");
        goto done;
    }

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
    if (ctx.req[0]) {
        snprintf(report, sizeof(report),
                 "{\"cmd\":\"OTA_SUCCESS\",\"size\":%lu,\"req\":\"%s\"}",
                 (unsigned long)ctx.written, ctx.req);
    } else {
        snprintf(report, sizeof(report),
                 "{\"cmd\":\"OTA_SUCCESS\",\"size\":%lu}",
                 (unsigned long)ctx.written);
    }
    ota_report(report);

    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();

done:
    if (ctx.sha_active) {
        mbedtls_sha256_free(&ctx.sha_ctx);
        ctx.sha_active = false;
    }
    /* 只有真正处于写入中才需要 abort；成功后 handle 已被 end 消费 */
    if (ctx.ota_started) {
        esp_ota_abort(ctx.handle);
    }
    snprintf(report, sizeof(report),
             "{\"cmd\":\"OTA_FAIL\",\"error\":\"%s\",\"req\":\"%s\"}",
             fail_code ? fail_code : esp_err_to_name(ret), ctx.req);
    ota_report(report);

    ESP_LOGW(TAG, "OTA stopped: %s (%s)",
             fail_code ? fail_code : esp_err_to_name(ret),
             esp_err_to_name(ret));
    s_ota_active = false;
    free(args->url);
    free(args);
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

esp_err_t ota_service_start_upgrade(const char *firmware_url,
                                    const char *expected_sha256,
                                    const char *req_id)
{
    if (!firmware_url || !is_hex64(expected_sha256)) {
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

    /* 参数打包交给新任务，任务结束时自行 free */
    ota_task_args_t *args = (ota_task_args_t *)calloc(1, sizeof(*args));
    if (!args) {
        return ESP_ERR_NO_MEM;
    }
    args->url = strdup(firmware_url);
    if (!args->url) {
        free(args);
        return ESP_ERR_NO_MEM;
    }
    strlcpy(args->sha256, expected_sha256, sizeof(args->sha256));
    if (req_id) {
        /* 请求号只允许字母数字和 _-，避免破坏上报 JSON */
        size_t n = 0;
        for (const char *p = req_id; *p && n < OTA_REQ_MAX_LEN; p++) {
            char c = *p;
            bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                      (c >= 'A' && c <= 'Z') || c == '_' || c == '-';
            if (ok) args->req[n++] = c;
        }
        args->req[n] = '\0';
    }

    s_ota_active = true;
    /* 升级是耗时流程（HTTPS 握手较吃栈），单独起 10240 字节栈的任务执行 */
    if (xTaskCreate(ota_task, "ota_task", 10240, args, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "failed to create OTA task");
        s_ota_active = false;
        free(args->url);
        free(args);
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

bool ota_service_boot_is_pending_verify(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running) {
        return false;
    }
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(running, &state) != ESP_OK) {
        return false;
    }
    return (state == ESP_OTA_IMG_PENDING_VERIFY);
}

void ota_service_mark_running_valid(void)
{
    if (!ota_service_boot_is_pending_verify()) {
        return;
    }
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "[OTA] 新固件已联网运行正常，确认有效（取消自动回滚）");
    } else {
        ESP_LOGW(TAG, "mark app valid failed: %s", esp_err_to_name(err));
    }
}

void ota_service_rollback_and_reboot(void)
{
    ESP_LOGE(TAG, "[OTA] 新固件启动后未通过健康检查，回滚到旧固件并重启");
    /* 该 API 无论成功都会重启；失败返回时再手动重启 */
    esp_ota_mark_app_invalid_rollback_and_reboot();
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
}
