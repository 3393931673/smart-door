/* =====================================================================
 * 【所在层】应用层（main）
 * 【职责】对外暴露整套业务的启动入口（舵机 + 指纹 + Wi-Fi + 巴法云 + OTA）。
 * 【被谁调用】main/main.c 的 app_main()。
 * 【调用了谁】无（仅声明，实现在 app_servo.c）。
 * 【关键函数】app_servo_start。
 * 【新手注意】此函数内部会阻塞等待 Wi-Fi 连接成功；若 SSID/密码错误，
 *             程序会一直卡在这里，表现为“串口只打印到一半”。
 * ===================================================================== */
#pragma once
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 启动整套业务：舵机 + 指纹 + Wi-Fi + 巴法云 + OTA
 *        函数返回时，Wi-Fi 已连接、MQTT 已发起连接与订阅。
 */
esp_err_t app_servo_start(void);

#ifdef __cplusplus
}
#endif
