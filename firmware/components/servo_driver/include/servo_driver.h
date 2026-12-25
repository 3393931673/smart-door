/* =====================================================================
 * 【所在层】驱动层（components/servo_driver）
 * 【职责】把 LEDC 硬件 PWM 抽象成「角度」接口，上层无需关心频率/脉宽。
 * 【被谁调用】main/app_servo.c（app_servo_start / do_door_action）。
 * 【调用了谁】esp_driver_ledc（ledc_timer_config / ledc_channel_config 等）。
 * 【关键函数】servo_driver_init、servo_driver_set_angle、servo_driver_deinit。
 * 【新手注意】舵机建议独立 5V 供电并与 ESP32 共地；直接用开发板 3.3V 供电
 *             容易因电流不足导致复位或抖动。角度会被裁剪到 0~180。
 * ===================================================================== */
#pragma once
/**
 * 舵机驱动层：把 LEDC 硬件抽象成「角度」这一个接口。
 * 上层不需要知道 PWM 频率、脉宽、占空比这些细节。
 */
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化舵机 PWM（50Hz，500~2500us 脉宽对应 0~180 度）
 * @param gpio_num 舵机信号线 GPIO（ESP32-C3：0~21，且不能是 11~17）
 */
esp_err_t servo_driver_init(int gpio_num);

/**
 * @brief 设置舵机角度（0~180），越界会被自动裁剪
 */
esp_err_t servo_driver_set_angle(int angle);

/**
 * @brief 平滑转到指定角度（分步调整 PWM，减小瞬间电流冲击和齿轮冲击噪音）
 * @param angle       目标角度（0~180），越界会被裁剪
 * @param duration_ms 过渡时长（建议 300~600ms）
 * @note 会阻塞调用任务直到转到位，只能在任务中调用，不能在 ISR / 定时器回调里调用。
 */
esp_err_t servo_driver_set_angle_smooth(int angle, int duration_ms);

/**
 * @brief 停止 PWM 输出，释放通道
 */
esp_err_t servo_driver_deinit(void);

#ifdef __cplusplus
}
#endif
