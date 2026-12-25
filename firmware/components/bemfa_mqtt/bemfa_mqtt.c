/* =====================================================================
 * 【所在层】服务层（components/bemfa_mqtt）
 * 【职责】封装巴法云 MQTT 客户端：连接、按主题订阅、发布、把消息转交上层回调。
 * 【被谁调用】main/app_servo.c（set_callback/init/subscribe/publish），
 *             ota_service.c 通过 bemfa_mqtt_publish 上报升级结果。
 * 【调用了谁】esp-mqtt（esp_mqtt_client_init/start/subscribe/publish）。
 * 【关键函数/宏】mqtt_event_handler、subscribe_all、find_topic、
 *               bemfa_mqtt_init / subscribe / publish，BEMFA_BROKER_URI。
 * 【新手注意】
 *   1. 巴法云 ClientID 就是用户私钥，填错会连上但秒断；
 *   2. 事件里 topic/data 不带 '\0'，必须按 *_len 处理（见 find_topic）；
 *   3. 回调里不要阻塞，否则 MQTT 心跳发不出去会被服务器踢下线。
 * ===================================================================== */
#include "bemfa_mqtt.h"
#include "esp_log.h"
#include "esp_crt_bundle.h"
#include "mqtt_client.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * 巴法云 MQTT over TLS（9503，TLS 1.2/1.3）：
 * 明文 9501 会把 ClientID（= 用户私钥）和指令内容暴露给链路上的任何人，
 * 消费级产品必须走加密端口，并用 ESP-IDF 自带 Mozilla 根证书包校验证书。
 * 如遇到特殊网络环境需要回退明文，可改成 "mqtt://bemfa.com:9501"（不推荐）。
 */
#ifndef BEMFA_BROKER_URI
#define BEMFA_BROKER_URI  "mqtts://bemfa.com:9503"
#endif
#define BEMFA_MAX_TOPICS  8                          /* 最多订阅主题数 */

static const char *TAG = "bemfa_mqtt";
static esp_mqtt_client_handle_t s_client      = NULL;
static bemfa_mqtt_cb_t          s_cb          = NULL;
static volatile bool            s_connected   = false;
static char                    *s_topics[BEMFA_MAX_TOPICS];  /* 已订阅主题表 */
static int                      s_topic_count = 0;

/**
 * 把指令里的密码段打码后再打印，避免密码出现在串口日志和诊断日志里。
 * 指令格式约定为 "cmd:password:其余参数"，只隐藏第一个和第二个冒号之间那段；
 * 如果格式不符（没有两个冒号），则整体不显示，只报字节数。
 */
static void mask_payload(const char *in, int len, char *out, size_t out_size)
{
    /* V2 签名报文：只打印指令名和长度，不打印 data（可能含密码 / 名称 / webhook） */
    if (len >= 3 && memcmp(in, "V2:", 3) == 0) {
        int c1 = -1;
        for (int i = 3; i < len; i++) {
            if (in[i] == ':') { c1 = i; break; }
        }
        if (c1 > 3 && c1 < 30) {
            snprintf(out, out_size, "V2:%*s <已签名, %d 字节>", c1 - 3, in + 3, len);
        } else {
            snprintf(out, out_size, "V2:<已签名, %d 字节>", len);
        }
        return;
    }
    int c1 = -1, c2 = -1, colons = 0;
    for (int i = 0; i < len; i++) {
        if (in[i] == ':') {
            colons++;
            if (colons == 1) {
                c1 = i;
            } else if (colons == 2) {
                c2 = i;
                break;
            }
        }
    }
    if (c1 < 0 || c2 < 0) {
        snprintf(out, out_size, "<%d 字节，内容已隐藏>", len);
        return;
    }
    snprintf(out, out_size, "%.*s:***%s", c1 + 1, in, in + c2);
}

/**
 * 在已注册主题里查找回调 event 的 topic。
 * 事件里的 topic 不带 '\0'，只能按 topic_len 字节比较。
 */
static const char *find_topic(const char *topic, int len)
{
    for (int i = 0; i < s_topic_count; i++) {
        if ((int)strlen(s_topics[i]) == len &&
            memcmp(s_topics[i], topic, len) == 0) {
            return s_topics[i];
        }
    }
    return NULL;
}

/* 重连后把所有已注册主题重新订阅一遍 */
static void subscribe_all(void)
{
    for (int i = 0; i < s_topic_count; i++) {
        esp_mqtt_client_subscribe(s_client, s_topics[i], 1);
        ESP_LOGI(TAG, "subscribed: %s", s_topics[i]);
    }
}

/**
 * MQTT 事件回调。
 * 注意：这里只做「转交」，不做任何耗时操作。
 */
static void mqtt_event_handler(void *args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;
    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        /* 连接成功：标记状态，并把所有已注册主题补订阅一遍 */
        s_connected = true;
        ESP_LOGI(TAG, "[云] 已连接巴法云，可以接收指令了");
        subscribe_all();          /* 连接成功后统一订阅 */
        break;
    case MQTT_EVENT_DISCONNECTED:
        /* 断线由 esp-mqtt 自动重连，这里只更新状态 */
        s_connected = false;
        ESP_LOGW(TAG, "disconnected");
        break;
    case MQTT_EVENT_DATA: {
        /* 1. 匹配是哪个已注册主题 */
        const char *topic = find_topic(event->topic, event->topic_len);
        /* 2. 拷贝 payload 到栈缓冲并补 '\0'（截断超长消息，防止溢出） */
        char buf[384] = { 0 };   /* WEBHOOK 配置最长约 200 字节 */
        int n = event->data_len;
        if (n > (int)sizeof(buf) - 1) n = (int)sizeof(buf) - 1;
        memcpy(buf, event->data, n);
        char masked[384];
        mask_payload(buf, n, masked, sizeof(masked));
        ESP_LOGI(TAG, "[云] 收到指令：topic=%s 内容=%s",
                 topic ? topic : "?", masked);
        /* 3. 交给上层回调（topic 为注册表中的固定字符串，可为 NULL） */
        if (s_cb) {
            s_cb(topic, buf, n);
        }
        break;
    }
    default:
        break;
    }
}

esp_err_t bemfa_mqtt_init(const char *client_id)
{
    /* 巴法云认证：ClientID = 用户私钥，username/password 留空；TLS 用内置证书包校验 */
    esp_mqtt_client_config_t cfg = {
        .broker.address.uri                  = BEMFA_BROKER_URI,
        .broker.verification.crt_bundle_attach = esp_crt_bundle_attach,
        .credentials.client_id               = client_id,
        .session.keepalive                   = 60,
        /* 断线自动重连间隔：5s 起步，避免网络抖动时疯狂重连耗电 */
        .network.reconnect_timeout_ms        = 5000,
    };
    s_client = esp_mqtt_client_init(&cfg);
    if (!s_client) {
        /* 分配客户端失败，多为内存不足或参数非法 */
        ESP_LOGE(TAG, "client init failed");
        return ESP_FAIL;
    }
    /* 注册通配事件，所有 MQTT 事件都进入 mqtt_event_handler */
    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID,
                                   mqtt_event_handler, NULL);
    return esp_mqtt_client_start(s_client);
}

esp_err_t bemfa_mqtt_set_callback(bemfa_mqtt_cb_t cb)
{
    s_cb = cb;
    return ESP_OK;
}

esp_err_t bemfa_mqtt_subscribe(const char *topic)
{
    if (!topic) return ESP_ERR_INVALID_ARG;

    if (s_topic_count >= BEMFA_MAX_TOPICS) {
        /* 订阅表满了：需要调大 BEMFA_MAX_TOPICS */
        ESP_LOGE(TAG, "topic table full (%d)", BEMFA_MAX_TOPICS);
        return ESP_ERR_NO_MEM;
    }

    /* 已存在同名主题则直接返回（幂等） */
    for (int i = 0; i < s_topic_count; i++) {
        if (strcmp(s_topics[i], topic) == 0) {
            return ESP_OK;
        }
    }

    char *dup = strdup(topic);
    if (!dup) {
        ESP_LOGE(TAG, "strdup failed, out of memory");
        return ESP_ERR_NO_MEM;
    }
    s_topics[s_topic_count++] = dup;

    /* 若连接已建立，则补订阅 */
    if (s_connected && s_client) {
        esp_mqtt_client_subscribe(s_client, dup, 1);
        ESP_LOGI(TAG, "subscribed (late): %s", dup);
    }
    return ESP_OK;
}

esp_err_t bemfa_mqtt_publish(const char *topic, const char *data)
{
    if (!s_client) return ESP_ERR_INVALID_STATE;
    /* qos=1，retain=0；返回负值表示发布失败（未连接/队列满） */
    return esp_mqtt_client_publish(s_client, topic, data, 0, 1, 0) < 0
               ? ESP_FAIL : ESP_OK;
}

bool bemfa_mqtt_is_connected(void)
{
    return s_connected;
}
