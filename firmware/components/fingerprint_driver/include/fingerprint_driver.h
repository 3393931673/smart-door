/* =====================================================================
 * 【所在层】驱动层（components/fingerprint_driver）
 * 【职责】ZW101 指纹模块的 UART 协议收发：握手、校验密码、查数量、
 *         采集比对（1:N）、录入、清空。
 * 【被谁调用】main/app_servo.c（初始化、扫描任务、录入/清空/查询）。
 * 【调用了谁】esp_driver_uart、esp_timer、FreeRTOS 互斥信号量。
 * 【关键函数】fingerprint_driver_init/ handshake / verify_password /
 *             get_template_count / capture_and_search / enroll / clear_all。
 * 【新手注意】
 *   1. ZW101 只支持 3.3V，接 5V 会烧模块；必须与 ESP32 共地；
 *   2. ESP32-C3 只能用 UART1（UART0 是下载/日志口）；
 *   3. TX/RX 必须交叉连接，接反会一直超时；
 *   4. 同一时刻只能有一个任务访问模块，驱动内部已用互斥量串行化。
 * ===================================================================== */
#pragma once
/**
 * ZW101 半导体指纹模块驱动（UART TTL，EF-01 兼容协议）。
 *
 * 模块出厂默认：57600 8N1，地址 0xFFFFFFFF，密码 0x00000000，容量 50 枚。
 *
 * ZW101 与 AS608 的差异（本驱动已按 ZW101 处理）：
 *   - 有独立握手指令 0x35（AS608 没有）
 *   - 上电初始化成功后会主动发 1 字节 0x55
 *   - 搜索统一用 0x04，页数传 0xFFFF 表示搜索全部
 *   - Store(0x06) 参数必须是「缓冲区号 + 页号(2字节)」
 *
 * 本驱动只做「协议收发 + 常用动作」：
 *   - 握手、校验密码
 *   - 读取指纹库模板数量
 *   - 采集并搜索（1:N 比对）
 *   - 录入一枚指纹（多次采集、合并后存储）
 *   - 清空指纹库
 */
#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 模组系统参数表（PS_ReadSysPara 0x0F 返回的前 16 字节） */
typedef struct {
    uint16_t enroll_times;    /* 注册次数，小面积默认 5 次 */
    uint16_t template_size;   /* 单个模板大小（字节） */
    uint16_t capacity;        /* 指纹库容量（枚） */
    uint16_t score_level;     /* 分数等级 1~5，默认 2 */
} fingerprint_sys_params_t;

/**
 * @brief 初始化指纹模块 UART
 * @param uart_num  UART 编号（ESP32-C3 只能用 UART_NUM_1，UART0 是控制台）
 * @param tx_gpio   ESP32 TX 引脚（接模块 RX）
 * @param rx_gpio   ESP32 RX 引脚（接模块 TX）
 * @param baud_rate 波特率（ZW101 默认 57600）
 */
esp_err_t fingerprint_driver_init(int uart_num, int tx_gpio, int rx_gpio,
                                  uint32_t baud_rate);

/** 释放 UART 资源 */
esp_err_t fingerprint_driver_deinit(void);

/** ZW101 握手指令 0x35；返回 ESP_OK 表示模块在线 */
esp_err_t fingerprint_driver_handshake(void);

/** 校验模块密码（出厂默认 0x00000000） */
esp_err_t fingerprint_driver_verify_password(uint32_t password);

/**
 * @brief 读取模组系统参数表（注册次数、模板大小、库容量、分数等级）
 *        同时更新驱动内部使用的容量和注册次数。
 */
esp_err_t fingerprint_driver_read_sys_params(fingerprint_sys_params_t *params);

/** 指纹库容量（枚）；未读取参数表时默认 50 */
uint16_t fingerprint_driver_capacity(void);

/** 模组建议的注册次数；未读取参数表时默认 5 */
uint16_t fingerprint_driver_enroll_times(void);

/**
 * @brief 初始化 LED：读取 LED 类型、切换手动模式、待机灭灯。
 *        失败不影响指纹功能，只是不控制灯光。
 */
esp_err_t fingerprint_driver_led_init(void);

/**
 * @brief 显示一次结果：成功绿灯 1 秒，失败黄灯 1 秒，然后灭灯。
 *        用于注册等由上层发起、驱动内部不方便直接收尾的流程。
 */
void fingerprint_driver_led_feedback(bool success);

/** 立即灭灯（进入设置/暂停扫描时调用，避免绿灯一直亮着） */
void fingerprint_driver_led_off(void);

/** 读取指纹库中已录入的模板数量 */
esp_err_t fingerprint_driver_get_template_count(uint16_t *count);

/**
 * @brief 等待手指并做 1:N 搜索
 * @param page_id    匹配成功时返回模板编号
 * @param score      匹配成功时返回匹配分数
 * @param timeout_ms 等待手指的最长时间
 * @return ESP_OK 匹配成功；ESP_ERR_NOT_FOUND 已采集但不匹配；
 *         ESP_ERR_TIMEOUT 超时未检测到手指；其它为通信/模块错误
 */
esp_err_t fingerprint_driver_capture_and_search(uint16_t *page_id,
                                                uint16_t *score,
                                                int timeout_ms);

/**
 * @brief 查找第一个空闲的指纹模板编号
 *        逐页用 LoadChar(0x07) 探测：该页已有模板返回 0x00，空页返回其它确认码。
 *        用于避免“已录入数量”与“实际空位”不一致导致的编号冲突。
 * @param max_pages 最多探测的页数（传容量，如 50）
 * @param page      找到时返回空闲页号
 * @return ESP_OK 找到空位；ESP_ERR_NO_MEM 库已满；其它为通信错误
 */
esp_err_t fingerprint_driver_find_free_page(uint16_t max_pages, uint16_t *page);

/**
 * @brief 查询某个模板编号是否已有指纹
 * @param page      模板编号
 * @param occupied  输出：true 表示该编号已存放指纹
 * @return ESP_OK 查询成功；其它为通信错误
 */
esp_err_t fingerprint_driver_is_page_occupied(uint16_t page, bool *occupied);

/**
 * @brief 删除指定编号的指纹模板
 * @return ESP_OK 删除成功；其它为通信/模块错误
 */
esp_err_t fingerprint_driver_delete_page(uint16_t page);

/**
 * @brief 录入一枚指纹到指定模板编号（多次采集，录得更全面）
 *        流程：放手指 -> 移开 -> 再放（重复 samples 次），每次采图后与已有特征合并，
 *              最后存入指定编号。
 * @param page_id  目标模板编号
 * @param samples  采集次数（建议 4 次，范围 2~6）
 * @param timeout_ms 每一步等待手指的最长时间
 * @return ESP_OK 成功；ESP_ERR_TIMEOUT 超时未检测到手指
 */
esp_err_t fingerprint_driver_enroll(uint16_t page_id, int samples, int timeout_ms);

/** 清空整个指纹库 */
esp_err_t fingerprint_driver_clear_all(void);

#ifdef __cplusplus
}
#endif
