// main/companion_portal.h —— AP 配网门户。
//
// 设备无 Wi-Fi 凭证(或 STA 连续失败回落)时开启自身热点:
//   - AP:SSID "FoloToy-Companion-<MAC 后 4 位 hex>",开放网络,信道 1,最多 4 连接
//   - 通配 DNS:任意域名解析到 192.168.4.1(captive portal 捕获)
//   - HTTP(esp_http_server):
//       GET  /                 内嵌单页(中文、移动端友好)
//       GET  /api/info         设备信息 JSON(昵称/MAC/固件/当前服务器与令牌)
//       GET  /api/scan         Wi-Fi 扫描 JSON(信号强度降序,10s 缓存)
//       POST /api/config       校验 → 写 NVS → 应答 → 约 1s 后重启进 STA
//       其他/探针路径           302 重定向到 /(captive portal)
//   配网模式不启动音频/WebSocket 管线。
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "companion_provision.h"
#include "esp_err.h"

// 启动门户。cfg 提供 /api/info 与表单默认值(当前服务器/令牌/昵称)。
// ap_ssid_out 回填实际热点名(供设备屏幕显示),可 NULL。
// 前置:companion_net_init() 已成功(Wi-Fi 驱动就绪)。
esp_err_t companion_portal_start(const companion_config_t *cfg, char *ap_ssid_out,
                                 size_t ap_ssid_cap);

// 停止 HTTP/DNS(Wi-Fi 模式由 companion_net 的 STA 路径接管)。
void companion_portal_stop(void);

bool companion_portal_active(void);
