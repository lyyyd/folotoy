// main/companion_provision.h —— AP 配网门户的纯逻辑(不依赖 ESP-IDF,宿主可测)。
//
// 内容:配置字段与 NVS 键映射、配置校验规则、扫描结果排序与 JSON 构建。
// ESP 相关的 NVS 读写见 companion_config.c;AP/HTTP/DNS 见 companion_portal.c。
//
// 校验规则(任务书 §2):
//   - wifi_ssid:1..32 字节(802.11 上限)
//   - wifi_psk:0(开放网络)或 8..63 字节(WPA2 口令长度)
//   - server_url:必须 ws:// 或 wss:// 开头且后面非空
//   - device_token:0..64 字节(可空,空则用 Kconfig 兜底)
//   - device_name:0..32 字节(可空)
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// NVS 命名空间(companion_config.c 使用)。
#define COMPANION_NVS_NAMESPACE "companion"

#define COMPANION_SSID_MAX  32
#define COMPANION_PSK_MAX   63
#define COMPANION_URL_MAX   127
#define COMPANION_TOKEN_MAX 64
#define COMPANION_NAME_MAX  32

// NVS 字段(nvs 命名空间 "companion";键名即 NVS 键)。
typedef enum {
    COMPANION_FIELD_WIFI_SSID = 0,
    COMPANION_FIELD_WIFI_PSK,
    COMPANION_FIELD_SERVER_URL,
    COMPANION_FIELD_DEVICE_TOKEN,
    COMPANION_FIELD_DEVICE_NAME,
    COMPANION_FIELD_COUNT,
} companion_field_t;

typedef struct {
    const char *nvs_key;  // NVS 键名
    size_t max_len;       // 值最大字节数(不含 NUL)
} companion_field_meta_t;

// 字段元数据(纯数据表)。f 越界返回 NULL。
const companion_field_meta_t *companion_provision_field_meta(companion_field_t f);

typedef struct {
    char wifi_ssid[COMPANION_SSID_MAX + 1];
    char wifi_psk[COMPANION_PSK_MAX + 1];
    char server_url[COMPANION_URL_MAX + 1];
    char device_token[COMPANION_TOKEN_MAX + 1];
    char device_name[COMPANION_NAME_MAX + 1];
} companion_config_t;

// 字段级读写(纯):set 超长拒绝(返回 false,不改动原值)。
const char *companion_config_get(const companion_config_t *cfg, companion_field_t f);
bool companion_config_set(companion_config_t *cfg, companion_field_t f, const char *value);

// 校验整个配置。通过返回 true;失败返回 false 并把中文原因写入 err(err 可 NULL)。
bool companion_config_validate(const companion_config_t *cfg, char *err, size_t err_cap);

// ---- 扫描结果 ----

typedef struct {
    char ssid[COMPANION_SSID_MAX + 1];
    int8_t rssi;   // dBm
    uint8_t auth;  // 1=有密码 0=开放
} companion_ap_t;

// rssi 降序就地排序(插入排序,配网列表规模小)。
void companion_provision_sort_aps(companion_ap_t *aps, size_t count);

// 扫描结果 JSON:{"aps":[{"ssid":"..","rssi":-50,"auth":1},...]}
// ssid 内的引号/反斜杠/控制字符正确转义,UTF-8 透传。
// 返回写入长度(不含 NUL);缓冲不足返回 -1(输出仍保证 NUL 结尾)。
int companion_provision_scan_json(char *buf, size_t cap, const companion_ap_t *aps,
                                  size_t count);

// JSON 字符串内容转义(与 companion_proto 写器同规则:引号/反斜杠/控制字符转义,
// UTF-8 多字节透传)。返回写入长度;缓冲不足返回 -1(输出保证 NUL 结尾)。
int companion_provision_json_escape(char *buf, size_t cap, const char *s);
