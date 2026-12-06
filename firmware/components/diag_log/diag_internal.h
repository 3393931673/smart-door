#pragma once
#include "diag_log.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 复制最近日志（从新到旧），返回总条数。 */
size_t diag_log_snapshot(diag_rec_t *out, size_t max);

/* 取开机记录（复位原因）。 */
bool diag_log_get_boot(diag_rec_t *out);

/* 由 diag_log.c 调用：把 E 级日志通知上传任务。 */
void diag_upload_notify(const diag_rec_t *rec);

#ifdef __cplusplus
}
#endif
