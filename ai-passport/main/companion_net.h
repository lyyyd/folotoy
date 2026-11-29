// main/companion_net.h —— Wi-Fi 驱动 + STA 连接 + WebSocket 收发 glue。
//
// 职责:
//   - 一次性初始化 nvs/netif/event loop/Wi-Fi 驱动(不含模式与连接)。
//   - connect_sta():STA 模式连接指定 SSID,拿到 IP 后建立 WebSocket。
//     凭证与服务器地址来自 companion_config(NVS > Kconfig),不再直读 Kconfig。
//   - 断线自动重连:指数退避 1s→2s→…→上限 30s;连续失败计数供回落配网门户。
//   - Wi-Fi 模式安全切换(stop→set_mode→start)供配网门户(APSTA)复用驱动。
//   - 事件回调只入队/拷贝,不阻塞:文本帧拷入固定槽队列交给主循环,
//     二进制音频帧直接推入 companion_audio 的下行环形缓冲。
//
// 线程约束:
//   - send_text 由主循环调用;send_audio 由上行任务调用;两者可并发
//     (esp_websocket_client 发送路径内部有锁,超时由调用方给出)。
//   - poll() 由主循环周期调用(建议 100~200ms),在 poll 里执行到点重连与
//     WS 客户端销毁重建(destroy 不允许在 WS 事件回调里调用)。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_wifi.h" // wifi_mode_t
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

// 文本帧接收上限(整条 JSON,超限丢弃并记日志)。
#define COMPANION_NET_TEXT_CAP 1024

typedef enum {
    COMPANION_NET_EV_CONNECTED = 0, // WS 连接建立(随后应发 hello)
    COMPANION_NET_EV_DISCONNECTED,  // WS 断开或连接失败
    COMPANION_NET_EV_TEXT,          // 收到一条完整文本帧(text 字段有效)
} companion_net_ev_t;

typedef struct {
    int32_t ev;                          // companion_net_ev_t
    char text[COMPANION_NET_TEXT_CAP];   // ev==COMPANION_NET_EV_TEXT 时有效
} companion_net_msg_t;

// 驱动级初始化(幂等):nvs/netif/event loop/wifi_init + 事件注册。
// 不设置 Wi-Fi 模式、不发起连接。成功后 *out_queue 为事件队列句柄(深度 8)。
esp_err_t companion_net_init(QueueHandle_t *out_queue);

// STA 模式连接(幂等,重复调用安全切换到新凭证):设置凭证 → 切 STA → 连接;
// 拿到 IP 后自动建立 WS(uri=server_url)。开始连接后 s_sta_active=true。
esp_err_t companion_net_connect_sta(const char *ssid, const char *psk, const char *server_url);

// 停止 STA/WS 管线(回落配网门户前调用):销毁 WS 客户端、停自动重连、断开 Wi-Fi。
void companion_net_stop_sta(void);

// STA 连续连接失败次数(拿到 IP 清零);供主循环判定回落门户(如 ≥5)。
uint32_t companion_net_sta_fail_count(void);

// STA 管线是否已启动(connect_sta 之后为真,stop_sta 后为假)。
bool companion_net_sta_active(void);

// Wi-Fi 模式安全切换:stop → set_mode → start(幂等)。配网门户(APSTA)用。
esp_err_t companion_net_wifi_mode(wifi_mode_t mode);

// 立即重连:断开当前 WS,清零退避,尽快重建(长按 OK 用)。仅 STA 模式有效。
void companion_net_retry_now(void);

// 主循环周期调用:处理到点的退避重连与 WS 客户端重建。
void companion_net_poll(void);

// WS 是否处于已连接状态。
bool companion_net_is_online(void);

// 发送文本帧(JSON)。返回 0=成功,-1=未连接/失败。不阻塞超过 ~200ms。
int companion_net_send_text(const char *json);

// 发送二进制帧(一个 Opus 包)。返回 0=成功,-1=失败。上行任务专用。
int companion_net_send_audio(const uint8_t *data, size_t len);
