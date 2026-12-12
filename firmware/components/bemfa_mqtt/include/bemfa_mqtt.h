/* =====================================================================
 * 【所在层】服务层（components/bemfa_mqtt）
 * 【职责】封装巴法云 MQTT：连接、订阅、发布、消息回调与断线重订阅。
 * 【被谁调用】main/app_servo.c（init/subscribe/publish）、ota_service.c（上报）。
 * 【调用了谁】esp-mqtt 组件（esp_mqtt_client_*）。
 * 【关键函数】bemfa_mqtt_init、bemfa_mqtt_set_callback、
 *             bemfa_mqtt_subscribe、bemfa_mqtt_publish。
 * 【新手注意】
 *   1. 巴法云用「私钥作为 ClientID」认证，username/password 必须留空；
 *   2. 端口 9501 是明文 MQTT，不是 TLS 的 9503；
 *   3. 回调运行在 MQTT 事件任务里，禁止做耗时操作，否则会断线。
 * ===================================================================== */
#pragma once
/**
 * 巴法云 MQTT 服务层：
 *  - 使用「私钥作为 ClientID」的方式认证，username/password 留空
 *  - 主题需在 init 后通过 subscribe 注册，重连后会自动重订阅
 *  - 消息通过回调交给上层，回调只做转发
 */
#include "esp_err.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 消息回调：topic 为已注册的主题名，data 保证以 '\0' 结尾 */
typedef void (*bemfa_mqtt_cb_t)(const char *topic, const char *data, int data_len);

/** 初始化 MQTT 客户端并启动连接 */
esp_err_t bemfa_mqtt_init(const char *client_id);

/** 设置消息回调（一般在 init 前调用即可） */
esp_err_t bemfa_mqtt_set_callback(bemfa_mqtt_cb_t cb);

/** 订阅一个主题；重连后自动重订阅 */
esp_err_t bemfa_mqtt_subscribe(const char *topic);

/** 向指定主题发布数据 */
esp_err_t bemfa_mqtt_publish(const char *topic, const char *data);

/** 当前是否已与巴法云建立 MQTT 连接（用于避免消息发在连接建立前而丢失） */
bool bemfa_mqtt_is_connected(void);

#ifdef __cplusplus
}
#endif
