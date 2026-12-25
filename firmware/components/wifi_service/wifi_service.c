/* =====================================================================
 * 【所在层】服务层（components/wifi_service）
 * 【职责】初始化 Wi-Fi STA、监听事件、断线自动重连，并提供阻塞等待连接与状态查询。
 * 【被谁调用】main/app_servo.c（wifi_service_init / wait_connected），
 *             业务层通过 wifi_service_is_connected 判断是否可发 MQTT。
 * 【调用了谁】esp_netif、esp_event、esp_wifi、FreeRTOS 事件组。
 * 【关键函数】wifi_event_handler、wifi_service_init、
 *             wifi_service_wait_connected、wifi_service_is_connected。
 * 【新手注意】
 *   1. 事件回调运行在系统事件任务中，千万不要在里面做阻塞/耗时操作；
 *   2. SSID/密码长度不能超过 32/64 字节，超长会被截断导致连不上；
 *   3. 断线后这里只做简单重连，没有退避策略，信号差时会频繁重试。
 * ===================================================================== */
#include "wifi_service.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include <string.h>

#define WIFI_CONNECTED_BIT BIT0   /* 拿到 IP 时置位 */
/* 断线重连退避：2s 起步，指数增长，最长 60s，避免信号差时频繁重连耗电/刷日志 */
#define WIFI_RETRY_MIN_MS  2000
#define WIFI_RETRY_MAX_MS  60000

static const char *TAG = "wifi_svc";
static EventGroupHandle_t s_events = NULL;
static volatile bool      s_connected = false;
static esp_timer_handle_t s_retry_timer = NULL;
static uint32_t           s_retry_delay_ms = WIFI_RETRY_MIN_MS;

/* 定时器回调：等待退避时间后再发起重连，避免在事件回调里直接阻塞 */
static void wifi_retry_cb(void *arg)
{
    if (!s_connected) {
        esp_wifi_connect();
    }
}

static void wifi_schedule_reconnect(void)
{
    if (!s_retry_timer) {
        esp_wifi_connect();
        return;
    }
    esp_timer_stop(s_retry_timer);
    uint32_t delay_ms = s_retry_delay_ms;
    uint32_t next = s_retry_delay_ms * 2;
    if (next > WIFI_RETRY_MAX_MS) next = WIFI_RETRY_MAX_MS;
    s_retry_delay_ms = next;
    esp_timer_start_once(s_retry_timer, (uint64_t)delay_ms * 1000);
    ESP_LOGI(TAG, "%lu ms 后自动重连", (unsigned long)delay_ms);
}

/**
 * 统一事件回调：
 *  - STA_START          -> 主动发起连接
 *  - STA_DISCONNECTED   -> 自动重连（简单重连，不加重试策略）
 *  - GOT_IP             -> 置位 event group，唤醒 wait_connected
 */
static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        /* 驱动启动完成，主动发起一次连接 */
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        /* 掉线：清除标志并按退避间隔重连；reason 会被 diag_log 的 esp_log 钩子收进诊断日志 */
        s_connected = false;
        wifi_event_sta_disconnected_t *d = (wifi_event_sta_disconnected_t *)data;
        ESP_LOGW(TAG, "disconnected, reason=%d, will reconnect",
                 d ? d->reason : -1);
        wifi_schedule_reconnect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        /* 拿到 IP 才算真正连上，唤醒等待者 */
        s_connected = true;
        s_retry_delay_ms = WIFI_RETRY_MIN_MS;
        if (s_retry_timer) {
            esp_timer_stop(s_retry_timer);
        }
        ESP_LOGI(TAG, "[网络] Wi-Fi 已连接并获取到 IP");
        if (s_events) {
            xEventGroupSetBits(s_events, WIFI_CONNECTED_BIT);
        }
    }
}

esp_err_t wifi_service_init(const char *ssid, const char *password)
{
    s_events = xEventGroupCreate();
    if (!s_events) {
        /* 事件组创建失败通常是内存不足 */
        return ESP_ERR_NO_MEM;
    }

    /* 网络接口、事件循环、默认 STA 接口 */
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    /* Wi-Fi 驱动初始化 */
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    /* 注册事件回调 */
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    /* 重连退避定时器（单次触发用） */
    if (!s_retry_timer) {
        esp_timer_create_args_t timer_args = {
            .callback = wifi_retry_cb,
            .arg      = NULL,
            .name     = "wifi_retry",
        };
        esp_err_t ter = esp_timer_create(&timer_args, &s_retry_timer);
        if (ter != ESP_OK) {
            ESP_LOGW(TAG, "create retry timer failed: %s", esp_err_to_name(ter));
            s_retry_timer = NULL;
        }
    }

    /* 拷贝 SSID/密码到 Wi-Fi 配置结构（保留末尾 '\0'，故 -1） */
    wifi_config_t wc = { 0 };
    strncpy((char *)wc.sta.ssid,     ssid,     sizeof(wc.sta.ssid) - 1);
    strncpy((char *)wc.sta.password, password, sizeof(wc.sta.password) - 1);

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());   /* 触发 STA_START 事件 */

    ESP_LOGI(TAG, "starting, ssid=%s", ssid);
    return ESP_OK;
}

esp_err_t wifi_service_wait_connected(int timeout_ms)
{
    if (!s_events) return ESP_ERR_INVALID_STATE;

    /* timeout_ms < 0 表示无限等待；否则换算成 FreeRTOS tick */
    TickType_t ticks = (timeout_ms < 0) ? portMAX_DELAY
                                        : pdMS_TO_TICKS(timeout_ms);
    EventBits_t bits = xEventGroupWaitBits(s_events, WIFI_CONNECTED_BIT,
                                           pdFALSE, pdFALSE, ticks);
    return (bits & WIFI_CONNECTED_BIT) ? ESP_OK : ESP_ERR_TIMEOUT;
}

bool wifi_service_is_connected(void)
{
    return s_connected;
}
