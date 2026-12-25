/* =====================================================================
 * 【所在层】服务层（components/diag_log）
 * 【职责】设备远程诊断：记录关键错误、保存最近日志、上报巴法云/飞书。
 * 【被谁调用】main/main.c、main/app_servo.c、ota_service.c。
 * 【调用了谁】NVS、esp_log、esp_http_client、bemfa_mqtt、wifi_service。
 * 【新手注意】
 *   1. 日志只保留最近 32 条（RAM）+ 12 条（RTC，掉电丢失）；
 *   2. 飞书 webhook 只存 NVS，不打印、不写日志；
 *   3. 关键错误用 DIAG_E，才能带文件名和行号。
 * ===================================================================== */
#pragma once
#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef __FILE_NAME__
#define __FILE_NAME__ __FILE__
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    DIAG_LV_E = 0,
    DIAG_LV_W = 1,
    DIAG_LV_I = 2,
} diag_level_t;

typedef enum {
    DIAG_MOD_SYS = 0,
    DIAG_MOD_WIFI,
    DIAG_MOD_MQTT,
    DIAG_MOD_OTA,
    DIAG_MOD_FP,
    DIAG_MOD_SERVO,
    DIAG_MOD_CFG,
} diag_module_t;

typedef struct {
    uint32_t seq;
    uint32_t uptime_ms;
    uint16_t boot;
    uint8_t  level;
    uint8_t  module;
    uint8_t  explicit_rec;   /* 1=DIAG_E/W 显式记录，0=esp_log 兜底 */
    int32_t  code;
    char     file[20];
    uint16_t line;
    char     msg[80];
} diag_rec_t;

/* 初始化：读 NVS、复位原因、RTC 日志、安装 esp_log 钩子。 */
esp_err_t diag_log_init(void);

/* 显式记录一条诊断日志（关键失败分支必须用这个，才有 file:line）。 */
void diag_log_event(diag_level_t lv, diag_module_t mod, int32_t code,
                    const char *file, int line, const char *fmt, ...)
                    __attribute__((format(printf, 6, 7)));

#define DIAG_E(mod, code, fmt, ...) \
    diag_log_event(DIAG_LV_E, (mod), (code), __FILE_NAME__, __LINE__, fmt, ##__VA_ARGS__)
#define DIAG_W(mod, code, fmt, ...) \
    diag_log_event(DIAG_LV_W, (mod), (code), __FILE_NAME__, __LINE__, fmt, ##__VA_ARGS__)
#define DIAG_I(mod, code, fmt, ...) \
    diag_log_event(DIAG_LV_I, (mod), (code), __FILE_NAME__, __LINE__, fmt, ##__VA_ARGS__)

/* 启动上传任务；应在 MQTT 初始化后调用。 */
esp_err_t diag_upload_start(void);

/* 生成一页日志 JSON；req 由 App 传入，用于匹配本次回复。 */
esp_err_t diag_dump_page(uint16_t page, const char *req, char *out, size_t cap);

/* 诊断模式：默认关闭，平时不往 servo004 推任何日志。
   只有 App 来拉日志（diag_dump_page）或显式开启后，才在窗口内实时推送。 */
void diag_session_open(uint32_t seconds);
void diag_session_close(void);
bool diag_session_active(void);

/* 保存/读取飞书 webhook（只存 NVS，不记录明文）。 */
esp_err_t diag_set_webhook(const char *url);
bool diag_webhook_configured(void);
bool diag_get_webhook(char *out, size_t cap);

/* 发送一条飞书测试消息。 */
esp_err_t diag_test_webhook(void);

/* 供 INFO 上报使用的状态。 */
const char *diag_reset_reason_str(void);
uint32_t diag_uptime_s(void);

#ifdef __cplusplus
}
#endif
