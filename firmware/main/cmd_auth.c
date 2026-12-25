#include "cmd_auth.h"
#include "app_config.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "mbedtls/md.h"
#include <stdio.h>
#include <string.h>

static const char *TAG = "cmd_auth";

#define AUTH_NVS_NS        "door_auth"
#define AUTH_NVS_KEY       "nonce_ring"
#define NONCE_RING_LEN     8
#define NONCE_HEX_LEN      16
#define SIG_HEX_LEN        64
#define CMD_MAX_LEN        24
#define AUTH_MSG_MAX_LEN   480
#define NONCE_RING_MAGIC   0x444F5232u /* "DOR2" */

typedef struct {
    uint32_t magic;
    uint8_t  count;
    uint8_t  next;
    char     nonces[NONCE_RING_LEN][NONCE_HEX_LEN + 1];
} nonce_ring_t;

static uint8_t      s_device_key[32];
static bool         s_inited = false;
static nonce_ring_t s_ring;

static void ring_reset(void)
{
    memset(&s_ring, 0, sizeof(s_ring));
    s_ring.magic = NONCE_RING_MAGIC;
}

static void ring_load(void)
{
    ring_reset();
    nvs_handle_t nvs;
    if (nvs_open(AUTH_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) {
        return;
    }
    nonce_ring_t tmp;
    size_t len = sizeof(tmp);
    if (nvs_get_blob(nvs, AUTH_NVS_KEY, &tmp, &len) == ESP_OK &&
        len == sizeof(tmp) && tmp.magic == NONCE_RING_MAGIC &&
        tmp.count <= NONCE_RING_LEN && tmp.next < NONCE_RING_LEN) {
        s_ring = tmp;
    }
    nvs_close(nvs);
}

static void ring_save(void)
{
    nvs_handle_t nvs;
    esp_err_t ret = nvs_open(AUTH_NVS_NS, NVS_READWRITE, &nvs);
    if (ret == ESP_OK) {
        ret = nvs_set_blob(nvs, AUTH_NVS_KEY, &s_ring, sizeof(s_ring));
        if (ret == ESP_OK) {
            ret = nvs_commit(nvs);
        }
        nvs_close(nvs);
    }
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "persist nonce ring failed: %s", esp_err_to_name(ret));
    }
}

/* nonce 是否已出现过；不存在则写入环形表并持久化（重启后仍能防重放） */
static bool ring_seen(const char *nonce)
{
    for (uint8_t i = 0; i < s_ring.count; i++) {
        if (strcmp(s_ring.nonces[i], nonce) == 0) {
            return true;
        }
    }
    strlcpy(s_ring.nonces[s_ring.next], nonce, NONCE_HEX_LEN + 1);
    s_ring.next = (uint8_t)((s_ring.next + 1) % NONCE_RING_LEN);
    if (s_ring.count < NONCE_RING_LEN) {
        s_ring.count++;
    }
    s_ring.magic = NONCE_RING_MAGIC;
    ring_save();
    return false;
}

static bool is_hex_str(const char *s, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        bool ok = (c >= '0' && c <= '9') ||
                  (c >= 'a' && c <= 'f') ||
                  (c >= 'A' && c <= 'F');
        if (!ok) {
            return false;
        }
    }
    return true;
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool constant_time_equal(const uint8_t *a, const uint8_t *b, size_t len)
{
    volatile uint8_t diff = 0;
    for (size_t i = 0; i < len; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0;
}

static bool is_valid_cmd(const char *cmd, size_t len)
{
    if (len == 0 || len > CMD_MAX_LEN) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        char c = cmd[i];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
        if (!ok) {
            return false;
        }
    }
    return true;
}

void cmd_auth_init(void)
{
    if (s_inited) {
        return;
    }
    /* 设备级密钥 = HMAC(master_key, bemfa_client_id)
       App 端用同样算法派生，master_key 只存在于固件 Secrets 与 App 构建产物中。 */
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!md ||
        mbedtls_md_hmac(md,
                        (const unsigned char *)APP_CMD_MASTER_KEY,
                        strlen(APP_CMD_MASTER_KEY),
                        (const unsigned char *)APP_BEMFA_CLIENT_ID,
                        strlen(APP_BEMFA_CLIENT_ID),
                        s_device_key) != 0) {
        ESP_LOGE(TAG, "derive device key failed, signed commands will be rejected");
        memset(s_device_key, 0, sizeof(s_device_key));
    }
    ring_load();
    s_inited = true;
    ESP_LOGI(TAG, "command auth ready (nonce history=%u)", (unsigned)s_ring.count);
}

bool cmd_auth_verify_v2(const char *msg, int msg_len,
                        char *out_cmd, size_t cmd_cap,
                        char *out_data, size_t data_cap)
{
    if (!s_inited || !msg || msg_len <= 0 || msg_len > AUTH_MSG_MAX_LEN ||
        !out_cmd || cmd_cap == 0 || !out_data || data_cap == 0) {
        return false;
    }
    if (msg_len < 4 || memcmp(msg, "V2:", 3) != 0) {
        return false;
    }

    /* 逐段切分：cmd : ts : nonce : sig : data（data 可含 ':'） */
    const char *p   = msg + 3;
    const char *end = msg + msg_len;
    const char *c1  = memchr(p, ':', (size_t)(end - p));
    if (!c1) return false;
    const char *c2 = memchr(c1 + 1, ':', (size_t)(end - c1 - 1));
    if (!c2) return false;
    const char *c3 = memchr(c2 + 1, ':', (size_t)(end - c2 - 1));
    if (!c3) return false;
    const char *c4 = memchr(c3 + 1, ':', (size_t)(end - c3 - 1));
    if (!c4) return false;

    const char *cmd   = p;
    size_t cmd_len    = (size_t)(c1 - p);
    const char *ts    = c1 + 1;
    size_t ts_len     = (size_t)(c2 - ts);
    const char *nonce = c2 + 1;
    size_t nonce_len  = (size_t)(c3 - nonce);
    const char *sig   = c3 + 1;
    size_t sig_len    = (size_t)(c4 - sig);
    const char *data  = c4 + 1;
    size_t data_len   = (size_t)(end - data);

    if (!is_valid_cmd(cmd, cmd_len) ||
        ts_len == 0 || ts_len > 14 ||
        nonce_len != NONCE_HEX_LEN || !is_hex_str(nonce, nonce_len) ||
        sig_len != SIG_HEX_LEN || !is_hex_str(sig, sig_len) ||
        data_len >= data_cap) {
        ESP_LOGW(TAG, "malformed signed command (len=%d)", msg_len);
        return false;
    }
    for (size_t i = 0; i < ts_len; i++) {
        if (ts[i] < '0' || ts[i] > '9') {
            ESP_LOGW(TAG, "malformed signed command timestamp");
            return false;
        }
    }

    /* HMAC-SHA256("V2|" + cmd + "|" + ts + "|" + nonce + "|" + data) */
    uint8_t digest[32];
    mbedtls_md_context_t md_ctx;
    mbedtls_md_init(&md_ctx);
    bool ok = false;
    if (mbedtls_md_setup(&md_ctx,
                         mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1) == 0 &&
        mbedtls_md_hmac_starts(&md_ctx, s_device_key, sizeof(s_device_key)) == 0 &&
        mbedtls_md_hmac_update(&md_ctx, (const unsigned char *)"V2|", 3) == 0 &&
        mbedtls_md_hmac_update(&md_ctx, (const unsigned char *)cmd, cmd_len) == 0 &&
        mbedtls_md_hmac_update(&md_ctx, (const unsigned char *)"|", 1) == 0 &&
        mbedtls_md_hmac_update(&md_ctx, (const unsigned char *)ts, ts_len) == 0 &&
        mbedtls_md_hmac_update(&md_ctx, (const unsigned char *)"|", 1) == 0 &&
        mbedtls_md_hmac_update(&md_ctx, (const unsigned char *)nonce, nonce_len) == 0 &&
        mbedtls_md_hmac_update(&md_ctx, (const unsigned char *)"|", 1) == 0 &&
        mbedtls_md_hmac_update(&md_ctx, (const unsigned char *)data, data_len) == 0 &&
        mbedtls_md_hmac_finish(&md_ctx, digest) == 0) {
        ok = true;
    }
    mbedtls_md_free(&md_ctx);
    if (!ok) {
        ESP_LOGE(TAG, "HMAC calculation failed");
        return false;
    }

    uint8_t sig_bytes[32];
    for (size_t i = 0; i < sizeof(sig_bytes); i++) {
        int hi = hex_val(sig[i * 2]);
        int lo = hex_val(sig[i * 2 + 1]);
        sig_bytes[i] = (uint8_t)((hi << 4) | lo);
    }
    if (!constant_time_equal(digest, sig_bytes, sizeof(digest))) {
        ESP_LOGW(TAG, "signature mismatch for cmd=%.*s", (int)cmd_len, cmd);
        return false;
    }

    char nonce_buf[NONCE_HEX_LEN + 1];
    memcpy(nonce_buf, nonce, NONCE_HEX_LEN);
    nonce_buf[NONCE_HEX_LEN] = '\0';
    if (ring_seen(nonce_buf)) {
        ESP_LOGW(TAG, "replayed nonce rejected for cmd=%.*s", (int)cmd_len, cmd);
        return false;
    }

    memcpy(out_cmd, cmd, cmd_len);
    out_cmd[cmd_len] = '\0';
    memcpy(out_data, data, data_len);
    out_data[data_len] = '\0';
    return true;
}
