/* =====================================================================
 * 【所在层】服务层（components/ota_service）
 * 【职责】通过 HTTP 下载新固件写入 OTA 分区，成功后切换启动分区并重启。
 * 【被谁调用】main/main.c（判断是否 OTA 分区）、main/app_servo.c
 *             （init 与收到 OTA_START 后启动升级）。
 * 【调用了谁】esp_http_client、esp_ota_ops、esp_partition、bemfa_mqtt、wifi_service。
 * 【关键函数】ota_service_init、ota_service_start_upgrade、
 *             ota_service_is_ota_partition。
 * 【新手注意】
 *   1. 分区表必须是 factory + ota_0 + ota_1 + otadata，否则找不到可写分区；
 *   2. 固件地址必须是公网可达的 http 链接，且大小不能超过 OTA 分区；
 *   3. 升级任务栈较大（8192），内存不足时会创建失败。
 * ===================================================================== */
#ifndef OTA_SERVICE_H
#define OTA_SERVICE_H

#include "esp_err.h"
#include <stdbool.h>

/**
 * OTA 远程升级服务层：
 *   - 通过 HTTP 下载新固件并写入 OTA 分区
 *   - 升级成功后自动切换启动分区并重启
 *
 * 分区表需要包含 factory + ota_0 + ota_1 + otadata，
 * 本工程自带 partitions.csv 已满足。
 */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化 OTA 服务
 * @param report_topic 升级结果上报主题（可为 NULL，表示不上报）
 */
esp_err_t ota_service_init(const char *report_topic);

/**
 * @brief 启动 OTA 升级流程（内部创建独立任务）
 * @param firmware_url   固件地址（不能为 NULL）
 * @param expected_sha256 发布清单里的固件 SHA-256（64 位十六进制，必须匹配才允许切换启动分区）
 * @param req_id         App 请求号（可为 NULL；升级结果会带回该请求号，便于 App 精确匹配）
 */
esp_err_t ota_service_start_upgrade(const char *firmware_url,
                                    const char *expected_sha256,
                                    const char *req_id);

/** 当前是否运行在 OTA 分区上 */
bool ota_service_is_ota_partition(void);

/** 当前固件是否处于「OTA 待确认」状态（新固件首次启动，尚未验证健康） */
bool ota_service_boot_is_pending_verify(void);

/** 确认当前运行固件有效（取消回滚）；非待确认状态时为空操作 */
void ota_service_mark_running_valid(void);

/** 将当前待确认固件标记为无效并回滚重启（失败也会重启） */
void ota_service_rollback_and_reboot(void);

#ifdef __cplusplus
}
#endif
#endif /* OTA_SERVICE_H */
