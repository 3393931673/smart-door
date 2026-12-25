/* =====================================================================
 * 【所在层】应用层（main）
 * 【职责】校验 App 下发的 V2 签名指令（HMAC-SHA256 + 随机 nonce 防重放）。
 *         V2 报文格式：V2:<cmd>:<ts>:<nonce>:<sig>:<data>
 *         签名原文  ：V2|<cmd>|<ts>|<nonce>|<data>
 *         签名密钥  ：HMAC-SHA256(key = APP_CMD_MASTER_KEY, msg = APP_BEMFA_CLIENT_ID)
 *         未签名报文（旧的明文指令）不再允许开门。
 * 【被谁调用】main/app_servo.c 的 on_bemfa_message。
 * 【调用了谁】mbedtls(md)、NVS。
 * ===================================================================== */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 初始化：派生设备签名密钥，并从 NVS 恢复已用 nonce 环形表 */
void cmd_auth_init(void);

/**
 * @brief 校验一条 V2 签名指令
 * @param msg       收到的原始报文（不要求以 '\0' 结尾）
 * @param msg_len   报文长度
 * @param out_cmd   校验通过后输出指令名（如 OPEN / AUTH / FP_ENROLL）
 * @param cmd_cap   out_cmd 容量，至少 32
 * @param out_data  校验通过后输出 data 段（可为空串，可含 ':'）
 * @param data_cap  out_data 容量，建议 320
 * @return true 校验通过且 nonce 未被使用过；false 一律丢弃
 */
bool cmd_auth_verify_v2(const char *msg, int msg_len,
                        char *out_cmd, size_t cmd_cap,
                        char *out_data, size_t data_cap);

#ifdef __cplusplus
}
#endif
