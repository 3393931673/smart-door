/* =====================================================================
 * 【所在层】应用层（main）
 * 【职责】程序入口：初始化 NVS，判断当前是否运行在 OTA 分区，然后启动整套业务。
 * 【被谁调用】ESP-IDF 启动流程（上电/复位后由框架自动调用 app_main）。
 * 【调用了谁】nvs_flash_init/erase、ota_service_is_ota_partition、app_servo_start。
 * 【关键函数】app_main。
 * 【新手注意】
 *   1. NVS 必须先于 Wi-Fi 初始化，否则 Wi-Fi 驱动会因分区未就绪而报错；
 *   2. app_main 返回并不代表程序结束，FreeRTOS 任务会继续运行；
 *   3. 出现 ESP_ERR_NVS_NO_FREE_PAGES / NEW_VERSION_FOUND 时要先擦除 NVS 再重试。
 * ===================================================================== */
#include "app_servo.h"
#include "ota_service.h"
#include "app_config.h"   /* 包含后，改 OTA 地址/WiFi 等配置会触发本文件重编，
                             保证下面 FIRMWARE_BUILD 的构建时间戳是最新的 */
#include "diag_log.h"
#include "esp_log.h"
#include "nvs_flash.h"

static const char *TAG = "main";

/* =====================================================================
 * 版本标识：每次发布改这里的版本号，串口开机第一行会打印出来，
 *          方便确认当前烧录的是哪一版固件。
 *   FIRMWARE_VERSION  : 语义化版本号（三段式：主版本.功能.修复，如 V3.7.0）
 *   FIRMWARE_BUILD    : 编译日期时间（由编译器自动填入，无需手改）
 * 【注意】app_servo.c 里也有一个 APP_FW_VERSION，发版时两处必须保持一致！
 *         开机横幅看这里的 FIRMWARE_VERSION，设备信息上报看 APP_FW_VERSION。
 * ===================================================================== */
#define FIRMWARE_VERSION   "V3.8.11"
#define FIRMWARE_BUILD     (__DATE__ " " __TIME__)

/**
 * 程序入口。
 *  - 初始化 NVS（Wi-Fi 驱动内部使用）
 *  - 检查当前运行分区（判断是否是 OTA 升级后首次启动）
 *  - 启动业务
 */
void app_main(void)
{
    /* 开机第一行：打印固件版本 + 编译时间，便于判断当前运行的是哪一版 */
    ESP_LOGI(TAG, "================================================");
    ESP_LOGI(TAG, "  FIRMWARE: door_layered %s", FIRMWARE_VERSION);
    ESP_LOGI(TAG, "  BUILD   : %s", FIRMWARE_BUILD);
    ESP_LOGI(TAG, "  (指纹调试日志版：开门/关门/指纹全部打印到串口)");
    ESP_LOGI(TAG, "================================================");

    /* 初始化 NVS（Wi-Fi、配置等都会用到；失败时按需擦除后重试） */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
        ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* NVS 分区已满或版本不兼容：擦掉后重新初始化 */
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    /* 远程诊断：必须在 NVS 初始化之后，才能读 bootcnt/webhook */
    ESP_ERROR_CHECK(diag_log_init());

    /* 如果当前运行分区名以 ota_ 开头，说明是 OTA 升级后的首次启动 */
    if (ota_service_is_ota_partition()) {
        ESP_LOGI(TAG, "booted from OTA partition, OTA upgrade successful");
    }

    /* 启动整套业务：舵机 + 指纹 + Wi-Fi + 巴法云 + OTA */
    ESP_ERROR_CHECK(app_servo_start());
}
