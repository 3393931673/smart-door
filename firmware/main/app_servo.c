/* =====================================================================
 * 【所在层】应用层（main）
 * 【职责】业务总调度：接收巴法云 MQTT 指令与指纹比对结果，统一投递到队列，
 *         由动作任务串行执行开门、指纹录入/清空/查询、OTA、参数配置等动作，
 *         并把结果通过 MQTT 上报。
 * 【被谁调用】main/main.c 的 app_main() 调用 app_servo_start()。
 * 【调用了谁】servo_driver、fingerprint_driver、wifi_service、bemfa_mqtt、
 *             ota_service、NVS、FreeRTOS（队列/任务）。
 * 【关键函数】app_servo_start、servo_action_task、fp_scan_task、
 *             on_bemfa_message、do_door_action、config_load/config_save。
 * 【新手注意】
 *   1. 所有耗时动作都放在任务里做，MQTT 回调只负责入队；
 *   2. 队列只有 8 个槽，动作执行期间连续下发指令可能被丢弃（串口有告警）；
 *   3. 开门过程中 s_busy 会挡住新的开门请求，避免舵机来回抢动；
 *   4. 指纹扫描与录入共用串口，靠 s_fp_scan_enabled 暂停扫描来错开。
 * ===================================================================== */
#include "app_servo.h"
#include "app_config.h"
#include "cmd_auth.h"
#include "bemfa_mqtt.h"
#include "fingerprint_driver.h"
#include "ota_service.h"
#include "servo_driver.h"
#include "wifi_service.h"
#include "diag_log.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "app_servo";

/* 队列里传递的指令类型 */
typedef enum {
    CMD_TRIGGER = 1,     /* 开门动作（MQTT 或指纹触发） */
    CMD_FP_ENROLL = 2,   /* 录入新指纹 */
    CMD_FP_CLEAR = 3,    /* 清空指纹库 */
    CMD_FP_COUNT = 4,    /* 上报指纹数量 */
    CMD_OTA_START = 5,   /* OTA 升级 */
    CMD_CFG_AUTH = 6,    /* 设置页密码验证 */
    CMD_CFG_SET = 7,     /* 修改开门角度和保持时间 */
    CMD_CFG_PASSWORD = 8,/* 修改设置页密码 */
    CMD_FP_LIST = 9,     /* 上报指纹列表（编号+名称） */
    CMD_FP_DEL = 10,     /* 删除指定编号的指纹 */
    CMD_DEV_INFO = 11,   /* 上报固件版本 + 硬件号等信息 */
    CMD_DIAG_DUMP = 12,  /* 拉取远程诊断日志 */
    CMD_WEBHOOK_SET = 13,/* 保存飞书 webhook */
    CMD_WEBHOOK_TEST = 14,/* 飞书测试消息 */
} servo_cmd_type_t;

/* 指纹列表最多上报的页数（探测范围，避免报文过长） */
#define FP_LIST_MAX_PAGES      50
/* 指纹名称最大长度（字节，UTF-8 中文一个字 3 字节） */
#define FP_NAME_MAX_BYTES      48
/* 新增的指纹管理指令（不用改 app_config.h，直接在这里定义） */
#define FP_CMD_LIST_STR        "FP_LIST"
#define FP_CMD_DEL_PREFIX      "FP_DEL:"
/* 设备信息查询指令：App 发 APP_INFO，固件回一条 INFO JSON */
#define APP_INFO_CMD           "APP_INFO"
/* 退出诊断模式：App 离开诊断页时发，立刻停止往 servo004 推日志 */
#define DIAG_OFF_CMD           "DIAG_OFF"
/* 固件版本号：改代码时同步改这里，App 会显示出来 */
#define APP_FW_VERSION         "V3.9.1"

typedef struct {
    servo_cmd_type_t type;
    char source[16];     /* 触发来源：mqtt / fingerprint */
    char data[320];      /* 配置指令的私有副本；WEBHOOK 最长约 200 字节 */
} servo_cmd_t;

typedef struct {
    int angle;
    uint32_t hold_ms;
    char password[APP_CFG_PASSWORD_MAX_LEN + 1];
} door_config_t;

/*
 * 三条独立队列，避免慢操作互相阻塞：
 *   s_door_queue  : 开门动作（会阻塞保持 1~60 秒）
 *   s_admin_queue : 指纹管理 / 设备信息 / 诊断日志 / webhook（可能耗时数分钟或几十秒）
 *   s_cmd_queue   : 参数配置 / 密码修改 / OTA 触发（快速完成）
 */
static QueueHandle_t s_door_queue = NULL;
static QueueHandle_t s_cmd_queue = NULL;
static QueueHandle_t s_admin_queue = NULL;
/* 以下几个 volatile 标志会被多个任务读写，用 volatile 防止被编译器优化掉 */
static volatile bool s_busy = false;        /* 开门动作执行中（防重入） */
static volatile bool s_fp_ready = false;    /* 指纹模块是否初始化成功 */
static volatile bool s_fp_scan_enabled = true; /* 录入/清空时暂停扫描 */
static volatile bool s_fp_scanning = false; /* 扫描任务是否正占用指纹模块 */
static volatile TickType_t s_fp_cooldown = 0; /* 指纹触发后的冷却截止时间，防手指按着反复开门 */
/* 运行期配置，初值为宏里的出厂默认值，之后从 NVS 覆盖 */
static door_config_t s_config = {
    .angle = APP_DEFAULT_ANGLE_ACTIVE,
    .hold_ms = APP_DEFAULT_HOLD_MS,
    .password = APP_DEFAULT_CFG_PASSWORD,
};

static void fp_pause_scan(void);

/* ------------------------------------------------------------------ */
/* 状态上报                                                            */
/* ------------------------------------------------------------------ */

/*
 * 状态主题 = 控制主题本身（同一个主题，不另建子主题）。
 *
 * 原因：巴法云只保证“控制台里已创建的主题”能正常收发，
 * 新增的 servo002/status 这类子主题如果没在控制台创建，发布的消息会被丢弃，
 * App 端就一直“收不到回复”。所以状态/指纹结果统一回发到控制主题，
 * App 也只需要订阅/轮询这一个主题（JSON 里有 "cmd" 字段用于区分）。
 */
static const char *status_topic(void)
{
    /* 设备 -> App 的上报主题：固定 servo003，与设备订阅的控制主题分开，
       这样设备不会收到自己发的消息（否则日志刷屏、还可能被当指令重复执行）。
       前提：巴法云控制台里保留 servo003 这个主题。 */
    return "servo003";
}

/* 活动事件用的自增序号：App 端用它去重，同一条不会被反复显示。 */
static uint32_t next_event_seq(void)
{
    static uint32_t s_seq = 0;
    return ++s_seq;
}

static void publish_servo_status(int angle, const char *source)
{
    /* 离线或 MQTT 未连上时不发，避免消息静默丢失 */
    if (!wifi_service_is_connected() || !bemfa_mqtt_is_connected()) {
        return;
    }

    /* 简单的状态文案：>=45 度视为开门 */
    const char *status_str = (angle >= 45) ? "开门" : "关门";
    char payload[192];
    /* 拼装 JSON：角度、状态、触发来源；seq/t 供 App 活动流去重和排序 */
    snprintf(payload, sizeof(payload),
             "{\"angle\":%d,\"status\":\"%s\",\"source\":\"%s\",\"seq\":%lu,\"t\":%lu}",
             angle, status_str, source ? source : "unknown",
             (unsigned long)next_event_seq(), (unsigned long)diag_uptime_s());

    esp_err_t ret = bemfa_mqtt_publish(status_topic(), payload);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "published status: angle=%d, %s, source=%s",
                 angle, status_str, source ? source : "unknown");
    } else {
        ESP_LOGW(TAG, "failed to publish status: %s", esp_err_to_name(ret));
    }
}

static void publish_fp_report(const char *json)
{
    /* 指纹相关结果统一发到状态主题 */
    if (!wifi_service_is_connected() || !bemfa_mqtt_is_connected()) {
        ESP_LOGW(TAG, "MQTT offline, fingerprint report not sent: %s", json);
        return;
    }

    /*
     * 在 JSON 末尾追加递增的 seq，App 用它区分“本次回复”和“上次残留消息”，
     * 避免读到旧结果造成误判。
     *
     * 注意：必须和状态上报共用同一个计数器（next_event_seq）。
     * 之前这里用的是独立计数器，两条事件流各自从 1 开始，
     * App 按 seq 去重时会把“开门”事件当成“设备信息”的重复而丢掉。
     */
    char buf[1100];
    size_t len = strlen(json);
    if (len == 0 || len >= sizeof(buf) - 32 || json[len - 1] != '}') {
        esp_err_t r1 = bemfa_mqtt_publish(status_topic(), json);
        ESP_LOGI(TAG, "[指纹] 上报 -> %s (%s): %s", status_topic(),
                 r1 == ESP_OK ? "ok" : esp_err_to_name(r1), json);
        return;
    }
    snprintf(buf, sizeof(buf), "%.*s,\"seq\":%lu}",
             (int)(len - 1), json, (unsigned long)next_event_seq());
    esp_err_t r2 = bemfa_mqtt_publish(status_topic(), buf);
    ESP_LOGI(TAG, "[指纹] 上报 -> %s (%s): %s", status_topic(),
             r2 == ESP_OK ? "ok" : esp_err_to_name(r2), buf);
}

/* ------------------------------------------------------------------ */
/* 单片机端配置：密码、角度和保持时间全部保存在 NVS                     */
/* ------------------------------------------------------------------ */

#define CFG_NVS_NAMESPACE "door_cfg"

static bool config_password_valid(const char *password)
{
    if (!password) {
        return false;
    }
    /* 密码长度限制在 4~16 位 */
    size_t len = strnlen(password, APP_CFG_PASSWORD_MAX_LEN + 1);
    if (len < 4 || len > APP_CFG_PASSWORD_MAX_LEN) {
        return false;
    }
    /* 只允许纯数字，方便 App 端输入 */
    for (size_t i = 0; i < len; i++) {
        if (password[i] < '0' || password[i] > '9') {
            return false;
        }
    }
    return true;
}

/* 密码比较结果：区分普通错误与锁定中，App 可据此提示用户 */
typedef enum {
    AUTH_RESULT_OK = 0,
    AUTH_RESULT_FAIL = 1,
    AUTH_RESULT_LOCKED = 2,
} auth_result_t;

/* 常量时间比较，避免通过响应时间逐位猜测密码 */
static bool constant_time_str_equal(const char *a, const char *b)
{
    if (!a || !b) {
        return false;
    }
    size_t la = strlen(a);
    size_t lb = strlen(b);
    size_t n = la > lb ? la : lb;
    volatile uint8_t diff = (uint8_t)(la ^ lb);
    for (size_t i = 0; i < n; i++) {
        uint8_t ca = (i < la) ? (uint8_t)a[i] : 0;
        uint8_t cb = (i < lb) ? (uint8_t)b[i] : 0;
        diff |= (uint8_t)(ca ^ cb);
    }
    return diff == 0;
}

static portMUX_TYPE s_auth_mux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t     s_auth_fail_count = 0;
static TickType_t  s_auth_lock_until = 0;

/* 校验设置密码：连续错 5 次锁定 60 秒 */
static auth_result_t auth_check_password(const char *password)
{
    if (!password) {
        return AUTH_RESULT_FAIL;
    }
    TickType_t now = xTaskGetTickCount();
    bool just_locked = false;
    portENTER_CRITICAL(&s_auth_mux);
    if (s_auth_lock_until != 0) {
        if ((int32_t)(now - s_auth_lock_until) < 0) {
            portEXIT_CRITICAL(&s_auth_mux);
            return AUTH_RESULT_LOCKED;
        }
        s_auth_lock_until = 0;
    }
    bool ok = constant_time_str_equal(password, s_config.password);
    if (ok) {
        s_auth_fail_count = 0;
    } else {
        if (s_auth_fail_count < 255) {
            s_auth_fail_count++;
        }
        if (s_auth_fail_count >= APP_AUTH_MAX_FAILS) {
            s_auth_fail_count = 0;
            s_auth_lock_until = now + pdMS_TO_TICKS(APP_AUTH_LOCKOUT_S * 1000);
            just_locked = true;
        }
    }
    portEXIT_CRITICAL(&s_auth_mux);
    if (just_locked) {
        ESP_LOGW(TAG, "[安全] 密码连续错误 %d 次，锁定 %d 秒",
                 APP_AUTH_MAX_FAILS, APP_AUTH_LOCKOUT_S);
    }
    return ok ? AUTH_RESULT_OK : AUTH_RESULT_FAIL;
}

static const char *auth_result_str(auth_result_t r)
{
    return (r == AUTH_RESULT_LOCKED) ? "LOCKED" : "AUTH";
}

/* 把 "密码[:剩余内容]" 拆成密码与剩余部分（剩余部分可再含 ':'） */
static bool split_password_prefix(const char *data, char *pwd, size_t pwd_cap,
                                  const char **rest)
{
    if (!data || !pwd || pwd_cap == 0) {
        return false;
    }
    const char *colon = strchr(data, ':');
    size_t len = colon ? (size_t)(colon - data) : strlen(data);
    if (len == 0 || len >= pwd_cap) {
        return false;
    }
    memcpy(pwd, data, len);
    pwd[len] = '\0';
    if (rest) {
        *rest = colon ? colon + 1 : "";
    }
    return true;
}

static esp_err_t config_save(void)
{
    nvs_handle_t nvs;
    esp_err_t ret = nvs_open(CFG_NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (ret != ESP_OK) {
        DIAG_E(DIAG_MOD_CFG, ret, "config open failed: %s", esp_err_to_name(ret));
        ESP_LOGE(TAG, "config open failed: %s", esp_err_to_name(ret));
        return ret;
    }
    ret = nvs_set_i32(nvs, "angle", s_config.angle);
    if (ret == ESP_OK) ret = nvs_set_u32(nvs, "hold_ms", s_config.hold_ms);
    if (ret == ESP_OK) ret = nvs_set_str(nvs, "password", s_config.password);
    /* nvs_commit 之前数据只在缓存里，掉电会丢 */
    if (ret == ESP_OK) ret = nvs_commit(nvs);
    nvs_close(nvs);
    if (ret != ESP_OK) {
        DIAG_E(DIAG_MOD_CFG, ret, "config save failed: %s", esp_err_to_name(ret));
        ESP_LOGE(TAG, "config save failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

static void config_load(void)
{
    nvs_handle_t nvs;
    /* 首次开机没有该命名空间，读不到就用默认值 */
    if (nvs_open(CFG_NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        ESP_LOGI(TAG, "using default door config");
        return;
    }

    int32_t angle = 0;
    uint32_t hold_ms = 0;
    /* 读到的值必须通过范围校验才采用，防止 NVS 残留脏数据 */
    if (nvs_get_i32(nvs, "angle", &angle) == ESP_OK && angle >= 0 && angle <= 180) {
        s_config.angle = angle;
    }
    if (nvs_get_u32(nvs, "hold_ms", &hold_ms) == ESP_OK &&
        hold_ms >= APP_CFG_HOLD_MIN_SEC * 1000 &&
        hold_ms <= APP_CFG_HOLD_MAX_SEC * 1000) {
        s_config.hold_ms = hold_ms;
    }

    size_t password_len = sizeof(s_config.password);
    /* 密码同样校验，非法则回退到默认密码 */
    if (nvs_get_str(nvs, "password", s_config.password, &password_len) == ESP_OK &&
        !config_password_valid(s_config.password)) {
        strlcpy(s_config.password, APP_DEFAULT_CFG_PASSWORD, sizeof(s_config.password));
    }
    nvs_close(nvs);
    ESP_LOGI(TAG, "door config loaded: angle=%d, hold=%lu ms",
             s_config.angle, (unsigned long)s_config.hold_ms);
}

static void publish_config_reply(const char *reply)
{
    if (wifi_service_is_connected()) {
        /* 回复也发到独立上报主题，避免设备自己订阅到自己的回复 */
        bemfa_mqtt_publish(status_topic(), reply);
    }
}

/* ------------------------------------------------------------------ */
/* 指纹名称：只存「编号 -> 名称」，放在独立 NVS 命名空间               */
/* ------------------------------------------------------------------ */

#define FP_NVS_NAMESPACE "door_fp"

static void fp_name_key(uint16_t page, char *key, size_t len)
{
    snprintf(key, len, "p%u", (unsigned)page);
}

static void fp_name_save(uint16_t page, const char *name)
{
    nvs_handle_t nvs;
    if (nvs_open(FP_NVS_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) {
        return;
    }
    char key[12];
    fp_name_key(page, key, sizeof(key));
    if (name && name[0]) {
        nvs_set_str(nvs, key, name);
    } else {
        nvs_erase_key(nvs, key);
    }
    nvs_commit(nvs);
    nvs_close(nvs);
}

static bool fp_name_load(uint16_t page, char *buf, size_t len)
{
    nvs_handle_t nvs;
    if (nvs_open(FP_NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        return false;
    }
    char key[12];
    fp_name_key(page, key, sizeof(key));
    size_t out_len = len;
    bool ok = (nvs_get_str(nvs, key, buf, &out_len) == ESP_OK);
    nvs_close(nvs);
    return ok;
}

static void fp_names_clear_all(void)
{
    nvs_handle_t nvs;
    if (nvs_open(FP_NVS_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) {
        return;
    }
    nvs_erase_all(nvs);
    nvs_commit(nvs);
    nvs_close(nvs);
}

/* 简易 JSON 字符串转义：处理引号和反斜杠，丢弃控制字符 */
static void json_escape(const char *src, char *dst, size_t cap)
{
    size_t j = 0;
    for (size_t i = 0; src && src[i] && j + 2 < cap; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            dst[j++] = '\\';
        }
        if (c < 0x20) {
            continue;
        }
        dst[j++] = (char)c;
    }
    dst[j] = '\0';
}

static void do_cfg_auth(char *data)
{
    /* 报文格式：AUTH:密码:请求号，按 ':' 逐段切分 */
    char *save = NULL;
    strtok_r(data, ":", &save); /* AUTH */
    char *password = strtok_r(NULL, ":", &save);
    char *request_id = strtok_r(NULL, ":", &save);
    if (!password || !request_id) {
        /* 字段不全，直接忽略（不回复，避免被恶意报文刷屏） */
        return;
    }

    char reply[96];
    auth_result_t ar = auth_check_password(password);
    if (ar == AUTH_RESULT_OK) {
        /* 验证通过：把当前角度和保持秒数一起回给 App */
        snprintf(reply, sizeof(reply), "AUTH_OK:%s:%d:%lu", request_id,
                 s_config.angle, (unsigned long)(s_config.hold_ms / 1000));
    } else if (ar == AUTH_RESULT_LOCKED) {
        snprintf(reply, sizeof(reply), "AUTH_FAIL:%s:LOCKED", request_id);
    } else {
        snprintf(reply, sizeof(reply), "AUTH_FAIL:%s", request_id);
    }
    publish_config_reply(reply);
}

static void do_cfg_set(char *data)
{
    /* 报文格式：CFG:密码:角度:保持秒数:请求号 */
    char *save = NULL;
    strtok_r(data, ":", &save); /* CFG */
    char *password = strtok_r(NULL, ":", &save);
    char *angle_text = strtok_r(NULL, ":", &save);
    char *hold_text = strtok_r(NULL, ":", &save);
    char *request_id = strtok_r(NULL, ":", &save);
    if (!password || !angle_text || !hold_text || !request_id) {
        return;
    }

    char reply[96];
    /* 第一步：密码不对直接拒绝（连续错多次会被锁定） */
    auth_result_t ar = auth_check_password(password);
    if (ar != AUTH_RESULT_OK) {
        snprintf(reply, sizeof(reply), "CFG_FAIL:%s:%s", request_id, auth_result_str(ar));
        publish_config_reply(reply);
        return;
    }

    char *end = NULL;
    /* 严格解析：必须整段都是数字（*end == '\0'），否则视为非法 */
    long angle = strtol(angle_text, &end, 10);
    bool angle_ok = angle_text[0] && end && *end == '\0';
    long hold_sec = strtol(hold_text, &end, 10);
    bool hold_ok = hold_text[0] && end && *end == '\0';
    if (!angle_ok || !hold_ok || angle < 0 || angle > 180 ||
        hold_sec < APP_CFG_HOLD_MIN_SEC || hold_sec > APP_CFG_HOLD_MAX_SEC) {
        snprintf(reply, sizeof(reply), "CFG_FAIL:%s:RANGE", request_id);
        publish_config_reply(reply);
        return;
    }

    door_config_t previous = s_config;
    s_config.angle = (int)angle;
    s_config.hold_ms = (uint32_t)hold_sec * 1000;
    /* 第二步：写 NVS，失败则回滚内存值，保证内存与存储一致 */
    if (config_save() != ESP_OK) {
        s_config = previous;
        snprintf(reply, sizeof(reply), "CFG_FAIL:%s:SAVE", request_id);
    } else {
        snprintf(reply, sizeof(reply), "CFG_OK:%s:%d:%lu", request_id,
                 s_config.angle, (unsigned long)(s_config.hold_ms / 1000));
        ESP_LOGI(TAG, "door config updated: angle=%d, hold=%lu ms",
                 s_config.angle, (unsigned long)s_config.hold_ms);
    }
    publish_config_reply(reply);
}

static void do_cfg_password(char *data)
{
    /* 报文格式：PWD:旧密码:新密码:请求号 */
    char *save = NULL;
    strtok_r(data, ":", &save); /* PWD */
    char *old_password = strtok_r(NULL, ":", &save);
    char *new_password = strtok_r(NULL, ":", &save);
    char *request_id = strtok_r(NULL, ":", &save);
    if (!old_password || !new_password || !request_id) {
        return;
    }

    char reply[96];
    /* 先校验旧密码，再校验新密码格式 */
    auth_result_t ar = auth_check_password(old_password);
    if (ar != AUTH_RESULT_OK) {
        snprintf(reply, sizeof(reply), "PWD_FAIL:%s:%s", request_id, auth_result_str(ar));
        publish_config_reply(reply);
        return;
    }
    if (!config_password_valid(new_password)) {
        snprintf(reply, sizeof(reply), "PWD_FAIL:%s:RANGE", request_id);
        publish_config_reply(reply);
        return;
    }

    door_config_t previous = s_config;
    portENTER_CRITICAL(&s_auth_mux);
    strlcpy(s_config.password, new_password, sizeof(s_config.password));
    portEXIT_CRITICAL(&s_auth_mux);
    /* 写 NVS 失败同样回滚 */
    if (config_save() != ESP_OK) {
        s_config = previous;
        snprintf(reply, sizeof(reply), "PWD_FAIL:%s:SAVE", request_id);
    } else {
        snprintf(reply, sizeof(reply), "PWD_OK:%s", request_id);
        ESP_LOGI(TAG, "config password updated");
    }
    publish_config_reply(reply);
}

/* ------------------------------------------------------------------ */
/* 业务动作                                                            */
/* ------------------------------------------------------------------ */

static void do_door_action(const char *source)
{
    /* 配置只在本任务中修改，因此一次开门过程始终使用同一组参数。 */
    int angle = s_config.angle;
    uint32_t hold_ms = s_config.hold_ms;

    ESP_LOGI(TAG, "[门锁] 开门 -> %d 度，保持 %lu ms（约 %lu 秒），来源=%s",
             angle, (unsigned long)hold_ms, (unsigned long)(hold_ms / 1000), source);
    /* 平滑转到开门角度（约 400ms），减小瞬间电流冲击与齿轮噪音，并立即上报状态 */
    servo_driver_set_angle_smooth(angle, 400);
    publish_servo_status(angle, source);

    /* 在独立任务里阻塞，不影响 MQTT 事件循环 */
    vTaskDelay(pdMS_TO_TICKS(hold_ms));

    /* 保持时间到，平滑回到关门角度 */
    ESP_LOGI(TAG, "[门锁] 保持结束，关门 -> %d 度", APP_ANGLE_IDLE);
    servo_driver_set_angle_smooth(APP_ANGLE_IDLE, 400);
    publish_servo_status(APP_ANGLE_IDLE, source);
}

/* 把 esp_err_t 翻译成 App 能看懂的简短原因 */
static const char *fp_err_name(esp_err_t err)
{
    switch (err) {
    case ESP_OK:               return "ok";
    case ESP_ERR_TIMEOUT:      return "timeout";      /* 超时没放手指 */
    case ESP_ERR_NOT_FOUND:    return "no_finger";    /* 无手指/特征太差 */
    case ESP_ERR_NO_MEM:       return "full";         /* 库满 */
    case ESP_ERR_INVALID_ARG:  return "range";        /* 编号越界 */
    case ESP_ERR_INVALID_CRC:  return "checksum";
    case ESP_ERR_INVALID_RESPONSE: return "response";
    default:                   return "error";
    }
}

/* 敏感指令密码校验失败时的统一回复，App 收到后引导用户回设置页重新验证密码 */
static void publish_auth_fail(const char *cmd_name)
{
    char reply[96];
    snprintf(reply, sizeof(reply),
             "{\"cmd\":\"%s\",\"result\":\"auth_fail\"}", cmd_name);
    publish_fp_report(reply);
}

static void do_fp_enroll(const char *data)
{
    char report[256];
    char pwd[APP_CFG_PASSWORD_MAX_LEN + 1];
    const char *name = "";
    if (!split_password_prefix(data, pwd, sizeof(pwd), &name)) {
        publish_fp_report("{\"cmd\":\"FP_ENROLL\",\"result\":\"bad_args\"}");
        return;
    }
    if (auth_check_password(pwd) != AUTH_RESULT_OK) {
        publish_auth_fail("FP_ENROLL");
        return;
    }
    if (strlen(name) > FP_NAME_MAX_BYTES) {
        snprintf(report, sizeof(report),
                 "{\"cmd\":\"FP_ENROLL\",\"result\":\"bad_name\",\"max\":%d}",
                 FP_NAME_MAX_BYTES);
        publish_fp_report(report);
        return;
    }

    if (!s_fp_ready) {
        publish_fp_report("{\"cmd\":\"FP_ENROLL\",\"result\":\"not_ready\"}");
        return;
    }

    /* 查数量、找空位同样要占用 UART：先暂停后台扫描，
       否则会和扫描任务同时读写指纹模块，读到的数量/页号可能不可靠 */
    fp_pause_scan();

    uint16_t count = 0;
    /* 先查当前数量，超过上限直接拒绝 */
    esp_err_t ret = fingerprint_driver_get_template_count(&count);
    if (ret != ESP_OK) {
        s_fp_scan_enabled = true;
        publish_fp_report("{\"cmd\":\"FP_ENROLL\",\"result\":\"count_fail\"}");
        return;
    }
    if (count >= APP_FP_MAX_TEMPLATES) {
        s_fp_scan_enabled = true;
        snprintf(report, sizeof(report),
                 "{\"cmd\":\"FP_ENROLL\",\"result\":\"library_full\",\"count\":%u}",
                 (unsigned)count);
        publish_fp_report(report);
        return;
    }

    /*
     * 不能直接用“已录入数量”当编号：模块可能带有出厂指纹，或删除后留下空洞，
     * 数量与空位并不一致。这里逐页探测，找到真正空闲的编号再存。
     */
    uint16_t page = 0;
    ret = fingerprint_driver_find_free_page(APP_FP_MAX_TEMPLATES, &page);
    if (ret != ESP_OK) {
        if (ret == ESP_ERR_NO_MEM || ret == ESP_ERR_INVALID_ARG) {
            /* 确实没有空位 / 页号越界：库满 */
            s_fp_scan_enabled = true;
            snprintf(report, sizeof(report),
                     "{\"cmd\":\"FP_ENROLL\",\"result\":\"library_full\",\"count\":%u}",
                     (unsigned)count);
            publish_fp_report(report);
            ESP_LOGW(TAG, "[指纹] 没有空闲编号：count=%u err=%s",
                     (unsigned)count, esp_err_to_name(ret));
            return;
        }
        /* 探测本身失败（个别模块不支持 LoadChar）：退回用已录入数量当编号 */
        ESP_LOGW(TAG, "[指纹] 空闲编号探测失败(%s)，回退使用编号=%u",
                 esp_err_to_name(ret), (unsigned)count);
        page = count;
    }
    ESP_LOGI(TAG, "[指纹] 本次录入使用编号=%u，名称=%s（当前已录入 %u 枚）",
             (unsigned)page, (name && name[0]) ? name : "(未命名)",
             (unsigned)count);

    /* 扫码已在函数开头暂停，录入期间保持暂停，避免抢 UART 和图像缓冲区 */
    /* 模块参数表里的注册次数只是模组建议值，这里强制用 10 次，
       避免模组返回 5 时改动不生效 */
    ESP_LOGI(TAG, "[指纹] 本次录入采集 %d 次（模组参数表建议 %u 次）",
             APP_FP_ENROLL_SAMPLES, (unsigned)fingerprint_driver_enroll_times());
    ret = fingerprint_driver_enroll(page, APP_FP_ENROLL_SAMPLES,
                                    APP_FP_ENROLL_TIMEOUT_MS);
    /* 先显示结果灯（成功绿/失败黄，1 秒后灭），再恢复扫描 */
    fingerprint_driver_led_feedback(ret == ESP_OK);

    /* 录入后重新读取数量，一并回报给 App；此时扫描仍暂停，避免抢串口 */
    uint16_t after = count;
    fingerprint_driver_get_template_count(&after);

    /* 录入结束，恢复后台扫描 */
    s_fp_scan_enabled = true;

    /* 成功后保存名称，App 下次可直接显示名字 */
    char saved_name[64] = { 0 };
    char esc[96] = { 0 };
    if (ret == ESP_OK) {
        if (name && name[0]) {
            snprintf(saved_name, sizeof(saved_name), "%s", name);
        } else {
            snprintf(saved_name, sizeof(saved_name), "指纹%u", (unsigned)page);
        }
        fp_name_save(page, saved_name);
        json_escape(saved_name, esc, sizeof(esc));
    }

    snprintf(report, sizeof(report),
             "{\"cmd\":\"FP_ENROLL\",\"result\":\"%s\",\"page\":%u,\"count\":%u,"
             "\"err\":\"%s\",\"name\":\"%s\"}",
             ret == ESP_OK ? "ok" : "fail", (unsigned)page, (unsigned)after,
             fp_err_name(ret), esc);
    publish_fp_report(report);

    if (ret != ESP_OK) {
        DIAG_W(DIAG_MOD_FP, ret, "指纹录入失败：编号=%u 原因=%s",
               (unsigned)page, fp_err_name(ret));
        ESP_LOGW(TAG, "[指纹] 录入失败：编号=%u 原因=%s（%s）",
                 (unsigned)page, fp_err_name(ret), esp_err_to_name(ret));
    }
}

/* 上报指纹列表：遍历已有模板的编号，带上保存过的名称（含指纹信息，需密码） */
static void do_fp_list(const char *data)
{
    static char report[4096];
    char pwd[APP_CFG_PASSWORD_MAX_LEN + 1];
    if (!split_password_prefix(data, pwd, sizeof(pwd), NULL) ||
        auth_check_password(pwd) != AUTH_RESULT_OK) {
        publish_auth_fail("FP_LIST");
        return;
    }

    if (!s_fp_ready) {
        publish_fp_report("{\"cmd\":\"FP_LIST\",\"result\":\"not_ready\"}");
        return;
    }

    fp_pause_scan();

    int cap = (int)sizeof(report);
    int n = snprintf(report, sizeof(report),
                     "{\"cmd\":\"FP_LIST\",\"result\":\"ok\",\"items\":[");
    int items = 0;
    esp_err_t probe_err = ESP_OK;

    for (uint16_t p = 0; p < FP_LIST_MAX_PAGES; p++) {
        /* 预留一条最长记录（约 120 字节）+ 结尾块（约 16 字节），
           否则 snprintf 返回值可能超过 cap，导致 (cap - n) 下溢成超大 size_t */
        if (n < 0 || n > cap - 140) {
            break;   /* 报文快满了，后面的不再上报 */
        }
        bool occupied = false;
        esp_err_t pr = fingerprint_driver_is_page_occupied(p, &occupied);
        if (pr != ESP_OK) {
            probe_err = pr;
            break;
        }
        if (!occupied) {
            continue;
        }

        char name[64];
        if (!fp_name_load(p, name, sizeof(name)) || !name[0]) {
            snprintf(name, sizeof(name), "未命名%u", (unsigned)p);
        }
        char esc[96];
        json_escape(name, esc, sizeof(esc));
        int before = n;
        int add = snprintf(report + n, (size_t)(cap - n),
                           "%s{\"page\":%u,\"name\":\"%s\"}",
                           items ? "," : "", (unsigned)p, esc);
        if (add < 0 || add > cap - n - 16) {
            /* 放不下就回滚，保证结尾还能正常写入，JSON 不会被截断 */
            n = before;
            break;
        }
        n += add;
        items++;
    }

    s_fp_scan_enabled = true;

    /* 一条都没读到且探测出错：不要谎报“0 枚”，如实返回失败 */
    if (probe_err != ESP_OK && items == 0) {
        publish_fp_report("{\"cmd\":\"FP_LIST\",\"result\":\"fail\"}");
        DIAG_W(DIAG_MOD_FP, probe_err, "[指纹] 列表读取失败：%s", esp_err_to_name(probe_err));
        ESP_LOGW(TAG, "[指纹] 列表读取失败：%s", esp_err_to_name(probe_err));
        return;
    }

    snprintf(report + n, (size_t)(cap - n), "],\"count\":%d}", items);
    publish_fp_report(report);
    ESP_LOGI(TAG, "[指纹] 列表上报：共 %d 枚", items);
}

/* 删除指定编号的指纹（连同名称一起删），报文格式 pwd:page */
static void do_fp_del(const char *data)
{
    char report[160];
    char pwd[APP_CFG_PASSWORD_MAX_LEN + 1];
    const char *page_s = NULL;
    if (!split_password_prefix(data, pwd, sizeof(pwd), &page_s) || !page_s[0]) {
        publish_fp_report("{\"cmd\":\"FP_DEL\",\"result\":\"bad_args\"}");
        return;
    }
    if (auth_check_password(pwd) != AUTH_RESULT_OK) {
        publish_auth_fail("FP_DEL");
        return;
    }
    char *end = NULL;
    long page = strtol(page_s, &end, 10);
    if (!end || *end != '\0' || page < 0 || page >= APP_FP_MAX_TEMPLATES) {
        snprintf(report, sizeof(report),
                 "{\"cmd\":\"FP_DEL\",\"result\":\"range\"}");
        publish_fp_report(report);
        return;
    }

    if (!s_fp_ready) {
        publish_fp_report("{\"cmd\":\"FP_DEL\",\"result\":\"not_ready\"}");
        return;
    }

    fp_pause_scan();
    esp_err_t ret = fingerprint_driver_delete_page((uint16_t)page);
    s_fp_scan_enabled = true;

    if (ret == ESP_OK) {
        fp_name_save((uint16_t)page, NULL);
        ESP_LOGI(TAG, "[指纹] 已删除编号 %ld", page);
    } else {
        DIAG_W(DIAG_MOD_FP, ret, "指纹删除失败：编号=%ld 原因=%s",
               page, fp_err_name(ret));
    }

    snprintf(report, sizeof(report),
             "{\"cmd\":\"FP_DEL\",\"result\":\"%s\",\"page\":%ld,\"err\":\"%s\"}",
             ret == ESP_OK ? "ok" : "fail", page, fp_err_name(ret));
    publish_fp_report(report);
}

static void do_fp_clear(const char *data)
{
    char report[128];
    char pwd[APP_CFG_PASSWORD_MAX_LEN + 1];
    if (!split_password_prefix(data, pwd, sizeof(pwd), NULL) ||
        auth_check_password(pwd) != AUTH_RESULT_OK) {
        publish_auth_fail("FP_CLEAR");
        return;
    }

    if (!s_fp_ready) {
        publish_fp_report("{\"cmd\":\"FP_CLEAR\",\"result\":\"not_ready\"}");
        return;
    }

    /* 清空同样要先暂停扫描，防止并发访问模块 */
    fp_pause_scan();
    esp_err_t ret = fingerprint_driver_clear_all();
    s_fp_scan_enabled = true;

    /* 指纹清空后，把保存的名称也一起清掉 */
    if (ret == ESP_OK) {
        fp_names_clear_all();
    }

    snprintf(report, sizeof(report),
             "{\"cmd\":\"FP_CLEAR\",\"result\":\"%s\"}",
             ret == ESP_OK ? "ok" : "fail");
    publish_fp_report(report);
}

static void do_fp_count(const char *data)
{
    char report[128];
    uint16_t count = 0;
    char pwd[APP_CFG_PASSWORD_MAX_LEN + 1];
    if (!split_password_prefix(data, pwd, sizeof(pwd), NULL) ||
        auth_check_password(pwd) != AUTH_RESULT_OK) {
        publish_auth_fail("FP_COUNT");
        return;
    }

    if (!s_fp_ready) {
        publish_fp_report("{\"cmd\":\"FP_COUNT\",\"result\":\"not_ready\"}");
        return;
    }

    /* 读数量也会占用 UART，先暂停后台扫描，避免读回乱码 */
    fp_pause_scan();
    esp_err_t ret = fingerprint_driver_get_template_count(&count);
    s_fp_scan_enabled = true;
    /* 无论成功失败都返回一条 JSON，App 端好判断 */
    snprintf(report, sizeof(report),
             "{\"cmd\":\"FP_COUNT\",\"result\":\"%s\",\"count\":%u}",
             ret == ESP_OK ? "ok" : "fail", (unsigned)count);
    publish_fp_report(report);
}

/* 上报设备信息：固件版本 + 硬件号（MAC）+ 芯片型号 + 当前指纹数量 */
static void do_report_info(void)
{
    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_WIFI_STA);

    uint16_t count = 0;
    if (s_fp_ready) {
        /* 读数量会占用 UART，先暂停后台扫描再读 */
        fp_pause_scan();
        if (fingerprint_driver_get_template_count(&count) != ESP_OK) {
            count = 0;
        }
        s_fp_scan_enabled = true;
    }

    char hw[24];
    snprintf(hw, sizeof(hw), "C3-%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    char report[360];
    snprintf(report, sizeof(report),
             "{\"cmd\":\"INFO\",\"fw\":\"%s\",\"hw\":\"%s\","
             "\"mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\","
             "\"chip\":\"%s\",\"fp\":%u,\"fp_ready\":%s,"
             "\"reset\":\"%s\",\"up\":%lu,\"diag\":1}",
             APP_FW_VERSION, hw,
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
             CONFIG_IDF_TARGET, (unsigned)count, s_fp_ready ? "true" : "false",
             diag_reset_reason_str(), (unsigned long)diag_uptime_s());
    publish_fp_report(report);
    ESP_LOGI(TAG, "[设备] 信息上报：版本=%s 硬件号=%s 指纹=%u 枚",
             APP_FW_VERSION, hw, (unsigned)count);
}

/* 轻量心跳：App 只用它判断设备在线，不写入活动流 */
static void publish_heartbeat(void)
{
    if (!wifi_service_is_connected() || !bemfa_mqtt_is_connected()) {
        return;
    }
    char payload[160];
    snprintf(payload, sizeof(payload),
             "{\"cmd\":\"HB\",\"fw\":\"%s\",\"up\":%lu,\"seq\":%lu}",
             APP_FW_VERSION, (unsigned long)diag_uptime_s(),
             (unsigned long)next_event_seq());
    (void)bemfa_mqtt_publish(status_topic(), payload);
}

static bool enqueue_to(QueueHandle_t queue, servo_cmd_type_t type,
                       const char *source, const char *data)
{
    if (!queue) {
        return false;
    }
    servo_cmd_t cmd = { 0 };
    cmd.type = type;
    if (source) {
        strncpy(cmd.source, source, sizeof(cmd.source) - 1);
    }
    if (data) {
        strncpy(cmd.data, data, sizeof(cmd.data) - 1);
    }
    /* 最多等 100ms 入队，队列满就丢弃并告警 */
    if (xQueueSend(queue, &cmd, pdMS_TO_TICKS(100)) != pdTRUE) {
        DIAG_W(DIAG_MOD_SYS, type, "命令队列已满，cmd=%d 被丢弃", (int)type);
        ESP_LOGW(TAG, "queue full, cmd %d dropped", type);
        return false;
    }
    return true;
}

/* 快速指令：参数配置 / 改密 / OTA 触发 */
static void enqueue_cmd(servo_cmd_type_t type, const char *source, const char *data)
{
    enqueue_to(s_cmd_queue, type, source, data);
}

/* 慢指令：指纹管理 / 设备信息 / 诊断日志 / webhook（独立任务，不阻塞开门与配置） */
static void enqueue_admin(servo_cmd_type_t type, const char *source, const char *data)
{
    enqueue_to(s_admin_queue, type, source, data);
}

/* 远程诊断：解析 pwd:page:req，把一页日志发到 servo004 */
static void do_diag_dump(const char *data)
{
    char buf[320];
    if (!data) return;
    strncpy(buf, data, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';

    char *p1 = strchr(buf, ':');
    if (!p1) return;
    *p1 = '\0';
    char *p2 = strchr(p1 + 1, ':');
    if (!p2) return;
    *p2 = '\0';

    const char *pwd = buf;
    const char *page_s = p1 + 1;
    const char *req = p2 + 1;

    if (auth_check_password(pwd) != AUTH_RESULT_OK) {
        char reply[160];
        snprintf(reply, sizeof(reply),
                 "{\"cmd\":\"LOG\",\"v\":1,\"req\":\"%s\",\"err\":\"AUTH\"}", req);
        bemfa_mqtt_publish(APP_BEMFA_TOPIC_LOG, reply);
        return;
    }

    long page = strtol(page_s, NULL, 10);
    if (page < 0) page = 0;

    char reply[1300];
    esp_err_t ret = diag_dump_page((uint16_t)page, req, reply, sizeof(reply));
    if (ret != ESP_OK) {
        snprintf(reply, sizeof(reply),
                 "{\"cmd\":\"LOG\",\"v\":1,\"req\":\"%s\",\"err\":\"PAGE\"}", req);
    }
    bemfa_mqtt_publish(APP_BEMFA_TOPIC_LOG, reply);
}

/* 远程诊断：WEBHOOK:pwd:req:url */
static void do_webhook_set(const char *data)
{
    char buf[320];
    if (!data) return;
    strncpy(buf, data, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';

    char *p1 = strchr(buf, ':');
    if (!p1) return;
    *p1 = '\0';
    char *p2 = strchr(p1 + 1, ':');
    if (!p2) return;
    *p2 = '\0';

    const char *pwd = buf;
    const char *req = p1 + 1;
    const char *url = p2 + 1;

    char reply[180];
    if (auth_check_password(pwd) != AUTH_RESULT_OK) {
        snprintf(reply, sizeof(reply), "WEBHOOK_FAIL:%s:AUTH", req);
    } else {
        esp_err_t ret = diag_set_webhook(url);
        if (ret == ESP_OK) {
            snprintf(reply, sizeof(reply), "WEBHOOK_OK:%s", req);
        } else if (ret == ESP_ERR_INVALID_ARG) {
            snprintf(reply, sizeof(reply), "WEBHOOK_FAIL:%s:URL", req);
        } else {
            snprintf(reply, sizeof(reply), "WEBHOOK_FAIL:%s:NVS", req);
        }
    }
    bemfa_mqtt_publish(status_topic(), reply);
}

/* 远程诊断：WEBHOOK_TEST:pwd:req */
static void do_webhook_test(const char *data)
{
    char buf[160];
    if (!data) return;
    strncpy(buf, data, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';

    char *p1 = strchr(buf, ':');
    if (!p1) return;
    *p1 = '\0';

    const char *pwd = buf;
    const char *req = p1 + 1;

    char reply[160];
    if (auth_check_password(pwd) != AUTH_RESULT_OK) {
        snprintf(reply, sizeof(reply), "WEBHOOK_TEST_FAIL:%s:AUTH", req);
    } else {
        esp_err_t ret = diag_test_webhook();
        if (ret == ESP_OK) {
            snprintf(reply, sizeof(reply), "WEBHOOK_TEST_OK:%s", req);
        } else if (ret == ESP_ERR_INVALID_STATE) {
            snprintf(reply, sizeof(reply), "WEBHOOK_TEST_FAIL:%s:NO_URL", req);
        } else {
            snprintf(reply, sizeof(reply), "WEBHOOK_TEST_FAIL:%s:SEND", req);
        }
    }
    bemfa_mqtt_publish(status_topic(), reply);
}

/* 暂停后台扫描，并等待当前这一轮扫描结束（最多 4 秒） */
static void fp_pause_scan(void)
{
    /* 置标志后轮询等待，最多等 40 * 100ms = 4 秒 */
    s_fp_scan_enabled = false;
    for (int i = 0; i < 40 && s_fp_scanning; i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    /* 暂停扫描后立刻灭灯，避免上一次成功的绿灯一直亮到设置结束 */
    fingerprint_driver_led_off();
}

/* 投递一次开门动作：入队即置忙，失败则回滚 */
static bool enqueue_trigger(const char *source)
{
    if (s_busy) {
        return false;
    }
    s_busy = true;

    servo_cmd_t cmd = { 0 };
    cmd.type = CMD_TRIGGER;
    if (source) {
        strncpy(cmd.source, source, sizeof(cmd.source) - 1);
    }
    /* 入队失败要回滚 s_busy，否则之后再也开不了门 */
    if (!s_door_queue ||
        xQueueSend(s_door_queue, &cmd, pdMS_TO_TICKS(100)) != pdTRUE) {
        s_busy = false;
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* 任务                                                                */
/* ------------------------------------------------------------------ */

static void publish_ota_reply(const char *cmd, const char *error, const char *req)
{
    char report[192];
    if (error) {
        snprintf(report, sizeof(report),
                 "{\"cmd\":\"%s\",\"error\":\"%s\",\"req\":\"%s\"}",
                 cmd, error, req ? req : "");
    } else {
        snprintf(report, sizeof(report),
                 "{\"cmd\":\"%s\",\"req\":\"%s\"}", cmd, req ? req : "");
    }
    publish_fp_report(report);
}

/* OTA 指令数据格式：pwd:sha256:req，sha256 来自发布清单 version.json */
static void do_ota_start(const char *data)
{
    char pwd[APP_CFG_PASSWORD_MAX_LEN + 1];
    const char *rest = NULL;
    if (!split_password_prefix(data, pwd, sizeof(pwd), &rest)) {
        publish_ota_reply("OTA_FAIL", "BAD_ARGS", "");
        return;
    }
    const char *colon = strchr(rest, ':');
    if (!colon || (size_t)(colon - rest) != 64) {
        publish_ota_reply("OTA_FAIL", "BAD_SHA", "");
        return;
    }
    char sha[65];
    memcpy(sha, rest, 64);
    sha[64] = '\0';
    for (int i = 0; i < 64; i++) {
        char c = sha[i];
        bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!hex) {
            publish_ota_reply("OTA_FAIL", "BAD_SHA", "");
            return;
        }
    }

    const char *req_raw = colon + 1;
    size_t rlen = strlen(req_raw);
    if (rlen == 0 || rlen > 40) {
        publish_ota_reply("OTA_FAIL", "BAD_REQ", "");
        return;
    }
    for (size_t i = 0; i < rlen; i++) {
        char c = req_raw[i];
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') || c == '_' || c == '-';
        if (!ok) {
            publish_ota_reply("OTA_FAIL", "BAD_REQ", "");
            return;
        }
    }
    char req[41];
    strlcpy(req, req_raw, sizeof(req));

    if (auth_check_password(pwd) != AUTH_RESULT_OK) {
        publish_ota_reply("OTA_FAIL", "AUTH", req);
        return;
    }
    if (!wifi_service_is_connected()) {
        publish_ota_reply("OTA_FAIL", "NO_NET", req);
        return;
    }

    ESP_LOGI(TAG, "OTA upgrade command received, sha256=%.8s..., req=%s", sha, req);
    esp_err_t ret = ota_service_start_upgrade(APP_OTA_FIRMWARE_URL, sha, req);
    if (ret != ESP_OK) {
        publish_ota_reply("OTA_FAIL", esp_err_to_name(ret), req);
    }
}

/*
 * 开门任务：只负责舵机动作。保持 1~60 秒期间只阻塞这个任务，
 * 不会再把配置、指纹查询、心跳等指令全部卡住。
 */
static void door_task(void *arg)
{
    servo_cmd_t cmd;
    while (1) {
        if (xQueueReceive(s_door_queue, &cmd, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (cmd.type == CMD_TRIGGER) {
            do_door_action(cmd.source[0] ? cmd.source : "unknown");
        }
        s_busy = false;
    }
}

/*
 * 快速指令任务：配置 / 改密 / OTA 触发（都在百毫秒级完成）
 */
static void servo_action_task(void *arg)
{
    servo_cmd_t cmd;

    while (1) {
        /* 无指令时永久阻塞，不占用 CPU */
        if (xQueueReceive(s_cmd_queue, &cmd, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        switch (cmd.type) {
        case CMD_OTA_START:
            do_ota_start(cmd.data);
            break;

        case CMD_CFG_AUTH:
            do_cfg_auth(cmd.data);
            break;

        case CMD_CFG_SET:
            do_cfg_set(cmd.data);
            break;

        case CMD_CFG_PASSWORD:
            do_cfg_password(cmd.data);
            break;

        default:
            break;
        }
    }
}

/*
 * 慢指令任务：指纹录入/列表/删除/清空/计数、设备信息、诊断日志、webhook。
 * 指纹录入最长几分钟、HTTP 诊断最长几十秒，独立任务运行避免影响开门。
 */
static void admin_task(void *arg)
{
    servo_cmd_t cmd;

    while (1) {
        if (xQueueReceive(s_admin_queue, &cmd, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        switch (cmd.type) {
        case CMD_FP_ENROLL:
            do_fp_enroll(cmd.data);
            break;

        case CMD_FP_LIST:
            do_fp_list(cmd.data);
            break;

        case CMD_FP_DEL:
            do_fp_del(cmd.data);
            break;

        case CMD_FP_CLEAR:
            do_fp_clear(cmd.data);
            break;

        case CMD_FP_COUNT:
            do_fp_count(cmd.data);
            break;

        case CMD_DEV_INFO:
            do_report_info();
            break;

        case CMD_DIAG_DUMP:
            do_diag_dump(cmd.data);
            break;

        case CMD_WEBHOOK_SET:
            do_webhook_set(cmd.data);
            break;

        case CMD_WEBHOOK_TEST:
            do_webhook_test(cmd.data);
            break;

        default:
            break;
        }
    }
}

/*
 * 指纹扫描任务：
 *   在后台循环「采集图像 -> 搜索指纹库」。
 *   匹配成功后投递开门指令；未匹配/无手指不算错误。
 */
static void fp_scan_task(void *arg)
{
    uint16_t page_id = 0;
    uint16_t score = 0;
    /* 指纹失败上报节流：同一根手指反复按只报一次，避免刷屏 */
    TickType_t last_fail_report = 0;

    while (1) {
        /* 指纹未就绪时休眠轮询，避免空转占 CPU */
        if (!s_fp_ready) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        /* 先占位再检查暂停标志，避免和 fp_pause_scan() 抢模块 */
        s_fp_scanning = true;
        if (!s_fp_scan_enabled) {
            s_fp_scanning = false;
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        esp_err_t ret = fingerprint_driver_capture_and_search(
            &page_id, &score, APP_FP_SCAN_TIMEOUT_MS);
        /* 扫描结束，释放占用标志，fp_pause_scan 才能继续 */
        s_fp_scanning = false;

        if (ret == ESP_OK) {
            /* 比对成功：先判冷却再决定是否投递，避免日志先说开门再被忽略 */
            if (xTaskGetTickCount() < s_fp_cooldown) {
                /* 开门保持时间+3秒还没结束，手指可能还没拿开，本次不触发 */
                ESP_LOGI(TAG, "[指纹] 识别成功：编号=%u 分数=%u，但冷却中，本次不开门",
                         (unsigned)page_id, (unsigned)score);
            } else if (!enqueue_trigger("fingerprint")) {
                ESP_LOGW(TAG, "busy, fingerprint trigger dropped");
            } else {
                ESP_LOGI(TAG, "[指纹] 识别成功：编号=%u 分数=%u，触发开门",
                         (unsigned)page_id, (unsigned)score);
                /* 冷却 = 保持时间 + 3 秒，保证关门后手拿开了才会再次触发 */
                s_fp_cooldown = xTaskGetTickCount() +
                                pdMS_TO_TICKS(s_config.hold_ms + 3000);
                /* 上报活动事件：指纹识别成功（App 活动流显示） */
                char ev[96];
                snprintf(ev, sizeof(ev),
                         "{\"cmd\":\"FP_MATCH\",\"result\":\"ok\",\"page\":%u,\"score\":%u}",
                         (unsigned)page_id, (unsigned)score);
                publish_fp_report(ev);
            }
            /* 避免手指一直按着时反复触发 */
            vTaskDelay(pdMS_TO_TICKS(1000));
        } else if (ret == ESP_ERR_NOT_FOUND) {
            ESP_LOGI(TAG, "[指纹] 识别失败：指纹不在库中");
            /* 节流：距上次失败上报不足 3 秒就跳过，防止手指一直按着刷屏 */
            TickType_t now = xTaskGetTickCount();
            if (now - last_fail_report >= pdMS_TO_TICKS(3000)) {
                last_fail_report = now;
                publish_fp_report("{\"cmd\":\"FP_MATCH\",\"result\":\"fail\"}");
            }
            vTaskDelay(pdMS_TO_TICKS(300));
        } else if (ret == ESP_ERR_TIMEOUT) {
            /* 没有手指，稍作停顿再继续轮询 */
            vTaskDelay(pdMS_TO_TICKS(50));
        } else {
            DIAG_W(DIAG_MOD_FP, ret, "[指纹] 扫描出错：%s", esp_err_to_name(ret));
            ESP_LOGW(TAG, "[指纹] 扫描出错：%s", esp_err_to_name(ret));
            vTaskDelay(pdMS_TO_TICKS(500));
        }
    }
}

/*
 * 指令分发：cmd 为不带前缀的指令名（OPEN/AUTH/CFG/PWD/FP_xxx 等），
 * data 为冒号后的参数部分。signed_ok 表示是否通过 V2 签名校验。
 *   - 开门(OPEN)、指纹增删改(FP_ENROLL/FP_DEL/FP_CLEAR)、OTA_START 只接受签名指令；
 *   - 其它指令即使走旧版明文（兼容模式），内部也必须再通过设备设置密码校验。
 */
static void dispatch_command(const char *cmd, const char *data, bool signed_ok)
{
    if (!cmd || !data) {
        return;
    }

    /* 危险指令：旧版明文一律拒绝（on/off 也不在允许列表里） */
    bool dangerous = (strcmp(cmd, "OPEN") == 0) ||
                     (strcmp(cmd, "FP_ENROLL") == 0) ||
                     (strcmp(cmd, "FP_DEL") == 0) ||
                     (strcmp(cmd, "FP_CLEAR") == 0) ||
                     (strcmp(cmd, "OTA_START") == 0);
    if (dangerous && !signed_ok) {
        ESP_LOGW(TAG, "[安全] 未签名的危险指令被拒绝：%s", cmd);
        return;
    }

    if (strcmp(cmd, "OPEN") == 0) {
        if (!enqueue_trigger("mqtt")) {
            ESP_LOGW(TAG, "busy, MQTT open command dropped");
        }
        return;
    }

    char payload[320];
    if (strcmp(cmd, "AUTH") == 0) {
        if (strlen(data) + 6 >= sizeof(payload)) return;
        snprintf(payload, sizeof(payload), "AUTH:%s", data);
        enqueue_cmd(CMD_CFG_AUTH, "mqtt", payload);
    } else if (strcmp(cmd, "CFG") == 0) {
        if (strlen(data) + 5 >= sizeof(payload)) return;
        snprintf(payload, sizeof(payload), "CFG:%s", data);
        enqueue_cmd(CMD_CFG_SET, "mqtt", payload);
    } else if (strcmp(cmd, "PWD") == 0) {
        if (strlen(data) + 5 >= sizeof(payload)) return;
        snprintf(payload, sizeof(payload), "PWD:%s", data);
        enqueue_cmd(CMD_CFG_PASSWORD, "mqtt", payload);
    } else if (strcmp(cmd, "OTA_START") == 0) {
        enqueue_cmd(CMD_OTA_START, "mqtt", data);
    } else if (strcmp(cmd, "FP_ENROLL") == 0) {
        enqueue_admin(CMD_FP_ENROLL, "mqtt", data);
    } else if (strcmp(cmd, "FP_LIST") == 0) {
        enqueue_admin(CMD_FP_LIST, "mqtt", data);
    } else if (strcmp(cmd, "FP_DEL") == 0) {
        enqueue_admin(CMD_FP_DEL, "mqtt", data);
    } else if (strcmp(cmd, "FP_CLEAR") == 0) {
        enqueue_admin(CMD_FP_CLEAR, "mqtt", data);
    } else if (strcmp(cmd, "FP_COUNT") == 0) {
        enqueue_admin(CMD_FP_COUNT, "mqtt", data);
    } else if (strcmp(cmd, "APP_INFO") == 0) {
        enqueue_admin(CMD_DEV_INFO, "mqtt", NULL);
    } else if (strcmp(cmd, "LOG_DUMP") == 0) {
        enqueue_admin(CMD_DIAG_DUMP, "mqtt", data);
    } else if (strcmp(cmd, "WEBHOOK") == 0) {
        enqueue_admin(CMD_WEBHOOK_SET, "mqtt", data);
    } else if (strcmp(cmd, "WEBHOOK_TEST") == 0) {
        enqueue_admin(CMD_WEBHOOK_TEST, "mqtt", data);
    } else if (strcmp(cmd, "DIAG_OFF") == 0) {
        diag_session_close();
    } else {
        ESP_LOGW(TAG, "unknown command: %s (signed=%d)", cmd, signed_ok ? 1 : 0);
    }
}

/*
 * 巴法云消息回调。
 * 只做「验签 + 解析指令 + 投递队列」；密码、数值校验和 NVS 写入都在任务中执行。
 *
 * V2 签名报文格式：V2:<cmd>:<ts>:<nonce>:<sig>:<data>
 * 旧版明文指令仅在 APP_ALLOW_LEGACY_CMDS=1 时放行受限指令（且仍需设置密码）。
 */
static void on_bemfa_message(const char *topic, const char *data, int data_len)
{
    if (!topic || strcmp(topic, APP_BEMFA_TOPIC) != 0 || !data || data_len <= 0) {
        return;
    }

    /* --- 1. 新版签名指令（App v1.3.0+，当前 v1.3.1） --- */
    if (data_len >= 3 && memcmp(data, "V2:", 3) == 0) {
        char cmd[32];
        char payload[320];
        if (!cmd_auth_verify_v2(data, data_len, cmd, sizeof(cmd),
                                payload, sizeof(payload))) {
            ESP_LOGW(TAG, "[安全] 签名无效或已重放的指令，已丢弃");
            return;
        }
        ESP_LOGI(TAG, "[云] 收到签名指令：%s（data=%d 字节）", cmd, (int)strlen(payload));
        dispatch_command(cmd, payload, true);
        return;
    }

    /* --- 2. 旧版明文指令：默认只允许带密码校验的指令，开门/指纹写入/OTA 一律拒绝 --- */
#if APP_ALLOW_LEGACY_CMDS
    const char *colon = memchr(data, ':', (size_t)data_len);
    int cmd_len = colon ? (int)(colon - data) : data_len;
    if (cmd_len <= 0 || cmd_len > 24) {
        ESP_LOGW(TAG, "[安全] 旧版指令格式非法，已丢弃");
        return;
    }
    char lcmd[25];
    memcpy(lcmd, data, (size_t)cmd_len);
    lcmd[cmd_len] = '\0';
    char ldata[320];
    int dlen = colon ? data_len - cmd_len - 1 : 0;
    if (dlen >= (int)sizeof(ldata)) {
        ESP_LOGW(TAG, "[安全] 旧版指令过长，已丢弃");
        return;
    }
    if (colon && dlen > 0) {
        memcpy(ldata, colon + 1, (size_t)dlen);
    }
    ldata[dlen] = '\0';
    /* on/off 已被下方白名单排除（不会进入分发），旧版明文无法再开门 */
    dispatch_command(lcmd, ldata, false);
#else
    ESP_LOGW(TAG, "[安全] 未签名指令已丢弃（APP_ALLOW_LEGACY_CMDS=0）");
#endif
}

/* ------------------------------------------------------------------ */
/* 初始化                                                              */
/* ------------------------------------------------------------------ */

/*
 * 上线/心跳监控：
 *  1. MQTT 连上（含断线重连）时上报一次完整设备信息，App 活动流显示“设备在线”；
 *  2. 之后每 APP_HEARTBEAT_INTERVAL_S 秒发一条轻量 HB，App 据此显示在线/离线；
 *  3. OTA 新固件首次启动做健康确认：联网成功即确认有效，否则超时自动回滚。
 */
static void online_monitor_task(void *arg)
{
    bool was_mqtt = false;
    bool boot_checked = false;
    TickType_t boot_ticks = xTaskGetTickCount();
    TickType_t last_hb = 0;

    while (1) {
        bool wifi = wifi_service_is_connected();
        bool mqtt = wifi && bemfa_mqtt_is_connected();

        /* OTA 防变砖健康检查 */
        if (!boot_checked) {
            if (!ota_service_boot_is_pending_verify()) {
                boot_checked = true;
            } else if (wifi) {
                ota_service_mark_running_valid();
                boot_checked = true;
            } else if ((TickType_t)(xTaskGetTickCount() - boot_ticks) >=
                       pdMS_TO_TICKS(APP_OTA_HEALTH_TIMEOUT_S * 1000)) {
                ESP_LOGE(TAG, "[OTA] 新固件启动后 %d 秒内未联网，自动回滚旧固件",
                         APP_OTA_HEALTH_TIMEOUT_S);
                ota_service_rollback_and_reboot();
                boot_checked = true;   /* 回滚失败也不重复调用 */
            }
        }

        if (mqtt && !was_mqtt) {
            /* 刚上线/重连：先上报完整 INFO，随后再按心跳周期发 HB */
            enqueue_admin(CMD_DEV_INFO, "boot", NULL);
            last_hb = xTaskGetTickCount();
        } else if (mqtt) {
            TickType_t now = xTaskGetTickCount();
            if ((TickType_t)(now - last_hb) >=
                pdMS_TO_TICKS(APP_HEARTBEAT_INTERVAL_S * 1000)) {
                last_hb = now;
                publish_heartbeat();
            }
        } else {
            last_hb = 0;
        }
        was_mqtt = mqtt;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

esp_err_t app_servo_start(void)
{
    ESP_LOGI(TAG, "[系统] 固件版本 %s（构建 %s %s）（指纹命名录入/列表/任意删除 + 设备信息上报 + 上报主题 servo003 + HTTPS 远程升级）",
             APP_FW_VERSION, __DATE__, __TIME__);

    /* --- 1. 配置与驱动层：加载 NVS 参数，舵机初始化并归位 --- */
    config_load();
    cmd_auth_init();
    ESP_ERROR_CHECK(servo_driver_init(APP_SERVO_GPIO));
    ESP_ERROR_CHECK(servo_driver_set_angle(APP_ANGLE_IDLE));

    /* --- 2. 驱动层：指纹模块（失败不阻断 MQTT 控制） --- */
    esp_err_t fp_ret = fingerprint_driver_init(APP_FP_UART_NUM,
                                               APP_FP_TX_GPIO,
                                               APP_FP_RX_GPIO,
                                               APP_FP_BAUD_RATE);
    if (fp_ret == ESP_OK) {
        /* ZW101 握手指令 0x35，失败只告警，仍尝试密码校验 */
        esp_err_t hs = fingerprint_driver_handshake();
        if (hs != ESP_OK) {
            ESP_LOGW(TAG, "ZW101 handshake failed (%s), continue anyway",
                     esp_err_to_name(hs));
        }
        /* 出厂密码 0x00000000，如果模块被改过密码这里会失败 */
        fp_ret = fingerprint_driver_verify_password(APP_FP_PASSWORD);
    }
    if (fp_ret == ESP_OK) {
        /* 能读到数量才算模块真正可用 */
        uint16_t count = 0;
        fp_ret = fingerprint_driver_get_template_count(&count);
        if (fp_ret == ESP_OK) {
            s_fp_ready = true;
            ESP_LOGI(TAG, "[指纹] 模块就绪，已录入 %u 枚指纹", (unsigned)count);
            /* 读取模组参数表，用实际注册次数/容量；失败则用默认值 */
            fingerprint_sys_params_t fp_params = { 0 };
            fingerprint_driver_read_sys_params(&fp_params);
            /* 初始化灯光：读 LED 类型、切手动模式、待机灭灯 */
            fingerprint_driver_led_init();
        }
    }
    if (!s_fp_ready) {
        /* 指纹失败不影响 Wi-Fi/MQTT 开关门，仅记录错误 */
        DIAG_E(DIAG_MOD_FP, fp_ret, "fingerprint not ready (%s), running without it",
               esp_err_to_name(fp_ret));
        ESP_LOGE(TAG, "fingerprint not ready (%s), running without it",
                 esp_err_to_name(fp_ret));
    }

    /* --- 3. 应用层内部：三条队列 + 开门/快速指令/慢指令/指纹扫描任务 --- */
    s_door_queue = xQueueCreate(2, sizeof(servo_cmd_t));
    s_cmd_queue = xQueueCreate(4, sizeof(servo_cmd_t));
    s_admin_queue = xQueueCreate(4, sizeof(servo_cmd_t));
    if (!s_door_queue || !s_cmd_queue || !s_admin_queue) {
        /* 队列创建失败一般就是内存不足 */
        return ESP_ERR_NO_MEM;
    }
    /* 优先级：开门/快速指令/慢指令 5，扫描 4，监控 1；
       慢指令任务 10KB 栈（HTTPS 诊断请求 + 4KB 指纹列表 JSON 比较大） */
    if (!xTaskCreate(door_task, "door_task", 4096, NULL, 5, NULL) ||
        !xTaskCreate(servo_action_task, "servo_action", 4096, NULL, 5, NULL) ||
        !xTaskCreate(admin_task, "admin_task", 10240, NULL, 5, NULL) ||
        !xTaskCreate(fp_scan_task, "fp_scan", 4096, NULL, 4, NULL) ||
        !xTaskCreate(online_monitor_task, "online_mon", 3072, NULL, 1, NULL)) {
        /* 任务没建起来，后面 Wi-Fi/MQTT 反而是“活着但不工作”，不如直接报错重启 */
        ESP_LOGE(TAG, "创建任务失败（内存不足），设备无法工作");
        return ESP_ERR_NO_MEM;
    }

    /* --- 4. 服务层：Wi-Fi（最多等 15 秒，连不上先继续启动，后台自动退避重连） --- */
    ESP_ERROR_CHECK(wifi_service_init(APP_WIFI_SSID, APP_WIFI_PASSWORD));
    esp_err_t wifi_ret = wifi_service_wait_connected(15000);
    if (wifi_ret != ESP_OK) {
        /* 不阻塞启动：指纹本地开门不依赖网络，MQTT/OTA 等联网后由服务自动恢复 */
        ESP_LOGW(TAG, "[网络] 15 秒内未连上 Wi-Fi，先离线运行；后台继续重连");
    }

    /* --- 5. 服务层：OTA --- */
    ESP_ERROR_CHECK(ota_service_init(APP_BEMFA_TOPIC_OTA_REPORT));

    /* --- 6. 服务层：巴法云 MQTT --- */
    ESP_ERROR_CHECK(bemfa_mqtt_set_callback(on_bemfa_message));
    ESP_ERROR_CHECK(bemfa_mqtt_init(APP_BEMFA_CLIENT_ID));
    /* 订阅控制主题，App 下发的指令都从这里来 */
    ESP_ERROR_CHECK(bemfa_mqtt_subscribe(APP_BEMFA_TOPIC));

    /* 远程诊断上传任务：WiFi 已连接、MQTT 已初始化，可以开始补发启动日志 */
    esp_err_t diag_ret = diag_upload_start();
    if (diag_ret != ESP_OK) {
        ESP_LOGW(TAG, "diag upload start failed: %s", esp_err_to_name(diag_ret));
    }

    ESP_LOGI(TAG, "[系统] 启动完成：舵机=GPIO%d，指纹=UART%d(TX%d/RX%d)，主题=%s",
             APP_SERVO_GPIO, APP_FP_UART_NUM,
             APP_FP_TX_GPIO, APP_FP_RX_GPIO, APP_BEMFA_TOPIC);
    ESP_LOGI(TAG, "[系统] 等待手指放上指纹模块，或等待手机下发开门指令");
    return ESP_OK;
}
