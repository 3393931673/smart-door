/* =====================================================================
 * 【所在层】服务层（components/wifi_service）
 * 【职责】封装 Wi-Fi STA 的初始化、连接、断线重连和连接状态查询。
 * 【被谁调用】main/app_servo.c（初始化与等待连接）、ota_service.c 与
 *             bemfa_mqtt 的发布逻辑（查询是否在线）。
 * 【调用了谁】esp_wifi、esp_event、esp_netif、FreeRTOS 事件组。
 * 【关键函数】wifi_service_init、wifi_service_wait_connected、
 *             wifi_service_is_connected。
 * 【新手注意】wait_connected 传入 <0 会无限阻塞；SSID 必须是 2.4GHz。
 *             仅支持 STA 模式，不开启热点（AP）功能。
 * ===================================================================== */
#pragma once
/**
 * Wi-Fi 服务层：封装连接、事件监听、断线重连。
 * 上层只需要 init + wait_connected，不关心事件回调。
 */
#include "esp_err.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化并启动 Wi-Fi STA
 * @param ssid      Wi-Fi 名称
 * @param password  Wi-Fi 密码
 */
esp_err_t wifi_service_init(const char *ssid, const char *password);

/**
 * @brief 阻塞等待连接成功
 * @param timeout_ms 超时毫秒；<0 表示无限等待
 */
esp_err_t wifi_service_wait_connected(int timeout_ms);

/** 当前是否已连接 */
bool wifi_service_is_connected(void);

#ifdef __cplusplus
}
#endif
