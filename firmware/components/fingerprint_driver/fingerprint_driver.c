/* =====================================================================
 * 【所在层】驱动层（components/fingerprint_driver）
 * 【职责】实现 ZW101/EF-01 兼容的 UART 帧协议：组包/解包/校验，
 *         并封装握手、验密、查数量、采集比对、录入、清空等动作。
 * 【被谁调用】main/app_servo.c 的 fp_scan_task（比对）与录入/清空/查询指令。
 * 【调用了谁】driver/uart、esp_timer、FreeRTOS 互斥信号量。
 * 【关键函数/宏】fp_write_packet、fp_read_ack、fp_transact、fp_map_confirm，
 *               FP_HEADER_0/1、FP_PID_COMMAND/ACK、FP_CMD_*、FP_CONFIRM_*。
 * 【新手注意】
 *   1. 帧格式：EF 01 + 4字节地址 + PID + 2字节长度 + 指令 + 参数 + 2字节校验和；
 *   2. 校验和从 PID 一直累加到参数最后一个字节（不含包头/地址/长度）；
 *   3. UART 必须 3.3V TTL，且只能使用 UART1；波特率默认 57600 8N1；
 *   4. 所有事务都用互斥量串行化，避免扫描任务与录入指令抢串口。
 * ===================================================================== */
#include "fingerprint_driver.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <stdbool.h>
#include <string.h>

/* ===== 协议常量（ZW101，EF-01 兼容） ===== */
#define FP_HEADER_0             0xEF
#define FP_HEADER_1             0x01
#define FP_ADDR                 0xFFFFFFFFu
#define FP_PID_COMMAND          0x01
#define FP_PID_ACK              0x07

#define FP_CMD_GET_IMAGE        0x01
#define FP_CMD_IMAGE2TZ         0x02
#define FP_CMD_REG_MODEL        0x05
#define FP_CMD_STORE            0x06
#define FP_CMD_SEARCH           0x04
#define FP_CMD_LOAD_CHAR        0x07
#define FP_CMD_DELETE_CHAR      0x0C
#define FP_CMD_EMPTY            0x0D
#define FP_CMD_VERIFY_PASSWORD  0x13
#define FP_CMD_TEMPLATE_COUNT   0x1D
#define FP_CMD_HANDSHAKE        0x35
#define FP_CMD_READ_SYS_PARA    0x0F   /* 读系统基本参数（16 字节） */
#define FP_CMD_GET_ENROLL_IMAGE 0x29   /* 注册用获取图像（手册 3.3.1.17） */
#define FP_CMD_CONTROL_LED      0x3C   /* 呼吸灯控制（手册 3.5.7） */
#define FP_CMD_SET_LED_MODE     0x60   /* 呼吸灯自动/手动切换（手册 3.5.6） */
#define FP_CMD_READ_ADD_PARA    0x62   /* 读附加参数（LED 类型等） */

/* 0x3C 普通三色灯颜色码：bit0 蓝、bit1 绿、bit2 红 */
#define FP_LED_COLOR_OFF        0x00
#define FP_LED_COLOR_BLUE       0x01
#define FP_LED_COLOR_GREEN      0x02
#define FP_LED_COLOR_RED        0x04
#define FP_LED_COLOR_YELLOW     0x06   /* 红+绿 */

/* 模块确认码（见《指纹模组产品用户手册》3.2 节） */
#define FP_CONFIRM_OK           0x00
#define FP_CONFIRM_PACKET_ERR   0x01
#define FP_CONFIRM_NO_FINGER    0x02
#define FP_CONFIRM_IMAGE_FAIL   0x03
#define FP_CONFIRM_TOO_DRY      0x04
#define FP_CONFIRM_TOO_WET      0x05
#define FP_CONFIRM_TOO_MESSY    0x06
#define FP_CONFIRM_TOO_FEW      0x07
#define FP_CONFIRM_NOT_MATCH    0x08   /* 与指定模板不匹配 */
#define FP_CONFIRM_NO_MATCH     0x09   /* 库中未搜索到 */
#define FP_CONFIRM_MERGE_FAIL   0x0A
#define FP_CONFIRM_PAGE_RANGE   0x0B   /* 指纹库地址越界 */
#define FP_CONFIRM_TEMPLATE_BAD 0x0C   /* 读出模板出错/无效（空页） */
#define FP_CONFIRM_DELETE_FAIL  0x10
#define FP_CONFIRM_CLEAR_FAIL   0x11
#define FP_CONFIRM_PASSWORD     0x13   /* 口令不正确 */
#define FP_CONFIRM_RESIDUAL     0x17   /* 残留指纹或手指一直没有移动 */
#define FP_CONFIRM_FLASH_ERR    0x18
#define FP_CONFIRM_LIB_FULL     0x1F
#define FP_CONFIRM_PASSWORD_ERR 0x21   /* 密码有误 */
#define FP_CONFIRM_TEMPLATE_EMPTY 0x23
#define FP_CONFIRM_LIB_EMPTY    0x24
#define FP_CONFIRM_TIMEOUT      0x26
#define FP_CONFIRM_EXISTS       0x27

#define FP_MAX_PARAM_LEN        16
#define FP_MAX_PAYLOAD          256
#define FP_MAX_SAMPLES          10     /* 小面积模组手册建议注册 5~10 次 */
#define FP_DEFAULT_CAPACITY     50
#define FP_DEFAULT_ENROLL_TIMES 10

static const char *TAG = "fp_drv";
static uart_port_t s_uart_num;
static SemaphoreHandle_t s_mutex = NULL;
static bool s_inited = false;
static uint16_t s_capacity = FP_DEFAULT_CAPACITY;
static uint16_t s_enroll_times = FP_DEFAULT_ENROLL_TIMES;

/* LED 状态机：待机灭、检测到手指蓝灯、成功绿灯、失败黄灯 */
typedef enum {
    FP_LED_STATE_OFF = 0,
    FP_LED_STATE_READY,
    FP_LED_STATE_OK,
    FP_LED_STATE_FAIL,
} fp_led_state_t;

static bool s_led_supported = false;
static uint16_t s_led_type = 0;
static int s_led_state = -1;
static uint8_t s_led_fail_count = 0;

/* ------------------------------------------------------------------ */
/* 底层收发                                                            */
/* ------------------------------------------------------------------ */

/* 在 deadline 之前读满 len 字节 */
static bool fp_read_exact(uint8_t *dst, size_t len, int64_t deadline_us)
{
    size_t got = 0;
    while (got < len) {
        /* 计算距离超时还剩多少微秒，<=0 立即失败 */
        int64_t remain_us = deadline_us - esp_timer_get_time();
        if (remain_us <= 0) {
            return false;
        }
        /* 单次最多读到剩余长度，超时按剩余时间换算成 tick */
        int r = uart_read_bytes(s_uart_num, dst + got, (uint32_t)(len - got),
                                pdMS_TO_TICKS(remain_us / 1000 + 1));
        if (r <= 0) {
            return false;
        }
        got += (size_t)r;
    }
    return true;
}

/* 组包并发送一条命令 */
static esp_err_t fp_write_packet(uint8_t cmd, const uint8_t *params,
                                 uint16_t param_len)
{
    if (param_len > FP_MAX_PARAM_LEN) {
        /* 参数过长直接拒绝，防止写越界 */
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t buf[12 + FP_MAX_PARAM_LEN];
    uint16_t body_len = param_len + 3; /* 指令 + 参数 + 校验和 */

    /* 1. 包头固定 EF 01 */
    buf[0] = FP_HEADER_0;
    buf[1] = FP_HEADER_1;
    /* 2. 4 字节模块地址（0xFFFFFFFF 表示广播） */
    buf[2] = (uint8_t)(FP_ADDR >> 24);
    buf[3] = (uint8_t)(FP_ADDR >> 16);
    buf[4] = (uint8_t)(FP_ADDR >> 8);
    buf[5] = (uint8_t)(FP_ADDR);
    /* 3. 包标识 0x01 = 命令包；再填 2 字节长度（大端） */
    buf[6] = FP_PID_COMMAND;
    buf[7] = (uint8_t)(body_len >> 8);
    buf[8] = (uint8_t)(body_len);
    buf[9] = cmd;

    /* 4. 计算校验和：PID + 长度高/低 + 指令 + 所有参数 */
    uint16_t sum = FP_PID_COMMAND + buf[7] + buf[8] + cmd;
    for (uint16_t i = 0; i < param_len; i++) {
        buf[10 + i] = params[i];
        sum += params[i];
    }
    /* 5. 校验和也是大端 2 字节 */
    buf[10 + param_len] = (uint8_t)(sum >> 8);
    buf[11 + param_len] = (uint8_t)(sum);

    /* 6. 一次性发出整帧 */
    int total = 12 + param_len;
    int written = uart_write_bytes(s_uart_num, buf, total);
    if (written != total) {
        ESP_LOGE(TAG, "uart write failed: %d/%d", written, total);
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* 读取一帧应答；data 返回确认码之后的有效数据 */
static esp_err_t fp_read_ack(uint8_t *confirm, uint8_t *data, uint16_t data_cap,
                             uint16_t *data_len, int timeout_ms)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    uint8_t hdr[9];
    size_t idx = 0;

    /* 逐字节找包头，容忍上电/干扰产生的杂字节 */
    while (idx < sizeof(hdr)) {
        int64_t remain_us = deadline - esp_timer_get_time();
        if (remain_us <= 0) {
            return ESP_ERR_TIMEOUT;
        }
        uint8_t b = 0;
        int r = uart_read_bytes(s_uart_num, &b, 1,
                                pdMS_TO_TICKS(remain_us / 1000 + 1));
        if (r <= 0) {
            return ESP_ERR_TIMEOUT;
        }
        if (idx == 0 && b != FP_HEADER_0) {
            continue;
        }
        if (idx == 1 && b != FP_HEADER_1) {
            if (b == FP_HEADER_0) {
                hdr[0] = b;
                idx = 1;
            } else {
                idx = 0;
            }
            continue;
        }
        hdr[idx++] = b;
    }

    if (hdr[6] != FP_PID_ACK) {
        /* 期望收到 0x07 确认包，否则说明帧错位 */
        ESP_LOGE(TAG, "unexpected pid 0x%02X", hdr[6]);
        return ESP_ERR_INVALID_RESPONSE;
    }

    /* 解析长度字段（大端），长度包含确认码 + 数据 + 校验和 */
    uint16_t len = ((uint16_t)hdr[7] << 8) | hdr[8];
    if (len < 3 || len > FP_MAX_PAYLOAD) {
        ESP_LOGE(TAG, "invalid packet length %u", (unsigned)len);
        return ESP_ERR_INVALID_SIZE;
    }

    /* 按长度读满剩余负载 */
    uint8_t payload[FP_MAX_PAYLOAD];
    if (!fp_read_exact(payload, len, deadline)) {
        return ESP_ERR_TIMEOUT;
    }

    /* 校验和从 PID + 长度 + 负载（除最后 2 字节校验和）累加 */
    uint16_t sum = (uint16_t)hdr[6] + hdr[7] + hdr[8];
    for (uint16_t i = 0; i + 2 < len; i++) {
        sum += payload[i];
    }
    uint16_t recv = ((uint16_t)payload[len - 2] << 8) | payload[len - 1];
    if (sum != recv) {
        ESP_LOGE(TAG, "checksum mismatch: calc=0x%04X recv=0x%04X",
                 (unsigned)sum, (unsigned)recv);
        return ESP_ERR_INVALID_CRC;
    }

    /* payload[0] 是确认码，其余为有效数据（去掉末尾校验和） */
    *confirm = payload[0];
    uint16_t n = (uint16_t)(len - 3);
    if (n > data_cap) {
        n = data_cap;
    }
    if (data && n > 0) {
        memcpy(data, &payload[1], n);
    }
    if (data_len) {
        *data_len = n;
    }
    return ESP_OK;
}

/* 串行化一次完整事务：清空接收 -> 发送 -> 读应答 */
static esp_err_t fp_transact(uint8_t cmd, const uint8_t *params,
                             uint16_t param_len, uint8_t *confirm,
                             uint8_t *data, uint16_t data_cap,
                             uint16_t *data_len, int timeout_ms)
{
    if (!s_inited || !s_mutex) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(s_mutex, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    /* 先清空接收缓冲区，丢掉上一次残留/上电杂字节，避免应答错位 */
    uart_flush_input(s_uart_num);
    esp_err_t ret = fp_write_packet(cmd, params, param_len);
    if (ret == ESP_OK) {
        ret = fp_read_ack(confirm, data, data_cap, data_len, timeout_ms);
    }

    /* 无论成功失败都要释放互斥量，否则会死锁 */
    xSemaphoreGive(s_mutex);
    return ret;
}

/* 模块确认码 -> esp_err_t（把协议码翻译成统一错误码，方便上层判断） */
static esp_err_t fp_map_confirm(uint8_t confirm)
{
    switch (confirm) {
    case FP_CONFIRM_OK:          return ESP_OK;
    case FP_CONFIRM_PACKET_ERR:  return ESP_ERR_INVALID_RESPONSE;
    case FP_CONFIRM_NO_FINGER:   return ESP_ERR_NOT_FOUND;
    case FP_CONFIRM_NOT_MATCH:   return ESP_ERR_NOT_FOUND;
    case FP_CONFIRM_NO_MATCH:    return ESP_ERR_NOT_FOUND;
    case FP_CONFIRM_RESIDUAL:    return ESP_ERR_NOT_FOUND;
    case FP_CONFIRM_PAGE_RANGE:  return ESP_ERR_INVALID_ARG;
    case FP_CONFIRM_PASSWORD:
    case FP_CONFIRM_PASSWORD_ERR: return ESP_ERR_INVALID_ARG;
    case FP_CONFIRM_LIB_FULL:    return ESP_ERR_NO_MEM;
    case FP_CONFIRM_LIB_EMPTY:   return ESP_ERR_NOT_FOUND;
    case FP_CONFIRM_TIMEOUT:     return ESP_ERR_TIMEOUT;
    default:                     return ESP_FAIL;
    }
}

/*
 * 确认码 -> 中文说明。
 * 只用于串口日志，让调试时能直接看懂模块返回了什么，不参与任何逻辑判断。
 */
static const char *fp_confirm_str(uint8_t confirm)
{
    switch (confirm) {
    case 0x00: return "成功";
    case 0x01: return "收包错误";
    case 0x02: return "传感器上没有手指";
    case 0x03: return "录入指纹图像失败";
    case 0x04: return "图像太干、太淡";
    case 0x05: return "图像太湿、太糊";
    case 0x06: return "图像太乱";
    case 0x07: return "特征点太少";
    case 0x08: return "指纹不匹配";
    case 0x09: return "库中未搜索到";
    case 0x0A: return "特征合并失败";
    case 0x0B: return "指纹库地址越界";
    case 0x0C: return "读出模板出错或无效";
    case 0x10: return "删除模板失败";
    case 0x11: return "清空指纹库失败";
    case 0x13: return "口令不正确";
    case 0x17: return "残留指纹或手指未移动";
    case 0x18: return "Flash 读写错误";
    case 0x1F: return "指纹库已满";
    case 0x21: return "密码有误";
    case 0x23: return "指纹模板为空";
    case 0x24: return "指纹库为空";
    case 0x26: return "超时";
    case 0x27: return "指纹已存在";
    default:   return "未知错误";
    }
}

/* ------------------------------------------------------------------ */
/* LED 控制（手册 3.5.6 / 3.5.7）                                       */
/* ------------------------------------------------------------------ */

static esp_err_t fp_led_write(uint8_t func, uint8_t color)
{
    /* 普通三色灯：功能码、起始颜色、结束颜色、循环次数 */
    uint8_t params[4] = { func, color, color, 0x00 };
    uint8_t confirm = 0xFF;

    esp_err_t ret = fp_transact(FP_CMD_CONTROL_LED, params, sizeof(params),
                                &confirm, NULL, 0, NULL, 500);
    if (ret != ESP_OK) {
        return ret;
    }
    if (confirm != FP_CONFIRM_OK) {
        return fp_map_confirm(confirm);
    }
    return ESP_OK;
}

static void fp_led_apply(fp_led_state_t state)
{
    if (!s_led_supported || state == s_led_state) {
        return;
    }

    /* 0x03 常开，0x04 常闭 */
    uint8_t func = 0x03;
    uint8_t color = FP_LED_COLOR_OFF;
    switch (state) {
    case FP_LED_STATE_READY: color = FP_LED_COLOR_BLUE;   break;
    case FP_LED_STATE_OK:    color = FP_LED_COLOR_GREEN;  break;
    case FP_LED_STATE_FAIL:  color = FP_LED_COLOR_YELLOW; break;
    default:                 func = 0x04;                 break;
    }

    esp_err_t ret = fp_led_write(func, color);
    if (ret != ESP_OK) {
        if (++s_led_fail_count >= 3) {
            s_led_supported = false;
            ESP_LOGW(TAG, "[指纹] LED 连续控制失败，停止灯光控制（%s）",
                     esp_err_to_name(ret));
        }
        return;
    }
    s_led_fail_count = 0;
    s_led_state = state;
}

esp_err_t fingerprint_driver_led_init(void)
{
    s_led_supported = false;
    s_led_state = -1;
    s_led_fail_count = 0;

    uint8_t data[8] = { 0 };
    uint16_t len = 0;
    uint8_t confirm = 0xFF;
    esp_err_t ret = fp_transact(FP_CMD_READ_ADD_PARA, NULL, 0, &confirm,
                                data, sizeof(data), &len, 1000);
    if (ret != ESP_OK || confirm != FP_CONFIRM_OK || len < 8) {
        ESP_LOGW(TAG, "[指纹] 读取 LED 类型失败（ret=%s, confirm=0x%02X），不做灯光控制",
                 esp_err_to_name(ret), confirm);
        return ESP_FAIL;
    }

    /* 0x62 返回：图像高(2)、图像宽(2)、LED 类型(2)、模板数(2) */
    s_led_type = ((uint16_t)data[4] << 8) | data[5];
    if (s_led_type == 0) {
        ESP_LOGI(TAG, "[指纹] 模组无 LED，跳过灯光控制");
        return ESP_ERR_NOT_SUPPORTED;
    }

    /* 手册 3.5.6：功能码 0x00 切手动模式；首次切换后需断电重启一次才永久生效 */
    uint8_t mode = 0x00;
    ret = fp_transact(FP_CMD_SET_LED_MODE, &mode, 1, &confirm,
                      NULL, 0, NULL, 500);
    if (ret != ESP_OK || confirm != FP_CONFIRM_OK) {
        ESP_LOGW(TAG, "[指纹] 切换手动灯光模式失败（ret=%s, confirm=0x%02X），仍尝试直接控制",
                 esp_err_to_name(ret), confirm);
    }

    s_led_supported = true;
    fp_led_apply(FP_LED_STATE_OFF);
    ESP_LOGI(TAG, "[指纹] LED 类型=%u，已切手动模式；首次刷机后请整机断电再上电一次",
             (unsigned)s_led_type);
    return ESP_OK;
}

void fingerprint_driver_led_feedback(bool success)
{
    if (!s_led_supported) {
        return;
    }
    fp_led_apply(success ? FP_LED_STATE_OK : FP_LED_STATE_FAIL);
    vTaskDelay(pdMS_TO_TICKS(1000));
    fp_led_apply(FP_LED_STATE_OFF);
}

void fingerprint_driver_led_off(void)
{
    fp_led_apply(FP_LED_STATE_OFF);
}

/* ------------------------------------------------------------------ */
/* 公共 API                                                            */
/* ------------------------------------------------------------------ */

esp_err_t fingerprint_driver_init(int uart_num, int tx_gpio, int rx_gpio,
                                  uint32_t baud_rate)
{
    if (s_inited) {
        return ESP_OK;
    }
    if (uart_num != UART_NUM_1) {
        /* ESP32-C3 的 UART0 被日志/下载占用，只能用 UART1 */
        ESP_LOGE(TAG, "ESP32-C3 only UART1 is available, got UART%d", uart_num);
        return ESP_ERR_INVALID_ARG;
    }
    if (tx_gpio < 0 || tx_gpio > 21 || (tx_gpio >= 11 && tx_gpio <= 17) ||
        rx_gpio < 0 || rx_gpio > 21 || (rx_gpio >= 11 && rx_gpio <= 17) ||
        tx_gpio == rx_gpio) {
        /* 引脚非法：越界、占用 Flash，或 TX/RX 填成同一个 */
        ESP_LOGE(TAG, "invalid uart pins TX=%d RX=%d", tx_gpio, rx_gpio);
        return ESP_ERR_INVALID_ARG;
    }

    /* 创建互斥量，保证扫描与录入不会同时操作串口 */
    s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) {
        return ESP_ERR_NO_MEM;
    }

    uart_config_t cfg = {
        .baud_rate  = (int)baud_rate,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
    };

    esp_err_t ret = uart_driver_install(uart_num, 1024, 0, 0, NULL, 0);
    if (ret != ESP_OK) {
        /* 安装驱动失败：内存不足或该 UART 已被占用 */
        ESP_LOGE(TAG, "uart_driver_install failed: %s", esp_err_to_name(ret));
        goto fail;
    }
    ret = uart_param_config(uart_num, &cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "uart_param_config failed: %s", esp_err_to_name(ret));
        /* 回滚已安装的驱动 */
        uart_driver_delete(uart_num);
        goto fail;
    }
    ret = uart_set_pin(uart_num, tx_gpio, rx_gpio,
                       UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "uart_set_pin failed: %s", esp_err_to_name(ret));
        /* 回滚已安装的驱动 */
        uart_driver_delete(uart_num);
        goto fail;
    }

    s_uart_num = (uart_port_t)uart_num;
    s_inited = true;

    ESP_LOGI(TAG, "initialized: UART%d TX=GPIO%d RX=GPIO%d baud=%lu",
             uart_num, tx_gpio, rx_gpio, (unsigned long)baud_rate);
    return ESP_OK;

fail:
    /* 任何一步失败都要释放互斥量，避免残留 */
    vSemaphoreDelete(s_mutex);
    s_mutex = NULL;
    return ret;
}

esp_err_t fingerprint_driver_deinit(void)
{
    if (!s_inited) {
        return ESP_OK;
    }
    uart_driver_delete(s_uart_num);
    if (s_mutex) {
        vSemaphoreDelete(s_mutex);
        s_mutex = NULL;
    }
    s_inited = false;
    return ESP_OK;
}

esp_err_t fingerprint_driver_handshake(void)
{
    uint8_t confirm = 0xFF;

    /* 发送握手指令 0x35，超时 1 秒 */
    esp_err_t ret = fp_transact(FP_CMD_HANDSHAKE, NULL, 0, &confirm,
                                NULL, 0, NULL, 1000);
    if (ret != ESP_OK) {
        return ret;
    }
    if (confirm != FP_CONFIRM_OK) {
        return fp_map_confirm(confirm);
    }
    ESP_LOGI(TAG, "handshake ok");
    return ESP_OK;
}

esp_err_t fingerprint_driver_verify_password(uint32_t password)
{
    uint8_t params[4] = {
        /* 4 字节密码按大端拆开 */
        (uint8_t)(password >> 24),
        (uint8_t)(password >> 16),
        (uint8_t)(password >> 8),
        (uint8_t)(password),
    };
    uint8_t confirm = 0xFF;

    esp_err_t ret = fp_transact(FP_CMD_VERIFY_PASSWORD, params, sizeof(params),
                                &confirm, NULL, 0, NULL, 1000);
    if (ret != ESP_OK) {
        return ret;
    }
    if (confirm != FP_CONFIRM_OK) {
        ESP_LOGE(TAG, "password verify failed, confirm=0x%02X", confirm);
        return fp_map_confirm(confirm);
    }
    return ESP_OK;
}

esp_err_t fingerprint_driver_read_sys_params(fingerprint_sys_params_t *params)
{
    uint8_t confirm = 0xFF;
    uint8_t data[16] = { 0 };
    uint16_t data_len = 0;

    esp_err_t ret = fp_transact(FP_CMD_READ_SYS_PARA, NULL, 0, &confirm,
                                data, sizeof(data), &data_len, 1000);
    if (ret != ESP_OK) {
        return ret;
    }
    if (confirm != FP_CONFIRM_OK) {
        ESP_LOGW(TAG, "read sys params failed, confirm=0x%02X（%s）",
                 confirm, fp_confirm_str(confirm));
        return fp_map_confirm(confirm);
    }
    if (data_len < 16) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    /* 手册表 3-34：注册次数、模板大小、库容量、分数等级均为大端 16 位 */
    uint16_t enroll = ((uint16_t)data[0] << 8) | data[1];
    uint16_t temp   = ((uint16_t)data[2] << 8) | data[3];
    uint16_t cap    = ((uint16_t)data[4] << 8) | data[5];
    uint16_t score  = ((uint16_t)data[6] << 8) | data[7];

    /* 注册次数异常时退回小面积模组默认的 5 次 */
    if (enroll == 0 || enroll > FP_MAX_SAMPLES) {
        ESP_LOGW(TAG, "模组注册次数=%u 超出 1~%d，改用默认 %d 次",
                 (unsigned)enroll, FP_MAX_SAMPLES, FP_DEFAULT_ENROLL_TIMES);
        enroll = FP_DEFAULT_ENROLL_TIMES;
    }
    if (cap == 0) {
        cap = FP_DEFAULT_CAPACITY;
    }

    s_enroll_times = enroll;
    s_capacity = cap;

    if (params) {
        params->enroll_times = enroll;
        params->template_size = temp;
        params->capacity = cap;
        params->score_level = score;
    }

    ESP_LOGI(TAG, "[指纹] 参数表：注册次数=%u 模板大小=%u字节 容量=%u枚 分数等级=%u",
             (unsigned)enroll, (unsigned)temp, (unsigned)cap, (unsigned)score);
    return ESP_OK;
}

uint16_t fingerprint_driver_capacity(void)
{
    return s_capacity;
}

uint16_t fingerprint_driver_enroll_times(void)
{
    return s_enroll_times;
}

esp_err_t fingerprint_driver_get_template_count(uint16_t *count)
{
    if (!count) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t confirm = 0xFF;
    uint8_t data[2] = { 0 };
    uint16_t data_len = 0;

    esp_err_t ret = fp_transact(FP_CMD_TEMPLATE_COUNT, NULL, 0,
                                &confirm, data, sizeof(data), &data_len, 1000);
    if (ret != ESP_OK) {
        return ret;
    }
    if (confirm != FP_CONFIRM_OK) {
        return fp_map_confirm(confirm);
    }
    if (data_len < 2) {
        /* 正常应返回 2 字节数量（大端） */
        return ESP_ERR_INVALID_RESPONSE;
    }

    /* 数量为大端 16 位 */
    *count = ((uint16_t)data[0] << 8) | data[1];
    return ESP_OK;
}

esp_err_t fingerprint_driver_find_free_page(uint16_t max_pages, uint16_t *page)
{
    if (!page) {
        return ESP_ERR_INVALID_ARG;
    }

    /* 逐页探测：LoadChar(0x07) 参数 = 缓冲区号(1) + 页号(2字节，大端) */
    for (uint16_t p = 0; p < max_pages; p++) {
        uint8_t params[3] = {
            0x01,                       /* buffer id */
            (uint8_t)(p >> 8),
            (uint8_t)(p),
        };
        uint8_t confirm = 0xFF;
        esp_err_t ret = fp_transact(FP_CMD_LOAD_CHAR, params, sizeof(params),
                                    &confirm, NULL, 0, NULL, 500);
        if (ret != ESP_OK) {
            /* 通信层错误：直接返回，避免把“没探测成功”误判成空闲页 */
            return ret;
        }
        if (confirm == FP_CONFIRM_OK) {
            /* 该页已有模板，继续看下一页 */
            continue;
        }
        if (confirm == 0x0B) {
            /* 页号越界：模块实际容量比 max_pages 小，视为已满 */
            ESP_LOGW(TAG, "[指纹] 探测到编号 %u 越界，判定指纹库已满", (unsigned)p);
            return ESP_ERR_NO_MEM;
        }
        /* 其它确认码（通常 0x0C 表示该页为空）视为空闲页 */
        *page = p;
        ESP_LOGI(TAG, "[指纹] 找到空闲编号=%u（探测确认码=0x%02X）",
                 (unsigned)p, confirm);
        return ESP_OK;
    }

    /* 全部页号都有模板 */
    return ESP_ERR_NO_MEM;
}

esp_err_t fingerprint_driver_is_page_occupied(uint16_t page, bool *occupied)
{
    if (!occupied) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t params[3] = {
        0x01,
        (uint8_t)(page >> 8),
        (uint8_t)(page),
    };
    uint8_t confirm = 0xFF;
    esp_err_t ret = fp_transact(FP_CMD_LOAD_CHAR, params, sizeof(params),
                                &confirm, NULL, 0, NULL, 500);
    if (ret != ESP_OK) {
        return ret;
    }

    /* 0x00 = 成功载入（该页有指纹）；0x0B = 页号越界（视为空） */
    *occupied = (confirm == FP_CONFIRM_OK);
    return ESP_OK;
}

esp_err_t fingerprint_driver_delete_page(uint16_t page)
{
    fp_led_apply(FP_LED_STATE_OFF);
    /* DeleteChar(0x0C) 参数 = 页号(2字节，大端) + 删除个数(2字节，大端)
     * 手册 3.3.1.10：包长度固定 0007H，缺“删除个数”模块会按收包错误处理 */
    uint8_t params[4] = {
        (uint8_t)(page >> 8),
        (uint8_t)(page),
        0x00, 0x01,     /* 只删这一个编号 */
    };
    uint8_t confirm = 0xFF;

    esp_err_t ret = fp_transact(FP_CMD_DELETE_CHAR, params, sizeof(params),
                                &confirm, NULL, 0, NULL, 1000);
    if (ret != ESP_OK) {
        return ret;
    }
    if (confirm != FP_CONFIRM_OK) {
        ESP_LOGW(TAG, "delete page %u failed, confirm=0x%02X（%s）",
                 (unsigned)page, confirm, fp_confirm_str(confirm));
        return fp_map_confirm(confirm);
    }

    ESP_LOGI(TAG, "fingerprint page %u deleted", (unsigned)page);
    return ESP_OK;
}

static esp_err_t fp_capture_and_search_impl(uint16_t *page_id,
                                           uint16_t *score,
                                           int timeout_ms)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    uint8_t confirm = 0xFF;
    esp_err_t ret;

    /* 1. 轮询采集图像：确认码 0x02 表示还没有手指 */
    for (;;) {
        ret = fp_transact(FP_CMD_GET_IMAGE, NULL, 0, &confirm,
                          NULL, 0, NULL, 600);
        if (ret == ESP_OK) {
            if (confirm == FP_CONFIRM_OK) {
                fp_led_apply(FP_LED_STATE_READY);
                ESP_LOGI(TAG, "[指纹] 检测到手指，开始提取特征");
                break;
            }
            if (confirm == FP_CONFIRM_NO_FINGER) {
                if (esp_timer_get_time() >= deadline) {
                    return ESP_ERR_TIMEOUT;
                }
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }
            if (confirm == FP_CONFIRM_RESIDUAL) {
                /* 上次的手指还按着或图像有残留：等它离开后重新采图 */
                if (esp_timer_get_time() >= deadline) {
                    return ESP_ERR_TIMEOUT;
                }
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            ESP_LOGW(TAG, "[指纹] 采图失败，确认码=0x%02X（%s）",
                     confirm, fp_confirm_str(confirm));
            return fp_map_confirm(confirm);
        }
        if (ret != ESP_ERR_TIMEOUT) {
            return ret;
        }
        if (esp_timer_get_time() >= deadline) {
            return ESP_ERR_TIMEOUT;
        }
    }

    /* 2. 图像转特征，放入 buffer 1 */
    uint8_t buf_id = 1;
    ret = fp_transact(FP_CMD_IMAGE2TZ, &buf_id, 1, &confirm,
                      NULL, 0, NULL, 1000);
    if (ret != ESP_OK) {
        return ret;
    }
    if (confirm != FP_CONFIRM_OK) {
        ESP_LOGW(TAG, "[指纹] 提取特征失败，确认码=0x%02X（%s）",
                 confirm, fp_confirm_str(confirm));
        return fp_map_confirm(confirm);
    }

    /* 3. 在指纹库中搜索：buffer 1，起始页 0，页数取模组实际容量 */
    uint8_t params[5] = {
        0x01,                   /* buffer id */
        0x00, 0x00,             /* start page */
        (uint8_t)(s_capacity >> 8), (uint8_t)(s_capacity), /* 搜索整个指纹库 */
    };
    uint8_t data[4] = { 0 };
    uint16_t data_len = 0;

    ret = fp_transact(FP_CMD_SEARCH, params, sizeof(params), &confirm,
                      data, sizeof(data), &data_len, 1000);
    if (ret != ESP_OK) {
        return ret;
    }
    if (confirm == FP_CONFIRM_OK) {
        /* 匹配成功：4 字节数据 = 页号(2) + 匹配分数(2) */
        if (data_len < 4) {
            return ESP_ERR_INVALID_RESPONSE;
        }
        if (page_id) {
            *page_id = ((uint16_t)data[0] << 8) | data[1];
        }
        if (score) {
            *score = ((uint16_t)data[2] << 8) | data[3];
        }
        ESP_LOGI(TAG, "[指纹] 比对成功：编号=%u 分数=%u",
                 (unsigned)(((uint16_t)data[0] << 8) | data[1]),
                 (unsigned)(((uint16_t)data[2] << 8) | data[3]));
        return ESP_OK;
    }
    if (confirm == FP_CONFIRM_NO_MATCH) {
        /* 采集到了图像，但库里没有匹配项 */
        ESP_LOGW(TAG, "[指纹] 比对失败：指纹不在库中");
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGW(TAG, "[指纹] 搜索失败，确认码=0x%02X（%s）",
             confirm, fp_confirm_str(confirm));
    return fp_map_confirm(confirm);
}

esp_err_t fingerprint_driver_capture_and_search(uint16_t *page_id,
                                                uint16_t *score,
                                                int timeout_ms)
{
    /* 待机灭灯；检测到手指后 impl 里点亮蓝灯 */
    fp_led_apply(FP_LED_STATE_OFF);

    esp_err_t ret = fp_capture_and_search_impl(page_id, score, timeout_ms);
    if (ret == ESP_OK) {
        /* 不阻塞：扫描任务成功后还会停 1 秒，下一轮扫描开始时会灭灯 */
        fp_led_apply(FP_LED_STATE_OK);
    } else if (ret != ESP_ERR_TIMEOUT) {
        fingerprint_driver_led_feedback(false);  /* 黄灯 1 秒后灭 */
    }
    /* 超时表示没有手指，保持灭灯 */
    return ret;
}

/* 等待手指放到传感器上；image_cmd 用 0x29（注册）或 0x01（验证） */
static esp_err_t fp_wait_for_image(int timeout_ms, uint8_t image_cmd)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;

    for (;;) {
        uint8_t confirm = 0xFF;
        /* 单次取图超时 600ms，外层用 deadline 控制总时长 */
        esp_err_t ret = fp_transact(image_cmd, NULL, 0, &confirm,
                                    NULL, 0, NULL, 600);
        if (ret != ESP_OK) {
            if (ret != ESP_ERR_TIMEOUT) {
                return ret;
            }
            if (esp_timer_get_time() >= deadline) {
                return ESP_ERR_TIMEOUT;
            }
            continue;
        }
        if (confirm == FP_CONFIRM_OK) {
            /* 成功采集到图像 */
            return ESP_OK;
        }
        if (confirm == FP_CONFIRM_NO_FINGER) {
            /* 还没有手指：等 50ms 再试，直到超时 */
            if (esp_timer_get_time() >= deadline) {
                return ESP_ERR_TIMEOUT;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        if (confirm == FP_CONFIRM_RESIDUAL) {
            /* 残留指纹/手指未移动：等手指离开后再重新采图 */
            if (esp_timer_get_time() >= deadline) {
                return ESP_ERR_TIMEOUT;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        ESP_LOGW(TAG, "get image failed, confirm=0x%02X", confirm);
        return fp_map_confirm(confirm);
    }
}

/* 等待手指离开传感器（注册流程专用，使用 0x29 注册取图） */
static esp_err_t fp_wait_for_finger_removed(int timeout_ms)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;

    for (;;) {
        uint8_t confirm = 0xFF;
        esp_err_t ret = fp_transact(FP_CMD_GET_ENROLL_IMAGE, NULL, 0, &confirm,
                                    NULL, 0, NULL, 600);
        if (ret != ESP_OK) {
            return ret;
        }
        if (confirm == FP_CONFIRM_NO_FINGER) {
            /* 检测不到手指，说明已经移开 */
            return ESP_OK;
        }
        if (confirm == FP_CONFIRM_RESIDUAL) {
            /* 0x17 说明手指还在传感器上（没移动），继续等它离开 */
            if (esp_timer_get_time() >= deadline) {
                return ESP_ERR_TIMEOUT;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (confirm != FP_CONFIRM_OK) {
            return fp_map_confirm(confirm);
        }
        /* 仍检测到手指：等下再试，直到超时 */
        if (esp_timer_get_time() >= deadline) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

esp_err_t fingerprint_driver_enroll(uint16_t page_id, int samples, int timeout_ms)
{
    uint8_t confirm = 0xFF;
    uint8_t buf_id;
    esp_err_t ret;
    int merged = 0;   /* 已成功合并的次数 */

    fp_led_apply(FP_LED_STATE_OFF);   /* 进入录入先灭灯 */

    /* 采集次数限制在 2~FP_MAX_SAMPLES，太少没有意义，太多容易失败 */
    if (samples < 2) samples = 2;
    if (samples > FP_MAX_SAMPLES) samples = FP_MAX_SAMPLES;

    ESP_LOGI(TAG, "[指纹] 开始录入编号 %u，共采集 %d 次（每次放同一根手指）",
             (unsigned)page_id, samples);

    for (int i = 0; i < samples; i++) {
        /* 1. 等待并采集这一张图像 */
        if (i == 0) {
            ESP_LOGI(TAG, "enroll page %u: place finger (%d/%d)",
                     (unsigned)page_id, i + 1, samples);
        } else {
            ESP_LOGI(TAG, "place the same finger again (%d/%d)", i + 1, samples);
        }
        ret = fp_wait_for_image(timeout_ms, FP_CMD_GET_ENROLL_IMAGE);
        if (ret != ESP_OK) {
            /* 已经有合并结果时，第 3 次起采图失败可以接受，用已有模板继续 */
            if (merged >= 1) {
                ESP_LOGW(TAG, "第 %d 次采图失败(%s)，使用已合并的模板继续",
                         i + 1, esp_err_to_name(ret));
                break;
            }
            ESP_LOGE(TAG, "第 %d 次采图失败: %s", i + 1, esp_err_to_name(ret));
            return ret;
        }
        fp_led_apply(FP_LED_STATE_READY);   /* 手指已放上，蓝灯 */

        /* 2. 图像转特征：第一次放 buffer1，之后都放 buffer2 */
        buf_id = (i == 0) ? 1 : 2;
        ret = fp_transact(FP_CMD_IMAGE2TZ, &buf_id, 1, &confirm,
                          NULL, 0, NULL, 1000);
        if (ret != ESP_OK) {
            if (merged >= 1) {
                ESP_LOGW(TAG, "第 %d 次提取特征通信失败，使用已合并模板继续", i + 1);
                break;
            }
            return ret;
        }
        if (confirm != FP_CONFIRM_OK) {
            if (merged >= 1) {
                ESP_LOGW(TAG, "第 %d 次特征质量差(0x%02X)，使用已合并模板继续",
                         i + 1, confirm);
                break;
            }
            ESP_LOGW(TAG, "第 %d 次提取特征失败，确认码=0x%02X（%s）",
                     i + 1, confirm, fp_confirm_str(confirm));
            return fp_map_confirm(confirm);
        }

        /* 3. 与之前已合并的特征再合并（第 1 次不需要） */
        if (i > 0) {
            ret = fp_transact(FP_CMD_REG_MODEL, NULL, 0, &confirm,
                              NULL, 0, NULL, 2000);
            if (ret != ESP_OK) {
                if (merged >= 1) break;
                return ret;
            }
            if (confirm != FP_CONFIRM_OK) {
                ESP_LOGW(TAG, "第 %d 次特征合并失败，确认码=0x%02X（%s）",
                         i + 1, confirm, fp_confirm_str(confirm));
                if (merged >= 1) break;   /* 用之前的合并结果 */
                return fp_map_confirm(confirm);
            }
            merged++;
        }

        /* 4. 还没采完就提示移开手指 */
        if (i + 1 < samples) {
            ESP_LOGI(TAG, "remove finger");
            ret = fp_wait_for_finger_removed(5000);
            if (ret != ESP_OK) {
                ESP_LOGW(TAG, "等待手指移开失败: %s", esp_err_to_name(ret));
                if (merged >= 1) break;
                return ret;
            }
            fp_led_apply(FP_LED_STATE_OFF);   /* 手指移开，灭灯等下一次 */
        }
    }

    /* 至少成功合并一次才能存储（samples=2 时 merged=1） */
    if (merged < 1) {
        ESP_LOGE(TAG, "特征合并次数不足，录入失败");
        return ESP_FAIL;
    }

    /* 存入指定编号：缓冲区号(1) + 页号(2字节，大端) */
    uint8_t params[3] = {
        0x01,                       /* buffer id */
        (uint8_t)(page_id >> 8),
        (uint8_t)(page_id),
    };
    ret = fp_transact(FP_CMD_STORE, params, sizeof(params), &confirm,
                      NULL, 0, NULL, 2000);
    if (ret != ESP_OK) {
        return ret;
    }
    if (confirm != FP_CONFIRM_OK) {
        ESP_LOGW(TAG, "store failed, confirm=0x%02X（%s）",
                 confirm, fp_confirm_str(confirm));
        return fp_map_confirm(confirm);
    }

    ESP_LOGI(TAG, "[指纹] 录入成功，编号=%u，共采集 %d 次、合并 %d 次",
             (unsigned)page_id, samples, merged);
    return ESP_OK;
}

esp_err_t fingerprint_driver_clear_all(void)
{
    fp_led_apply(FP_LED_STATE_OFF);
    uint8_t confirm = 0xFF;

    /* 清空指令耗时稍长（模块内部擦除），超时给 3 秒 */
    esp_err_t ret = fp_transact(FP_CMD_EMPTY, NULL, 0, &confirm,
                                NULL, 0, NULL, 3000);
    if (ret != ESP_OK) {
        return ret;
    }
    if (confirm != FP_CONFIRM_OK) {
        ESP_LOGW(TAG, "clear library failed, confirm=0x%02X", confirm);
        return fp_map_confirm(confirm);
    }

    ESP_LOGI(TAG, "fingerprint library cleared");
    return ESP_OK;
}
