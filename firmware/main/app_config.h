/* =====================================================================
 * 【所在层】应用层（main）
 * 【职责】集中存放全工程可调参数：Wi-Fi 账号、巴法云私钥/主题、舵机引脚与角度、
 *         指纹串口与超时、OTA 固件地址等。
 * 【被谁调用】main/app_servo.c、main/main.c 及各服务层通过宏读取。
 * 【调用了谁】本身不调用任何函数，只定义宏。
 * 【关键宏】APP_WIFI_SSID/PASSWORD、APP_BEMFA_CLIENT_ID/TOPIC、
 *           APP_SERVO_GPIO、APP_FP_*、APP_OTA_FIRMWARE_URL。
 * 【新手注意】
 *   1. 这里的 SSID/密码/私钥都是占位符，烧录前必须改成自己的，否则连不上；
 *   2. 引脚不能随手改：GPIO11~17 接 SPI Flash，改了会直接死机；
 *   3. 指纹模块只能 3.3V 供电，且必须与 ESP32 共地；
 *   4. 修改保持时间等范围时，注意 APP_CFG_HOLD_MIN/MAX_SEC 会参与合法性校验。
 * ===================================================================== */
#pragma once

/* ============================================================
 * 敏感配置（WiFi 密码、巴法云私钥）不放在本文件，以免公开仓库泄露。
 * 真实值写在 main/app_secrets.h（已加入 .gitignore，不会被提交）。
 *   - 本地编译：复制 app_secrets.h.example 为 app_secrets.h，填真实值。
 *   - GitHub Actions：从仓库 Secrets 自动生成 app_secrets.h。
 * 没有 app_secrets.h 时，下面的占位符保证能编译通过，但连不上网络。
 * ============================================================ */
#if defined(__has_include)
#  if __has_include("app_secrets.h")
#    include "app_secrets.h"
#  endif
#endif

/**
 * ESP32-C3 + 舵机 + AS608/R307 指纹模块
 *
 * 所有需要改动的配置都集中在这里。
 *
 * ============================ 引脚约束 ============================
 * ESP32-C3 可用 GPIO：0~10、12~21
 *   - GPIO11~17 一般接 SPI Flash，禁止使用
 *   - GPIO18/19 在多数开发板上是 USB D-/D+
 *   - GPIO8/9 是启动 strapping 引脚，尽量避开
 * 下面这组默认值（舵机 4、指纹 TX 6、指纹 RX 7）互不冲突。
 */

/* ============ Wi-Fi ============ */
/* 家庭/办公室 2.4GHz Wi-Fi（ESP32-C3 不支持 5GHz） */
#ifndef APP_WIFI_SSID
#define APP_WIFI_SSID         "YOUR_WIFI_SSID"        /* 真实值在 app_secrets.h */
#endif
#ifndef APP_WIFI_PASSWORD
#define APP_WIFI_PASSWORD     "YOUR_WIFI_PASSWORD"    /* 真实值在 app_secrets.h */
#endif

/* ============ 巴法云 ============ */
/*
 * 认证：ClientID = 用户私钥，username/password 留空，服务器 bemfa.com:9501
 *
 * 主题后缀语义（巴法云约定）：
 *   ...001 / ...006  开关型设备（payload 为 "on"/"off"）
 */
#ifndef APP_BEMFA_CLIENT_ID
#define APP_BEMFA_CLIENT_ID   "YOUR_BEMFA_CLIENT_ID"  /* 真实值在 app_secrets.h */
#endif
#define APP_BEMFA_TOPIC       "servo002"

/* ============ 指令签名（消费级安全加固） ============ */
/*
 * App 下发的所有敏感指令（开门/指纹/OTA/配置）都必须带 HMAC-SHA256 签名，
 * 只订阅巴法云主题的陌生人无法再伪造开门指令。
 * master key 由 GitHub Secrets 的 CMD_MASTER_KEY 注入，App 构建时注入同一个值；
 * 下面的默认值仅用于本地调试，量产必须在 Secrets 里改成随机值。
 * 签名密钥派生：device_key = HMAC-SHA256(master_key, APP_BEMFA_CLIENT_ID)
 */
#ifndef APP_CMD_MASTER_KEY
#define APP_CMD_MASTER_KEY    "9f2c4e7a1b3d5f6081a2b3c4d5e6f7089a0b1c2d3e4f5061728394a5b6c7d8e9"
#endif

/*
 * 兼容开关：1 = 仍接受旧版明文指令（仅限已带设置密码保护的 AUTH/CFG/PWD/诊断/查询；
 * 旧版明文 on/off 开门、FP_ENROLL/FP_DEL/FP_CLEAR、OTA_START 一律拒绝）。
 * 所有用户升级到 App v1.3.1 后，建议改成 0 彻底关闭旧协议。
 */
#ifndef APP_ALLOW_LEGACY_CMDS
#define APP_ALLOW_LEGACY_CMDS 1
#endif

/* 设置密码连续输错 N 次后锁定 M 秒，防止暴力枚举 */
#define APP_AUTH_MAX_FAILS        5
#define APP_AUTH_LOCKOUT_S        60

/* 设备心跳周期（秒）：App 顶部“在线/离线”状态依赖它，离线超过 2 个周期判离线 */
#define APP_HEARTBEAT_INTERVAL_S  120

/* OTA 新固件启动后，若 N 秒内仍连不上 Wi-Fi 则自动回滚旧固件（防升级变砖） */
#define APP_OTA_HEALTH_TIMEOUT_S  180

/* ============ 舵机 ============ */
/* 舵机信号线 GPIO；注意避开 Flash(11~17) 与 USB(18/19) 引脚 */
#define APP_SERVO_GPIO        4        /* ESP32-C3 舵机信号线 */
#define APP_ANGLE_IDLE        0        /* 动作结束后回到的角度（关门） */

/* 首次启动的默认值；App 修改后由单片机保存到 NVS，重启仍生效 */
#define APP_DEFAULT_ANGLE_ACTIVE 90
#define APP_DEFAULT_HOLD_MS    5000
#define APP_DEFAULT_CFG_PASSWORD "800367"   /* 安全加固：替换原弱默认密码，装好后请在 App 里改成自己的 */
#define APP_CFG_PASSWORD_MAX_LEN 16
#define APP_CFG_HOLD_MIN_SEC   1
#define APP_CFG_HOLD_MAX_SEC   60

/* ============ 指纹模块（ZW101，UART TTL） ============ */
/*
 * ZW101 是 6Pin 接口，模块与 ESP32-C3 必须共地：
 *   Pin1 V_SENSOR -> 3.3V（触摸感应供电，必须一直供电）
 *   Pin2 TOUCH_OUT-> 可悬空（需要低功耗唤醒时可接 GPIO 输入）
 *   Pin3 VCC      -> 3.3V（建议独立 3.3V 供电，峰值约 45mA）
 *   Pin4 TX       -> ESP32-C3 GPIO7（APP_FP_RX_GPIO）模块发 MCU 收
 *   Pin5 RX       -> ESP32-C3 GPIO6（APP_FP_TX_GPIO）MCU 发模块收
 *   Pin6 GND      -> GND
 *
 * 注意：
 *   - ZW101 只支持 3.3V，禁止接 5V
 *   - 供电不足会导致采图失败/反复提示无手指，建议独立 LDO
 *   - 串口为 3.3V TTL，默认 57600 8N1
 *   - 密码出厂默认 0x00000000，容量 50 枚
 */
#define APP_FP_UART_NUM       1
/* 注意 TX/RX 是交叉连接：ESP32 的 TX(6) 接模块 RX，ESP32 的 RX(7) 接模块 TX */
#define APP_FP_TX_GPIO        6
#define APP_FP_RX_GPIO        7
#define APP_FP_BAUD_RATE      57600
#define APP_FP_PASSWORD       0x00000000u

#define APP_FP_MAX_TEMPLATES  50       /* ZW101 容量 50 枚 */
#define APP_FP_SCAN_TIMEOUT_MS 3000    /* 单次等待手指的最长时间 */
#define APP_FP_ENROLL_TIMEOUT_MS 15000 /* 录入时每一步等待手指/移开的时间 */
#define APP_FP_ENROLL_SAMPLES    10     /* 强制录入采集次数：小面积模组用满 10 次，扩大模板覆盖 */

/* 巴法云控制指令（payload 原样下发即可） */
#define FP_CMD_ENROLL         "FP_ENROLL"   /* 录入一枚新指纹 */
#define FP_CMD_CLEAR          "FP_CLEAR"    /* 清空指纹库 */
#define FP_CMD_COUNT          "FP_COUNT"    /* 上报当前指纹数量 */



/* ============ OTA 远程升级 ============ */
#define APP_BEMFA_TOPIC_OTA     "servo002/ota"
#define OTA_CMD_START           "OTA_START"
/* 升级结果上报主题：与设备状态统一发到 servo003（App 活动流订阅它）。
   注意 servo002/ota_report 这类子主题若没在巴法云控制台创建，消息会被丢弃，所以不用它。 */
#define APP_BEMFA_TOPIC_OTA_REPORT "servo003"
/* HTTP OTA 固件下载地址（替换为你的固件服务器地址） */
#define APP_OTA_FIRMWARE_URL    "https://cdn.jsdelivr.net/gh/3393931673/smart-door@release/firmware.bin"

/* ============ 远程诊断 ============ */
/* 设备 -> App 的日志主题；需在巴法云控制台创建 servo004 */
#define APP_BEMFA_TOPIC_LOG       "servo004"
/* 飞书自定义机器人 webhook 前缀（实际地址由 App 写入 NVS，不硬编码） */
#define APP_DIAG_WEBHOOK_PREFIX   "https://open.feishu.cn/open-apis/bot/v2/hook/"
#define APP_DIAG_FW_VERSION       "V3.9.1"
