// main/companion_config.c —— 见头文件注释。
#include "companion_config.h"

#include <string.h>

#include "esp_log.h"
#include "nvs_flash.h"
#include "nvs.h"

static const char *TAG = "companion_config";

// Kconfig 兜底默认值(编译期注入;SSID/密码留空 = 无出厂凭证,走门户)。
static const char *kconfig_default(companion_field_t f)
{
    switch (f) {
    case COMPANION_FIELD_WIFI_SSID:    return CONFIG_COMPANION_WIFI_SSID;
    case COMPANION_FIELD_WIFI_PSK:     return CONFIG_COMPANION_WIFI_PASSWORD;
    case COMPANION_FIELD_SERVER_URL:   return CONFIG_COMPANION_SERVER_URL;
    case COMPANION_FIELD_DEVICE_TOKEN: return CONFIG_COMPANION_DEVICE_TOKEN;
    default:                           return ""; // device_name 无 Kconfig 兜底
    }
}

esp_err_t companion_config_load(companion_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(COMPANION_NVS_NAMESPACE, NVS_READONLY, &nvs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS 打开失败: %s(用 Kconfig 兜底)", esp_err_to_name(err));
    }

    for (int i = 0; i < COMPANION_FIELD_COUNT; i++) {
        companion_field_t f = (companion_field_t)i;
        const companion_field_meta_t *meta = companion_provision_field_meta(f);
        bool got = false;
        if (err == ESP_OK) {
            size_t len = meta->max_len + 1;
            char tmp[COMPANION_URL_MAX + 1];
            if (nvs_get_str(nvs, meta->nvs_key, tmp, &len) == ESP_OK) {
                // NVS 值可能超过当前上限(固件版本差异):set 会拒绝,留兜底值
                got = companion_config_set(cfg, f, tmp);
                if (!got) {
                    ESP_LOGW(TAG, "NVS 键 %s 值超长,忽略", meta->nvs_key);
                }
            }
        }
        if (!got) {
            companion_config_set(cfg, f, kconfig_default(f));
        }
    }
    if (err == ESP_OK) nvs_close(nvs);

    ESP_LOGI(TAG, "配置加载: ssid=\"%s\" url=\"%s\" token=%s name=\"%s\"",
             cfg->wifi_ssid, cfg->server_url,
             cfg->device_token[0] ? "(已配置)" : "(空)", cfg->device_name);
    return err; // NVS 打开失败时返回错误码,但 cfg 已是可用兜底值
}

esp_err_t companion_config_save(const companion_config_t *cfg)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(COMPANION_NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;

    for (int i = 0; i < COMPANION_FIELD_COUNT && err == ESP_OK; i++) {
        companion_field_t f = (companion_field_t)i;
        const companion_field_meta_t *meta = companion_provision_field_meta(f);
        err = nvs_set_str(nvs, meta->nvs_key, companion_config_get(cfg, f));
    }
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    ESP_LOGI(TAG, "配置已保存: ssid=\"%s\" url=\"%s\"(%s)",
             cfg->wifi_ssid, cfg->server_url, esp_err_to_name(err));
    return err;
}

esp_err_t companion_config_clear(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(COMPANION_NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    for (int i = 0; i < COMPANION_FIELD_COUNT; i++) {
        nvs_erase_key(nvs, companion_provision_field_meta((companion_field_t)i)->nvs_key);
    }
    err = nvs_commit(nvs);
    nvs_close(nvs);
    ESP_LOGI(TAG, "NVS 配置已清除");
    return err;
}
