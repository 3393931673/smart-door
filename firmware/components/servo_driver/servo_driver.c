/* =====================================================================
 * 【所在层】驱动层（components/servo_driver）
 * 【职责】用 LEDC（PWM）产生 50Hz 方波，把角度线性换算成 500~2500us 脉宽驱动舵机。
 * 【被谁调用】main/app_servo.c：app_servo_start 中 init/归位，do_door_action 中开关门。
 * 【调用了谁】driver/ledc.h（ledc_timer_config、ledc_channel_config、ledc_set_duty...）。
 * 【关键函数】pulse_to_duty、servo_driver_init、servo_driver_set_angle、
 *             servo_driver_deinit。
 * 【新手注意】
 *   1. 舵机功耗大，务必独立 5V 供电并与 ESP32 共地，否则会掉电复位；
 *   2. ESP32-C3 只有低速 LEDC 模式，代码里已固定为 LEDC_LOW_SPEED_MODE；
 *   3. 角度越界会被裁剪，避免上层误传导致舵机堵转烧毁。
 * ===================================================================== */
#include "servo_driver.h"
#include "driver/ledc.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdbool.h>
#include <stdint.h>

/* ===== 舵机 PWM 硬件参数（标准舵机通用） ===== */
#define SERVO_FREQ_HZ        50                          /* 舵机标准 50Hz */
#define SERVO_MIN_PULSE_US   500                         /* 0 度对应脉宽 */
#define SERVO_MAX_PULSE_US   2500                        /* 180 度对应脉宽 */
#define SERVO_MAX_ANGLE      180                         /* 最大角度 */
#define SERVO_PERIOD_US      (1000000 / SERVO_FREQ_HZ)   /* 周期 20000us */

/* ===== LEDC 资源分配（ESP32-C3 只有低速模式） ===== */
#define SERVO_LEDC_MODE      LEDC_LOW_SPEED_MODE
#define SERVO_LEDC_TIMER     LEDC_TIMER_0
#define SERVO_LEDC_CHANNEL   LEDC_CHANNEL_0
#define SERVO_LEDC_RES       LEDC_TIMER_14_BIT           /* 14bit 分辨率 */
#define SERVO_DUTY_MAX       ((1 << 14) - 1)             /* 14bit 满量程 */

static const char *TAG = "servo_drv";
static bool s_inited = false;
static int  s_current_angle = 0;   /* 当前输出角度，平滑转动时作为起点 */

/**
 * 脉宽(us) -> LEDC 占空比计数值
 * pulse_us / 20000us 得到占空比比例，再乘满量程即可。
 */
static uint32_t pulse_to_duty(uint32_t pulse_us)
{
    return (pulse_us * SERVO_DUTY_MAX) / SERVO_PERIOD_US;
}

esp_err_t servo_driver_init(int gpio_num)
{
    /*
     * ESP32-C3 GPIO 合法性检查：
     *   - 有效范围 0~21
     *   - GPIO11~17 通常接 SPI Flash，不可用
     */
    if (gpio_num < 0 || gpio_num > 21 ||
        (gpio_num >= 11 && gpio_num <= 17)) {
        /* GPIO 非法（越界或占用 Flash 引脚），直接报参数错误 */
        ESP_LOGE(TAG, "invalid gpio for ESP32-C3: %d", gpio_num);
        return ESP_ERR_INVALID_ARG;
    }
    if (s_inited) {
        return ESP_OK;   /* 幂等：重复 init 直接成功 */
    }

    /* 配置 LEDC 定时器：50Hz，14bit 分辨率 */
    ledc_timer_config_t timer_cfg = {
        .speed_mode      = SERVO_LEDC_MODE,
        .timer_num       = SERVO_LEDC_TIMER,
        .duty_resolution = SERVO_LEDC_RES,
        .freq_hz         = SERVO_FREQ_HZ,
        .clk_cfg         = LEDC_AUTO_CLK,
    };
    esp_err_t ret = ledc_timer_config(&timer_cfg);
    if (ret != ESP_OK) {
        /* 定时器配置失败通常是参数或资源冲突 */
        ESP_LOGE(TAG, "ledc_timer_config failed: %s", esp_err_to_name(ret));
        return ret;
    }

    /* 配置 LEDC 通道，初始占空比对应 0 度 */
    ledc_channel_config_t ch_cfg = {
        .gpio_num   = gpio_num,
        .speed_mode = SERVO_LEDC_MODE,
        .channel    = SERVO_LEDC_CHANNEL,
        .timer_sel  = SERVO_LEDC_TIMER,
        .duty       = pulse_to_duty(SERVO_MIN_PULSE_US),
        .hpoint     = 0,
    };
    ret = ledc_channel_config(&ch_cfg);
    if (ret != ESP_OK) {
        /* 通道配置失败（引脚被占用或通道冲突） */
        ESP_LOGE(TAG, "ledc_channel_config failed: %s", esp_err_to_name(ret));
        return ret;
    }

    s_inited = true;
    s_current_angle = 0;
    ESP_LOGI(TAG, "initialized on GPIO%d", gpio_num);
    return ESP_OK;
}

/* 只写 PWM，不打印日志，供平滑转动循环复用 */
static esp_err_t write_angle(int angle)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (angle < 0)               angle = 0;
    if (angle > SERVO_MAX_ANGLE) angle = SERVO_MAX_ANGLE;

    uint32_t pulse = SERVO_MIN_PULSE_US +
                     (SERVO_MAX_PULSE_US - SERVO_MIN_PULSE_US) * angle / SERVO_MAX_ANGLE;
    esp_err_t ret = ledc_set_duty(SERVO_LEDC_MODE, SERVO_LEDC_CHANNEL, pulse_to_duty(pulse));
    if (ret == ESP_OK) {
        ret = ledc_update_duty(SERVO_LEDC_MODE, SERVO_LEDC_CHANNEL);
    }
    if (ret == ESP_OK) {
        s_current_angle = angle;
    }
    return ret;
}

esp_err_t servo_driver_set_angle(int angle)
{
    if (!s_inited) {
        /* 未初始化就调用，返回状态错误而不是崩掉 */
        return ESP_ERR_INVALID_STATE;
    }

    /* 裁剪越界角度，避免上层传错值导致舵机堵转 */
    if (angle < 0)               angle = 0;
    if (angle > SERVO_MAX_ANGLE) angle = SERVO_MAX_ANGLE;

    esp_err_t ret = write_angle(angle);
    if (ret == ESP_OK) {
        /* 更新成功才打印，方便对照串口确认角度是否生效 */
        uint32_t pulse = SERVO_MIN_PULSE_US +
                         (SERVO_MAX_PULSE_US - SERVO_MIN_PULSE_US) * angle / SERVO_MAX_ANGLE;
        ESP_LOGI(TAG, "angle=%d, pulse=%luus", angle, (unsigned long)pulse);
    }
    return ret;
}

esp_err_t servo_driver_set_angle_smooth(int angle, int duration_ms)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (angle < 0)               angle = 0;
    if (angle > SERVO_MAX_ANGLE) angle = SERVO_MAX_ANGLE;
    if (duration_ms < 0)         duration_ms = 0;

    int start = s_current_angle;
    if (start == angle) {
        return write_angle(angle);
    }

    /* 每 15ms 走一步，避免瞬间大电流把 ESP32 拉复位，也减小齿轮冲击声 */
    const int step_ms = 15;
    int steps = duration_ms / step_ms;
    if (steps < 1) steps = 1;
    for (int i = 1; i <= steps; i++) {
        int a = start + (angle - start) * i / steps;
        esp_err_t ret = write_angle(a);
        if (ret != ESP_OK) {
            return ret;
        }
        vTaskDelay(pdMS_TO_TICKS(step_ms));
    }
    ESP_LOGI(TAG, "smooth angle=%d -> %d (%dms)",
             start, angle, duration_ms);
    return ESP_OK;
}

esp_err_t servo_driver_deinit(void)
{
    if (!s_inited) return ESP_OK;
    ledc_stop(SERVO_LEDC_MODE, SERVO_LEDC_CHANNEL, 0);
    s_inited = false;
    return ESP_OK;
}
