// main/companion_config.h —— 运行配置的读取/保存(NVS 持久化 + Kconfig 兜底)。
//
// 读取优先级(任务书 §6):NVS > Kconfig 默认 > 空(空 SSID → 进配网门户)。
// NVS 命名空间与键名见 companion_provision.h 的字段元数据表。
// 本模块为 ESP 侧薄封装;校验规则在 companion_provision.c(纯逻辑,宿主可测)。
#pragma once

#include "companion_provision.h"
#include "esp_err.h"

// 读 NVS 并按字段套 Kconfig 兜底。cfg 输出始终有效(失败字段为空串)。
// NVS 未初始化/读取失败时退化为纯 Kconfig 默认值并返回对应错误码。
esp_err_t companion_config_load(companion_config_t *cfg);

// 全量写入 NVS(调用前应先 companion_config_validate)。
esp_err_t companion_config_save(const companion_config_t *cfg);

// 清除 NVS 中的 Wi-Fi 凭证与全部配置(重新配网入口用)。
esp_err_t companion_config_clear(void);
