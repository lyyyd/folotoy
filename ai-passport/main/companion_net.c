// main/companion_net.c —— 见头文件注释。
#include "companion_net.h"

#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi_default.h"
#include "esp_websocket_client.h"
#include "nvs_flash.h"

#include "companion_audio.h" // companion_audio_rx_push():二进制帧入下行环形缓冲

static const char *TAG = "companion_net";

#define RETRY_MIN_MS         1000
#define RETRY_MAX_MS         30000 // 退避上限(契约 §6:空闲 10 分钟服务端会断,需自动重连)
#define QUEUE_DEPTH          8
#define SEND_TEXT_TIMEOUT_MS 200
#define SEND_AUDIO_TIMEOUT_MS 100

static QueueHandle_t s_queue;
static esp_netif_t *s_sta_netif;
static esp_websocket_client_handle_t s_ws;
static bool s_ws_online;      // WEBSOCKET_EVENT_CONNECTED 之后为真
static bool s_ws_dead;        // 断开/出错,等待 poll() 销毁重建
static bool s_wifi_connected; // STA 已拿到关联
static bool s_wifi_connecting;
static bool s_wifi_started;   // esp_wifi_start 之后为真
static bool s_sta_active;     // connect_sta 之后为真;门户模式为假(AP 事件不触发重连)
static uint32_t s_sta_fails;  // STA 连续失败计数(GOT_IP 清零)
static char s_server_url[128];
static uint32_t s_retry_ms = RETRY_MIN_MS; // 当前退避时长
static int64_t s_retry_due_us;             // 下次允许发起重连的时刻(esp_timer)

// 文本帧重组:esp_websocket_client 对超过 buffer_size 的帧分多事件投递,
// 用 payload_offset/payload_len 重组;超过接收上限的帧整条丢弃。
static char s_rx_asm[COMPANION_NET_TEXT_CAP];
static size_t s_rx_used;
static bool s_rx_overflow;

static void queue_event(companion_net_ev_t ev)
{
    companion_net_msg_t msg = { .ev = ev, .text = { 0 } };
    if (xQueueSend(s_queue, &msg, 0) != pdTRUE) {
        ESP_LOGW(TAG, "事件队列满,丢弃事件 %d", (int)ev);
    }
}

static void retry_schedule(void)
{
    s_retry_due_us = esp_timer_get_time() + (int64_t)s_retry_ms * 1000;
    if (s_retry_ms < RETRY_MAX_MS) {
        s_retry_ms *= 2;
        if (s_retry_ms > RETRY_MAX_MS) s_retry_ms = RETRY_MAX_MS;
    }
}

static void retry_reset(void)
{
    s_retry_ms = RETRY_MIN_MS;
    s_retry_due_us = 0;
}

// ---------------------------------------------------------------------------
// WebSocket
// ---------------------------------------------------------------------------

// 文本帧收尾:整条拷贝入队(回调上下文,绝不阻塞)。
static void rx_text_commit(void)
{
    companion_net_msg_t msg = { .ev = COMPANION_NET_EV_TEXT, .text = { 0 } };
    memcpy(msg.text, s_rx_asm, s_rx_used);
    msg.text[s_rx_used] = '\0';
    if (xQueueSend(s_queue, &msg, 0) != pdTRUE) {
        ESP_LOGW(TAG, "事件队列满,丢弃文本帧(%u 字节)", (unsigned)s_rx_used);
    }
}

static void ws_on_data(const esp_websocket_event_data_t *ev)
{
    if (ev->op_code == WS_TRANSPORT_OPCODES_TEXT) {
        // 文本帧:按 payload_offset 重组,超限丢弃整条。
        if (ev->payload_offset == 0) {
            s_rx_used = 0;
            s_rx_overflow = false;
        }
        if (ev->payload_len > COMPANION_NET_TEXT_CAP - 1 ||
            s_rx_used + (size_t)ev->data_len > COMPANION_NET_TEXT_CAP - 1 ||
            (size_t)ev->payload_offset != s_rx_used) {
            s_rx_overflow = true;
        }
        if (!s_rx_overflow && ev->data_len > 0) {
            memcpy(s_rx_asm + s_rx_used, ev->data_ptr, (size_t)ev->data_len);
            s_rx_used += (size_t)ev->data_len;
        }
        if (ev->payload_offset + ev->data_len >= ev->payload_len) {
            if (!s_rx_overflow) rx_text_commit();
            else ESP_LOGW(TAG, "文本帧超长(%d 字节),丢弃", ev->payload_len);
            s_rx_used = 0;
            s_rx_overflow = false;
        }
    } else if (ev->op_code == WS_TRANSPORT_OPCODES_BINARY) {
        // 二进制帧 = 一个 Opus 包(契约 §2),直接推下行环形缓冲。
        // WS buffer_size(1024)大于单包,正常不分片;分片/超长则丢弃该帧。
        if (ev->payload_offset == 0 && ev->data_len == ev->payload_len) {
            companion_audio_rx_push((const uint8_t *)ev->data_ptr, (size_t)ev->data_len);
        } else {
            ESP_LOGW(TAG, "二进制帧分片/异常(offset=%d len=%d total=%d),丢弃",
                     ev->payload_offset, ev->data_len, ev->payload_len);
        }
    }
}

// 运行于 WS 客户端任务:只能入队/拷贝;destroy 留到 poll()。
static void ws_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    esp_websocket_event_data_t *ev = (esp_websocket_event_data_t *)data;

    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "WS 已连接");
        s_ws_online = true;
        retry_reset();
        queue_event(COMPANION_NET_EV_CONNECTED);
        break;
    case WEBSOCKET_EVENT_DATA:
        if (ev->data_len > 0) ws_on_data(ev);
        break;
    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
        ESP_LOGW(TAG, "WS 断开(event=%d)", (int)id);
        if (s_ws_online) queue_event(COMPANION_NET_EV_DISCONNECTED);
        s_ws_online = false;
        s_ws_dead = true;
        retry_schedule();
        break;
    case WEBSOCKET_EVENT_ERROR:
        ESP_LOGW(TAG, "WS 错误(type=%d errno=%d)", (int)ev->error_handle.error_type,
                 ev->error_handle.esp_transport_sock_errno);
        // 连接阶段的失败只会报 ERROR:同样走断开流程。
        if (s_ws_online) queue_event(COMPANION_NET_EV_DISCONNECTED);
        s_ws_online = false;
        s_ws_dead = true;
        retry_schedule();
        break;
    default:
        break;
    }
}

// 只能在非 WS 回调上下文调用(poll / retry_now / stop_sta)。
static void ws_destroy(void)
{
    if (!s_ws) return;
    esp_websocket_client_stop(s_ws);
    esp_websocket_client_destroy(s_ws);
    s_ws = NULL;
    s_ws_dead = false;
    s_ws_online = false;
}

static esp_err_t ws_connect(void)
{
    ws_destroy();

    esp_websocket_client_config_t cfg = {
        .uri = s_server_url,
        .buffer_size = 1024,
        .disable_auto_reconnect = true, // 重连由本模块按指数退避统一调度
        .reconnect_timeout_ms = RETRY_MIN_MS,
        .network_timeout_ms = 5000,
        .ping_interval_sec = 25,        // 服务端 30s 心跳(契约 §6),客户端亦主动 ping
        .pingpong_timeout_sec = 60,
    };
    s_ws = esp_websocket_client_init(&cfg);
    if (!s_ws) return ESP_ERR_NO_MEM;

    esp_err_t err = esp_websocket_register_events(
        s_ws, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL);
    if (err != ESP_OK) {
        ws_destroy();
        return err;
    }
    err = esp_websocket_client_start(s_ws);
    if (err != ESP_OK) {
        ws_destroy();
        return err;
    }
    return ESP_OK;
}

// ---------------------------------------------------------------------------
// Wi-Fi
// ---------------------------------------------------------------------------

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START:
            // APSTA(门户)模式下 STA 接口也会触发 START:只有 STA 管线激活才连接。
            if (s_sta_active) {
                ESP_LOGI(TAG, "Wi-Fi 启动,开始连接");
                s_wifi_connecting = true;
                esp_wifi_connect();
            }
            break;
        case WIFI_EVENT_STA_DISCONNECTED:
            s_wifi_connected = false;
            s_wifi_connecting = false;
            if (s_sta_active) {
                s_sta_fails++;
                // WS 会随后因 TCP 失败报 DISCONNECTED;此处只调度 Wi-Fi 层重连。
                retry_schedule();
                ESP_LOGW(TAG, "Wi-Fi 断开(连续失败 %lu 次),退避后自动重连",
                         (unsigned long)s_sta_fails);
            }
            break;
        default:
            break;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ip = (const ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "获得 IP: " IPSTR, IP2STR(&ip->ip_info.ip));
        s_wifi_connected = true;
        s_wifi_connecting = false;
        s_sta_fails = 0;
        retry_reset();
        if (s_sta_active && !s_ws_online) {
            esp_err_t err = ws_connect();
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "WS 发起连接失败: %s", esp_err_to_name(err));
                retry_schedule();
            }
        }
    }
}

// nvs_flash_init / esp_netif_init / 默认事件循环(原 demo_radio 思路的等价内联)。
static esp_err_t net_stack_prepare(void)
{
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        // 不因无线功能擦除应用可能已保存的数据。
        ESP_LOGE(TAG, "NVS 初始化失败: %s(不自动擦除)", esp_err_to_name(err));
        return err;
    }
    err = esp_netif_init();
    if (err != ESP_OK) return err;
    return esp_event_loop_create_default();
}

esp_err_t companion_net_init(QueueHandle_t *out_queue)
{
    if (s_queue) {
        if (out_queue) *out_queue = s_queue;
        return ESP_OK;
    }

    s_queue = xQueueCreate(QUEUE_DEPTH, sizeof(companion_net_msg_t));
    if (!s_queue) return ESP_ERR_NO_MEM;

    esp_err_t err = net_stack_prepare();
    if (err != ESP_OK) goto fail;

    // 与 demo_wifi 相同理由:便捷创建器在分配/注册失败时直接 abort,
    // 用其分步检查版本,让初始化失败可上报而不是重启。
    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_WIFI_STA();
    s_sta_netif = esp_netif_new(&netif_cfg);
    if (!s_sta_netif) {
        err = ESP_ERR_NO_MEM;
        goto fail;
    }
    err = esp_netif_attach_wifi_station(s_sta_netif);
    if (err != ESP_OK) goto fail;
    err = esp_wifi_set_default_wifi_sta_handlers();
    if (err != ESP_OK) goto fail;

    // 裁剪 Wi-Fi 驱动缓冲(C3 无 PSRAM,默认配置峰值吃掉 ~50KB 堆,会把 Opus 挤爆)。
    // 语音 60ms 小帧流量低,砍半动态缓冲不影响吞吐;管理缓冲保持默认(乱改有风险)。
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    cfg.static_rx_buf_num = 8;          // 默认 10(每块 1.6KB 常驻)
    cfg.dynamic_rx_buf_num = 16;        // 默认 32
    cfg.dynamic_tx_buf_num = 16;        // 默认 32
    cfg.rx_ba_win = 4;                  // 默认 6
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) goto fail;
    err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                              wifi_event_handler, NULL, NULL);
    if (err != ESP_OK) goto fail;
    err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                              wifi_event_handler, NULL, NULL);
    if (err != ESP_OK) goto fail;
    // 凭证每次启动由配置注入,不落 NVS(RAM 存储,避免残留与写磨损)。
    err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err != ESP_OK) goto fail;

    if (out_queue) *out_queue = s_queue;
    return ESP_OK;

fail:
    ESP_LOGE(TAG, "网络初始化失败: %s", esp_err_to_name(err));
    vQueueDelete(s_queue);
    s_queue = NULL;
    return err;
}

esp_err_t companion_net_wifi_mode(wifi_mode_t mode)
{
    if (s_wifi_started) {
        esp_wifi_stop();
        s_wifi_started = false;
        s_wifi_connected = false;
        s_wifi_connecting = false;
    }
    esp_err_t err = esp_wifi_set_mode(mode);
    if (err != ESP_OK) return err;
    err = esp_wifi_start();
    if (err != ESP_OK) return err;
    s_wifi_started = true;
    return ESP_OK;
}

esp_err_t companion_net_connect_sta(const char *ssid, const char *psk, const char *server_url)
{
    if (!ssid || !ssid[0] || !psk || !server_url || !server_url[0]) return ESP_ERR_INVALID_ARG;

    wifi_config_t sta = { 0 };
    strlcpy((char *)sta.sta.ssid, ssid, sizeof(sta.sta.ssid));
    strlcpy((char *)sta.sta.password, psk, sizeof(sta.sta.password));

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &sta);
    if (err != ESP_OK) return err;
    strlcpy(s_server_url, server_url, sizeof(s_server_url));

    s_sta_active = true;
    s_sta_fails = 0;
    retry_reset();
    err = companion_net_wifi_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        s_sta_active = false;
        return err;
    }
    // WIFI_EVENT_STA_START 事件里会发起 esp_wifi_connect。
    return ESP_OK;
}

void companion_net_stop_sta(void)
{
    s_sta_active = false;
    s_ws_online = false;
    ws_destroy();
    retry_reset();
    if (s_wifi_started) {
        esp_wifi_stop();
        s_wifi_started = false;
        s_wifi_connected = false;
        s_wifi_connecting = false;
    }
}

uint32_t companion_net_sta_fail_count(void)
{
    return s_sta_fails;
}

bool companion_net_sta_active(void)
{
    return s_sta_active;
}

void companion_net_retry_now(void)
{
    if (!s_sta_active) return;
    ESP_LOGI(TAG, "手动重连");
    s_ws_online = false;
    ws_destroy();
    retry_reset();
    if (s_wifi_connected) {
        esp_err_t err = ws_connect();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "WS 重连失败: %s", esp_err_to_name(err));
            retry_schedule();
        }
    } else {
        // Wi-Fi 层断开即可:DISCONNECTED 事件会清 connecting 标志并经退避重连,
        // 避免 disconnect 后立即 connect 的竞态。
        esp_wifi_disconnect();
        s_wifi_connecting = false;
        s_retry_due_us = esp_timer_get_time(); // 下个 poll 周期立即重连
    }
}

void companion_net_poll(void)
{
    if (s_ws_dead) ws_destroy(); // 断开的客户端在非回调上下文销毁

    if (!s_sta_active || s_ws_online || s_retry_due_us == 0) return;
    if (esp_timer_get_time() < s_retry_due_us) return;
    s_retry_due_us = 0;

    if (s_wifi_connected) {
        ESP_LOGI(TAG, "退避到点,重连 WS");
        esp_err_t err = ws_connect();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "WS 重连失败: %s", esp_err_to_name(err));
            retry_schedule();
        }
    } else if (!s_wifi_connecting) {
        ESP_LOGI(TAG, "退避到点,重连 Wi-Fi");
        s_wifi_connecting = true;
        esp_wifi_connect();
    }
}

bool companion_net_is_online(void)
{
    return s_ws_online;
}

int companion_net_send_text(const char *json)
{
    if (!json || !s_ws || !s_ws_online) return -1;
    int n = esp_websocket_client_send_text(s_ws, json, (int)strlen(json),
                                           pdMS_TO_TICKS(SEND_TEXT_TIMEOUT_MS));
    return n >= 0 ? 0 : -1;
}

int companion_net_send_audio(const uint8_t *data, size_t len)
{
    if (!data || !s_ws || !s_ws_online) return -1;
    int n = esp_websocket_client_send_bin(s_ws, (const char *)data, (int)len,
                                          pdMS_TO_TICKS(SEND_AUDIO_TIMEOUT_MS));
    return n >= 0 ? 0 : -1;
}
