// main/companion_provision.c —— 见头文件注释。纯逻辑,不依赖 ESP-IDF。
#include "companion_provision.h"

#include <stdio.h>
#include <string.h>

static const companion_field_meta_t FIELD_META[COMPANION_FIELD_COUNT] = {
    [COMPANION_FIELD_WIFI_SSID] = { "wifi_ssid", COMPANION_SSID_MAX },
    [COMPANION_FIELD_WIFI_PSK] = { "wifi_psk", COMPANION_PSK_MAX },
    [COMPANION_FIELD_SERVER_URL] = { "server_url", COMPANION_URL_MAX },
    [COMPANION_FIELD_DEVICE_TOKEN] = { "device_token", COMPANION_TOKEN_MAX },
    [COMPANION_FIELD_DEVICE_NAME] = { "device_name", COMPANION_NAME_MAX },
};

const companion_field_meta_t *companion_provision_field_meta(companion_field_t f)
{
    if (f < 0 || f >= COMPANION_FIELD_COUNT) return NULL;
    return &FIELD_META[f];
}

// 字段 → 结构体成员(与 FIELD_META 同序)。
static char *field_ptr(companion_config_t *cfg, companion_field_t f)
{
    switch (f) {
    case COMPANION_FIELD_WIFI_SSID:    return cfg->wifi_ssid;
    case COMPANION_FIELD_WIFI_PSK:     return cfg->wifi_psk;
    case COMPANION_FIELD_SERVER_URL:   return cfg->server_url;
    case COMPANION_FIELD_DEVICE_TOKEN: return cfg->device_token;
    case COMPANION_FIELD_DEVICE_NAME:  return cfg->device_name;
    default:                           return NULL;
    }
}

const char *companion_config_get(const companion_config_t *cfg, companion_field_t f)
{
    if (!cfg) return NULL;
    return field_ptr((companion_config_t *)cfg, f);
}

bool companion_config_set(companion_config_t *cfg, companion_field_t f, const char *value)
{
    const companion_field_meta_t *meta = companion_provision_field_meta(f);
    char *dst = field_ptr(cfg, f);
    if (!cfg || !meta || !dst || !value) return false;
    if (strlen(value) > meta->max_len) return false;
    strcpy(dst, value);
    return true;
}

// ---------------------------------------------------------------------------
// 校验
// ---------------------------------------------------------------------------

static bool starts_with(const char *s, const char *prefix)
{
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

static bool set_err(char *err, size_t err_cap, const char *msg)
{
    if (err && err_cap > 0) {
        strncpy(err, msg, err_cap - 1);
        err[err_cap - 1] = '\0';
    }
    return false;
}

bool companion_config_validate(const companion_config_t *cfg, char *err, size_t err_cap)
{
    if (!cfg) return set_err(err, err_cap, "内部错误:配置为空");

    size_t ssid_len = strlen(cfg->wifi_ssid);
    if (ssid_len < 1 || ssid_len > COMPANION_SSID_MAX) {
        return set_err(err, err_cap, "Wi-Fi 名称须为 1~32 字节");
    }

    size_t psk_len = strlen(cfg->wifi_psk);
    if (psk_len != 0 && (psk_len < 8 || psk_len > COMPANION_PSK_MAX)) {
        return set_err(err, err_cap, "Wi-Fi 密码须为空(开放网络)或 8~63 字节");
    }

    size_t url_len = strlen(cfg->server_url);
    bool url_ok = (starts_with(cfg->server_url, "ws://") && url_len > 5) ||
                  (starts_with(cfg->server_url, "wss://") && url_len > 6);
    if (!url_ok) {
        return set_err(err, err_cap, "服务器地址须以 ws:// 或 wss:// 开头");
    }

    if (strlen(cfg->device_token) > COMPANION_TOKEN_MAX) {
        return set_err(err, err_cap, "设备令牌过长");
    }
    if (strlen(cfg->device_name) > COMPANION_NAME_MAX) {
        return set_err(err, err_cap, "设备昵称过长");
    }
    return true;
}

// ---------------------------------------------------------------------------
// 扫描结果
// ---------------------------------------------------------------------------

void companion_provision_sort_aps(companion_ap_t *aps, size_t count)
{
    if (!aps) return;
    for (size_t i = 1; i < count; i++) {
        companion_ap_t cur = aps[i];
        size_t j = i;
        while (j > 0 && aps[j - 1].rssi < cur.rssi) {
            aps[j] = aps[j - 1];
            j--;
        }
        aps[j] = cur;
    }
}

// JSON 转义写入(与 companion_proto 的写器同规则:引号/反斜杠/控制字符转义,
// UTF-8 多字节透传)。
int companion_provision_json_escape(char *buf, size_t cap, const char *s)
{
    static const char HEX[] = "0123456789abcdef";
    if (!buf || cap == 0 || !s) return -1;
    char *p = buf;
    size_t n = cap;
    for (const unsigned char *u = (const unsigned char *)s; *u; u++) {
        char tmp[8];
        int tlen;
        if (*u == '"' || *u == '\\') {
            tmp[0] = '\\';
            tmp[1] = (char)*u;
            tlen = 2;
        } else if (*u < 0x20) {
            tmp[0] = '\\';
            tmp[1] = 'u';
            tmp[2] = '0';
            tmp[3] = '0';
            tmp[4] = HEX[*u >> 4];
            tmp[5] = HEX[*u & 0xF];
            tlen = 6;
        } else {
            tmp[0] = (char)*u;
            tlen = 1;
        }
        if (n < (size_t)tlen + 1) return -1; // 留 NUL
        memcpy(p, tmp, (size_t)tlen);
        p += tlen;
        n -= (size_t)tlen;
    }
    *p = '\0';
    return (int)(p - buf);
}

int companion_provision_scan_json(char *buf, size_t cap, const companion_ap_t *aps,
                                  size_t count)
{
    if (!buf || cap == 0 || (!aps && count > 0)) return -1;
    buf[0] = '\0';
    size_t used = 0;

    // 逐段追加,任何一段空间不足即失败(输出保持 NUL 结尾)。
    const char *head = "{\"aps\":[";
    if (cap <= strlen(head)) return -1;
    strcpy(buf, head);
    used = strlen(head);

    for (size_t i = 0; i < count; i++) {
        // 单条最长:{"ssid":"...(最多转义 6 倍)","rssi":-127,"auth":1}, ≈ 32*6+40
        char item[256];
        char esc[COMPANION_SSID_MAX * 6 + 1];
        if (companion_provision_json_escape(esc, sizeof(esc), aps[i].ssid) < 0) return -1;
        int n = snprintf(item, sizeof(item), "%s{\"ssid\":\"%s\",\"rssi\":%d,\"auth\":%d}",
                         i ? "," : "", esc, (int)aps[i].rssi, (int)aps[i].auth);
        if (n < 0 || (size_t)n >= sizeof(item) || used + (size_t)n >= cap) return -1;
        memcpy(buf + used, item, (size_t)n + 1);
        used += (size_t)n;
    }
    if (used + 3 > cap) return -1;
    buf[used++] = ']';
    buf[used++] = '}';
    buf[used] = '\0';
    return (int)used;
}
