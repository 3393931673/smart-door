/* =====================================================================
 * 【所在层】服务层（components/diag_log）
 * 【职责】日志环形缓冲、RTC 掉电前记录、NVS webhook、esp_log 兜底钩子。
 * 【被谁调用】main/main.c、main/app_servo.c、ota_service.c。
 * 【调用了谁】NVS、esp_log、esp_timer、esp_rom_crc。
 * 【新手注意】
 *   1. 本文件不联网；上报在 diag_upload.c；
 *   2. esp_log 钩子拿不到 file:line，关键错误请用 DIAG_E；
 *   3. webhook 明文只存 NVS，不打印。
 * ===================================================================== */
#include "diag_log.h"
#include "diag_internal.h"

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#ifndef __FILE_NAME__
#define __FILE_NAME__ __FILE__
#endif

#ifndef APP_DIAG_WEBHOOK_PREFIX
#define APP_DIAG_WEBHOOK_PREFIX "https://open.feishu.cn/open-apis/bot/v2/hook/"
#endif
#ifndef APP_DIAG_WEBHOOK_PREFIX_LARK
#define APP_DIAG_WEBHOOK_PREFIX_LARK "https://open.larksuite.com/open-apis/bot/v2/hook/"
#endif

#define DIAG_RAM_MAX       32
#define DIAG_RTC_MAX       12
#define DIAG_PAGE_SIZE     4
#define DIAG_NVS_NS        "door_diag"
#define DIAG_RTC_MAGIC     0x44474131u
#define DIAG_WEBHOOK_MAX   200

static diag_rec_t s_ring[DIAG_RAM_MAX];
static uint16_t   s_head  = 0;
static uint16_t   s_count = 0;
static uint32_t   s_seq   = 0;
static uint16_t   s_boot  = 0;
static char       s_reset_str[32] = "UNKNOWN";
static char       s_webhook[DIAG_WEBHOOK_MAX + 1];
static bool       s_inited = false;
static bool       s_has_boot = false;
static diag_rec_t s_boot_rec;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t s_orig_vprintf = NULL;
static bool s_in_hook = false;

typedef struct {
    uint32_t   magic;
    uint16_t   count;
    uint16_t   head;
    diag_rec_t recs[DIAG_RTC_MAX];
    uint32_t   crc;
} diag_rtc_t;

RTC_NOINIT_ATTR static diag_rtc_t s_rtc;

static uint32_t rtc_crc(void)
{
    return esp_rom_crc32_le(0, (const uint8_t *)&s_rtc,
                        (uint32_t)offsetof(diag_rtc_t, crc));
}

static const char *reset_reason_name(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON:   return "POWERON";
    case ESP_RST_EXT:       return "EXT";
    case ESP_RST_SW:        return "SW";
    case ESP_RST_PANIC:     return "PANIC";
    case ESP_RST_INT_WDT:   return "INT_WDT";
    case ESP_RST_TASK_WDT:  return "TASK_WDT";
    case ESP_RST_WDT:       return "WDT";
    case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
    case ESP_RST_BROWNOUT:  return "BROWNOUT";
#ifdef ESP_RST_SDIO
    case ESP_RST_SDIO:      return "SDIO";
#endif
    default:                return "UNKNOWN";
    }
}

static bool reset_is_abnormal(esp_reset_reason_t r)
{
    return r == ESP_RST_PANIC || r == ESP_RST_INT_WDT ||
           r == ESP_RST_TASK_WDT || r == ESP_RST_WDT ||
           r == ESP_RST_BROWNOUT;
}

static const char *module_name(uint8_t m)
{
    switch (m) {
    case DIAG_MOD_WIFI:  return "WIFI";
    case DIAG_MOD_MQTT:  return "MQTT";
    case DIAG_MOD_OTA:   return "OTA";
    case DIAG_MOD_FP:    return "FP";
    case DIAG_MOD_SERVO: return "SERVO";
    case DIAG_MOD_CFG:   return "CFG";
    default:             return "SYS";
    }
}

static void json_escape(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) return;
    size_t o = 0;
    if (!src) src = "";
    for (; *src && o + 1 < cap; src++) {
        unsigned char c = (unsigned char)*src;
        if (c == '"' || c == '\\') {
            if (o + 2 >= cap) break;
            dst[o++] = '\\';
            dst[o++] = (char)c;
        } else if (c == '\n') {
            if (o + 2 >= cap) break;
            dst[o++] = '\\';
            dst[o++] = 'n';
        } else if (c == '\r') {
            if (o + 2 >= cap) break;
            dst[o++] = '\\';
            dst[o++] = 'r';
        } else if (c == '\t') {
            if (o + 2 >= cap) break;
            dst[o++] = '\\';
            dst[o++] = 't';
        } else if (c < 0x20) {
            if (o + 1 >= cap) break;
            dst[o++] = '?';
        } else {
            dst[o++] = (char)c;
        }
    }
    dst[o] = '\0';
}

static void diag_log_push(diag_rec_t *rec, bool explicit_rec)
{
    if (!rec) return;

    portENTER_CRITICAL(&s_lock);

    /* esp_log 兜底记录：如果 2 秒内已有同级别、同内容的显式记录，跳过，
       避免 DIAG_E 和它旁边的 ESP_LOGE 产生两条重复日志。 */
    if (!explicit_rec) {
        for (int k = 0; k < 8 && k < s_count; k++) {
            int idx = (int)s_head - 1 - k;
            if (idx < 0) idx += DIAG_RAM_MAX;
            diag_rec_t *e = &s_ring[idx];
            if (e->explicit_rec && e->level == rec->level &&
                strncmp(e->msg, rec->msg, sizeof(rec->msg)) == 0 &&
                (uint32_t)(rec->uptime_ms - e->uptime_ms) < 2000u) {
                portEXIT_CRITICAL(&s_lock);
                return;
            }
        }
    }

    rec->seq = ++s_seq;
    rec->boot = s_boot;
    rec->explicit_rec = explicit_rec ? 1 : 0;
    s_ring[s_head] = *rec;
    s_head = (uint16_t)((s_head + 1) % DIAG_RAM_MAX);
    if (s_count < DIAG_RAM_MAX) s_count++;

    if (rec->level == DIAG_LV_E || rec->level == DIAG_LV_W) {
        s_rtc.recs[s_rtc.head] = *rec;
        s_rtc.head = (uint16_t)((s_rtc.head + 1) % DIAG_RTC_MAX);
        if (s_rtc.count < DIAG_RTC_MAX) s_rtc.count++;
        s_rtc.crc = rtc_crc();
    }

    portEXIT_CRITICAL(&s_lock);

    if (rec->level == DIAG_LV_E) {
        diag_upload_notify(rec);
    }
}

static void diag_log_push_text(diag_level_t lv, const char *tag, const char *msg)
{
    diag_rec_t rec = { 0 };
    rec.level = (uint8_t)lv;
    rec.module = DIAG_MOD_SYS;
    rec.code = 0;
    if (tag) strncpy(rec.file, tag, sizeof(rec.file) - 1);
    rec.line = 0;
    if (msg) strncpy(rec.msg, msg, sizeof(rec.msg) - 1);
    rec.uptime_ms = (uint32_t)(esp_timer_get_time() / 1000);
    diag_log_push(&rec, false);
}

/* esp_log 兜底：保留原串口输出，同时把 E/W 收进环形缓冲。
   IDF 5.x 的钩子拿不到 file/line，所以这里 file 填 tag、line=0。 */
static int diag_vprintf(const char *fmt, va_list ap)
{
    if (s_in_hook) {
        return s_orig_vprintf ? s_orig_vprintf(fmt, ap) : vprintf(fmt, ap);
    }
    s_in_hook = true;

    char buf[192];
    va_list cp;
    va_copy(cp, ap);
    int n = vsnprintf(buf, sizeof(buf), fmt, cp);
    va_end(cp);

    if (n > 0 && (buf[0] == 'E' || buf[0] == 'W')) {
        char *tag = strstr(buf, ") ");
        tag = tag ? tag + 2 : buf;
        char *colon = strchr(tag, ':');
        char tagbuf[20] = "log";
        char msgbuf[100] = "";
        if (colon) {
            size_t tl = (size_t)(colon - tag);
            if (tl >= sizeof(tagbuf)) tl = sizeof(tagbuf) - 1;
            memcpy(tagbuf, tag, tl);
            tagbuf[tl] = '\0';
            const char *m = colon + 1;
            while (*m == ' ') m++;
            strncpy(msgbuf, m, sizeof(msgbuf) - 1);
            size_t ml = strlen(msgbuf);
            while (ml > 0 && (msgbuf[ml - 1] == '\n' || msgbuf[ml - 1] == '\r')) {
                msgbuf[--ml] = '\0';
            }
        } else {
            strncpy(msgbuf, tag, sizeof(msgbuf) - 1);
        }
        diag_log_push_text((buf[0] == 'E') ? DIAG_LV_E : DIAG_LV_W, tagbuf, msgbuf);
    }

    s_in_hook = false;
    return s_orig_vprintf ? s_orig_vprintf(fmt, ap) : vprintf(fmt, ap);
}

static void diag_load_nvs(void)
{
    nvs_handle_t nvs;
    if (nvs_open(DIAG_NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) {
        return;
    }

    uint32_t boot = 0;
    if (nvs_get_u32(nvs, "bootcnt", &boot) != ESP_OK) boot = 0;
    boot++;
    (void)nvs_set_u32(nvs, "bootcnt", boot);

    size_t len = sizeof(s_webhook);
    if (nvs_get_str(nvs, "webhook", s_webhook, &len) != ESP_OK) {
        s_webhook[0] = '\0';
    }
    (void)nvs_commit(nvs);
    nvs_close(nvs);

    s_boot = (uint16_t)boot;

    /* NVS 里如果残留非法 URL，直接清掉，避免后面请求乱发。 */
    if (s_webhook[0] &&
        strncmp(s_webhook, APP_DIAG_WEBHOOK_PREFIX,
                strlen(APP_DIAG_WEBHOOK_PREFIX)) != 0 &&
        strncmp(s_webhook, APP_DIAG_WEBHOOK_PREFIX_LARK,
                strlen(APP_DIAG_WEBHOOK_PREFIX_LARK)) != 0) {
        s_webhook[0] = '\0';
    }
}

static void diag_rtc_init(void)
{
    if (s_rtc.magic != DIAG_RTC_MAGIC || s_rtc.crc != rtc_crc()) {
        memset(&s_rtc, 0, sizeof(s_rtc));
        s_rtc.magic = DIAG_RTC_MAGIC;
        s_rtc.crc = rtc_crc();
    }
}

/* 把上一次运行（含崩溃重启前）留在 RTC 里的 E/W 记录导入 RAM 环，
   否则重启后 LOG_DUMP 只能看到本次 boot 的新日志，看不到出错原因。
   按从旧到新的顺序导入，并保留原来的 boot/uptime/seq 字段。 */
static void diag_rtc_import(void)
{
    uint16_t n = s_rtc.count;
    if (n == 0) return;
    if (n > DIAG_RTC_MAX) n = DIAG_RTC_MAX;
    uint16_t start = (uint16_t)((s_rtc.head + DIAG_RTC_MAX - n) % DIAG_RTC_MAX);

    portENTER_CRITICAL(&s_lock);
    for (uint16_t i = 0; i < n; i++) {
        diag_rec_t *src = &s_rtc.recs[(start + i) % DIAG_RTC_MAX];
        s_ring[s_head] = *src;
        s_head = (uint16_t)((s_head + 1) % DIAG_RAM_MAX);
        if (s_count < DIAG_RAM_MAX) s_count++;
        if (src->seq > s_seq) s_seq = src->seq;
    }
    portEXIT_CRITICAL(&s_lock);
}

esp_err_t diag_log_init(void)
{
    if (s_inited) return ESP_OK;

    diag_load_nvs();
    diag_rtc_init();
    diag_rtc_import();

    esp_reset_reason_t rr = esp_reset_reason();
    strncpy(s_reset_str, reset_reason_name(rr), sizeof(s_reset_str) - 1);
    s_reset_str[sizeof(s_reset_str) - 1] = '\0';

    bool abnormal = reset_is_abnormal(rr);
    diag_log_event(abnormal ? DIAG_LV_E : DIAG_LV_I, DIAG_MOD_SYS,
                   (int32_t)rr, __FILE_NAME__, __LINE__,
                   "BOOT reset=%s boot=%u", s_reset_str, (unsigned)s_boot);

    portENTER_CRITICAL(&s_lock);
    if (s_count > 0) {
        int idx = (int)s_head - 1;
        if (idx < 0) idx += DIAG_RAM_MAX;
        s_boot_rec = s_ring[idx];
        s_has_boot = true;
    }
    portEXIT_CRITICAL(&s_lock);

    s_orig_vprintf = esp_log_set_vprintf(diag_vprintf);
    s_inited = true;
    return ESP_OK;
}

void diag_log_event(diag_level_t lv, diag_module_t mod, int32_t code,
                    const char *file, int line, const char *fmt, ...)
{
    diag_rec_t rec = { 0 };
    rec.level = (uint8_t)lv;
    rec.module = (uint8_t)mod;
    rec.code = code;

    const char *base = file;
    if (file) {
        const char *slash = strrchr(file, '/');
        if (slash) base = slash + 1;
        const char *bslash = strrchr(base, '\\');
        if (bslash) base = bslash + 1;
    }
    if (base) {
        strncpy(rec.file, base, sizeof(rec.file) - 1);
    }
    rec.line = (uint16_t)(line < 0 ? 0 : line);

    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(rec.msg, sizeof(rec.msg), fmt, ap);
        va_end(ap);
    }

    rec.uptime_ms = (uint32_t)(esp_timer_get_time() / 1000);
    diag_log_push(&rec, true);
}

size_t diag_log_snapshot(diag_rec_t *out, size_t max)
{
    if (!out || max == 0) return 0;
    portENTER_CRITICAL(&s_lock);
    size_t n = (s_count < max) ? s_count : max;
    for (size_t i = 0; i < n; i++) {
        int idx = (int)s_head - 1 - (int)i;
        if (idx < 0) idx += DIAG_RAM_MAX;
        out[i] = s_ring[idx];
    }
    size_t total = s_count;
    portEXIT_CRITICAL(&s_lock);
    return total;
}

bool diag_log_get_boot(diag_rec_t *out)
{
    if (!out || !s_has_boot) return false;
    portENTER_CRITICAL(&s_lock);
    *out = s_boot_rec;
    portEXIT_CRITICAL(&s_lock);
    return true;
}

esp_err_t diag_dump_page(uint16_t page, const char *req, char *out, size_t cap)
{
    if (!out || cap < 64) return ESP_ERR_INVALID_ARG;

    /* 有人来拉日志，说明用户正在诊断：开启 10 分钟实时日志窗口，
       期间新产生的日志会推到 servo004；退出诊断或超时后自动停止。 */
    diag_session_open(600);

    diag_rec_t recs[DIAG_RAM_MAX];
    size_t total = diag_log_snapshot(recs, DIAG_RAM_MAX);
    size_t pages = (total + DIAG_PAGE_SIZE - 1) / DIAG_PAGE_SIZE;
    size_t start = (size_t)page * DIAG_PAGE_SIZE;

    char reqbuf[48];
    json_escape(reqbuf, sizeof(reqbuf), req ? req : "");

    int n = snprintf(out, cap,
                     "{\"cmd\":\"LOG\",\"v\":1,\"req\":\"%s\",\"p\":%u,"
                     "\"tp\":%u,\"b\":%u,\"d\":[",
                     reqbuf, (unsigned)page, (unsigned)pages, (unsigned)s_boot);
    if (n < 0 || (size_t)n >= cap) return ESP_ERR_INVALID_SIZE;

    bool first = true;
    for (size_t i = 0; i < DIAG_PAGE_SIZE && start + i < total; i++) {
        const diag_rec_t *r = &recs[start + i];
        char filebuf[48];
        char msgbuf[100];
        json_escape(filebuf, sizeof(filebuf), r->file);
        json_escape(msgbuf, sizeof(msgbuf), r->msg);
        int k = snprintf(out + n, cap - (size_t)n,
                         "%s{\"i\":%lu,\"t\":%lu,\"l\":\"%c\",\"m\":\"%s\","
                         "\"f\":\"%s\",\"ln\":%u,\"c\":%ld,\"r\":\"%s\"}",
                         first ? "" : ",",
                         (unsigned long)r->seq,
                         (unsigned long)r->uptime_ms,
                         r->level == DIAG_LV_E ? 'E' :
                         (r->level == DIAG_LV_W ? 'W' : 'I'),
                         module_name(r->module), filebuf,
                         (unsigned)r->line, (long)r->code, msgbuf);
        if (k < 0 || (size_t)(n + k) >= cap) return ESP_ERR_INVALID_SIZE;
        n += k;
        first = false;
    }

    int k = snprintf(out + n, cap - (size_t)n, "]}");
    if (k < 0 || (size_t)(n + k) >= cap) return ESP_ERR_INVALID_SIZE;
    return ESP_OK;
}

static bool webhook_url_valid(const char *url)
{
    if (!url || !url[0]) return false;
    size_t len = strlen(url);
    if (len > DIAG_WEBHOOK_MAX) return false;
    if (strchr(url, ' ') || strchr(url, '\n') || strchr(url, '\r')) return false;
    if (strncmp(url, APP_DIAG_WEBHOOK_PREFIX, strlen(APP_DIAG_WEBHOOK_PREFIX)) == 0) {
        return true;
    }
    if (strncmp(url, APP_DIAG_WEBHOOK_PREFIX_LARK,
                strlen(APP_DIAG_WEBHOOK_PREFIX_LARK)) == 0) {
        return true;
    }
    return false;
}

esp_err_t diag_set_webhook(const char *url)
{
    if (!url) return ESP_ERR_INVALID_ARG;

    nvs_handle_t nvs;
    esp_err_t ret = nvs_open(DIAG_NVS_NS, NVS_READWRITE, &nvs);
    if (ret != ESP_OK) return ret;

    if (url[0] == '\0') {
        ret = nvs_erase_key(nvs, "webhook");
        if (ret == ESP_ERR_NVS_NOT_FOUND) ret = ESP_OK;
        if (ret == ESP_OK) ret = nvs_commit(nvs);
        nvs_close(nvs);
        if (ret == ESP_OK) s_webhook[0] = '\0';
        return ret;
    }

    if (!webhook_url_valid(url)) {
        nvs_close(nvs);
        return ESP_ERR_INVALID_ARG;
    }

    ret = nvs_set_str(nvs, "webhook", url);
    if (ret == ESP_OK) ret = nvs_commit(nvs);
    nvs_close(nvs);
    if (ret == ESP_OK) {
        strncpy(s_webhook, url, sizeof(s_webhook) - 1);
        s_webhook[sizeof(s_webhook) - 1] = '\0';
    }
    return ret;
}

bool diag_webhook_configured(void)
{
    return s_webhook[0] != '\0';
}

bool diag_get_webhook(char *out, size_t cap)
{
    if (!out || cap == 0 || s_webhook[0] == '\0') return false;
    strncpy(out, s_webhook, cap - 1);
    out[cap - 1] = '\0';
    return true;
}

const char *diag_reset_reason_str(void)
{
    return s_reset_str;
}

uint32_t diag_uptime_s(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000000);
}
