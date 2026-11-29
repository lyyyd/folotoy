// main/companion.c —— 应用编排:事件队列 + 状态机 + 各模块 glue。
//
// 数据流:
//   按键回调(esp_timer 上下文) ──xQueueSend──┐
//   WS 事件回调(WS 任务) ──入队──────────────┤
//   音频故障回调(音频任务) ──────────────────┼─► 主循环 ──► 状态机 ──► 动作/UI
//   电量定时器(esp_timer) ───────────────────┘
//
// 主循环是唯一访问状态机与 UI 的地方;LVGL 访问一律持 bsp_lvgl_lock()。
#include "companion.h"

#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "bsp_battery.h"
#include "bsp_button.h"
#include "bsp_display.h"

#include "companion_audio.h"
#include "companion_config.h"
#include "companion_net.h"
#include "companion_portal.h"
#include "companion_proto.h"
#include "companion_state.h"
#include "companion_ui.h"

static const char *TAG = "companion";

#define FW_VERSION          "0.1.0"
#define APP_QUEUE_DEPTH     10
#define MAIN_LOOP_STACK     6144
#define MAIN_LOOP_PRIO      5
#define BATTERY_PERIOD_US   (15LL * 1000 * 1000)
#define VOLUME_STEP         10
// STA 连续失败回落配网门户的阈值(每次连接尝试约 5~6s,5 次 ≈ 30s)。
#define STA_FAIL_FALLBACK   5

// ---- 应用事件(主循环队列项)----
typedef enum {
    APP_EV_BUTTON = 0,   // 原始按键事件
    APP_EV_FAULT,        // 本地音频故障
    APP_EV_BATTERY_TICK, // 电量刷新
} app_ev_kind_t;

typedef struct {
    int32_t kind;
    struct {
        int32_t btn;
        int32_t ev;
    } button;
} app_event_t;

static QueueHandle_t s_app_queue;
static QueueHandle_t s_net_queue; // companion_net 持有,主循环每轮排空
static TaskHandle_t s_loop_task;
static esp_timer_handle_t s_battery_timer;
static esp_timer_handle_t s_restart_timer; // 延迟重启(配网保存/重新配网)

static companion_state_t s_state = COMPANION_ST_CONNECTING;
static companion_config_t s_cfg;
static bool s_portal;         // 配网门户模式(不启动音频/WS 管线)
static char s_ap_ssid[32];    // 配网热点名(回填显示)
static bool s_ever_connected; // 区分"从未连上(灰)"与"断线(红)"
static bool s_heap_logged;    // 稳态堆打印一次

// ---------------------------------------------------------------------------
// 事件投递(回调上下文安全:仅 xQueueSend)
// ---------------------------------------------------------------------------

static void post_event(app_ev_kind_t kind, int32_t a, int32_t b)
{
    app_event_t ev = { .kind = kind, .button = { a, b } };
    if (xQueueSend(s_app_queue, &ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "应用事件队列满,丢弃 kind=%d", (int)kind);
    }
}

// 按键回调:运行于共享 esp_timer 任务,只能入队(仓库硬性约束)。
static void on_button(bsp_btn_t btn, bsp_btn_ev_t ev, void *user)
{
    (void)user;
    post_event(APP_EV_BUTTON, (int32_t)btn, (int32_t)ev);
}

// 音频故障回调:运行于上行音频任务。
static void on_audio_fault(void *user)
{
    (void)user;
    post_event(APP_EV_FAULT, 0, 0);
}

static void on_battery_tick(void *user)
{
    (void)user;
    post_event(APP_EV_BATTERY_TICK, 0, 0);
}

// ---------------------------------------------------------------------------
// UI 访问辅助(持锁;失败仅记日志不致命)
// ---------------------------------------------------------------------------

static bool ui_lock(void)
{
    if (bsp_lvgl_lock(500)) return true;
    ESP_LOGW(TAG, "LVGL 锁超时,跳过本次界面更新");
    return false;
}

// ---------------------------------------------------------------------------
// 状态机动作执行
// ---------------------------------------------------------------------------

static void apply_actions(companion_actions_t act, companion_event_t cause)
{
    // 先停后启/先发,保证 listen_stop 在停上行之后发出。
    if (act & COMPANION_ACT_UPLINK_STOP) companion_audio_uplink_stop();
    if (act & COMPANION_ACT_PLAYER_STOP) companion_audio_player_stop();

    if (act & COMPANION_ACT_SEND_LISTEN_START) {
        char buf[64];
        if (companion_proto_build_listen_start(buf, sizeof(buf)) > 0 &&
            companion_net_send_text(buf) != 0) {
            ESP_LOGW(TAG, "listen_start 发送失败");
        }
    }
    if (act & COMPANION_ACT_SEND_LISTEN_STOP) {
        char buf[40];
        if (companion_proto_build_listen_stop(buf, sizeof(buf)) > 0 &&
            companion_net_send_text(buf) != 0) {
            ESP_LOGW(TAG, "listen_stop 发送失败");
        }
    }

    if (act & COMPANION_ACT_PLAYER_START) companion_audio_player_start();
    if (act & COMPANION_ACT_UPLINK_START) companion_audio_uplink_start();

    if (act & COMPANION_ACT_NET_CONNECT) {
        // 断线导致的重连交给 companion_net 的指数退避自动调度;
        // 用户长按/ERROR 重试则立即重连。
        if (cause == COMPANION_EV_RETRY) companion_net_retry_now();
    }
}

static void session_event(companion_event_t ev)
{
    companion_actions_t act;
    companion_state_t next = companion_state_handle(s_state, ev, &act);
    if (next == s_state && act == 0) return; // 忽略的事件

    ESP_LOGI(TAG, "%s --%d--> %s (act=0x%lx)", companion_state_name(s_state), (int)ev,
             companion_state_name(next), (unsigned long)act);
    s_state = next;
    apply_actions(act, ev);

    if (!ui_lock()) return;
    companion_ui_set_face(next);
    if (next == COMPANION_ST_CONNECTING) {
        companion_ui_set_connection(s_ever_connected ? COMPANION_UI_CONN_FAIL
                                                     : COMPANION_UI_CONN_OFF);
    }
    bsp_lvgl_unlock();

    // 应用稳态堆用量:首次进入 IDLE(连上且空闲)打印一次。
    if (next == COMPANION_ST_IDLE && !s_heap_logged) {
        s_heap_logged = true;
        ESP_LOGI(TAG, "稳态 free heap: %lu 字节(最大块 %lu)",
                 (unsigned long)esp_get_free_heap_size(),
                 (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    }
}

// ---------------------------------------------------------------------------
// 网络消息处理
// ---------------------------------------------------------------------------

static void send_hello(void)
{
    uint8_t mac[6];
    char device_id[18] = "00:00:00:00:00:00";
    if (esp_wifi_get_mac(WIFI_IF_STA, mac) == ESP_OK) {
        snprintf(device_id, sizeof(device_id), "%02x:%02x:%02x:%02x:%02x:%02x",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }
    companion_hello_info_t info = {
        .device_id = device_id,
        .token = s_cfg.device_token, // NVS > Kconfig(见 companion_config_load)
        .fw_version = FW_VERSION,
    };
    char buf[256];
    int n = companion_proto_build_hello(buf, sizeof(buf), &info);
    if (n <= 0 || companion_net_send_text(buf) != 0) {
        ESP_LOGE(TAG, "hello 发送失败");
        return;
    }
    ESP_LOGI(TAG, "hello 已发出(device_id=%s)", device_id);
}

static void handle_server_text(const char *json)
{
    if (s_portal) return; // 门户模式:历史消息一律丢弃(文本区正在显示配网指南)

    companion_msg_t msg = { 0 };
    companion_msg_type_t type = companion_proto_parse(json, strlen(json), &msg);

    switch (type) {
    case COMPANION_MSG_HELLO:
        ESP_LOGI(TAG, "握手成功 session=%s", msg.id);
        break;
    case COMPANION_MSG_ASR_TEXT:
        if (ui_lock()) {
            companion_ui_set_asr(msg.text, msg.final);
            bsp_lvgl_unlock();
        }
        break;
    case COMPANION_MSG_LLM_TEXT:
        if (ui_lock()) {
            companion_ui_append_llm(msg.text, msg.done);
            bsp_lvgl_unlock();
        }
        break;
    case COMPANION_MSG_TTS_START:
        session_event(COMPANION_EV_TTS_START);
        break;
    case COMPANION_MSG_TTS_STOP:
        session_event(COMPANION_EV_TTS_STOP);
        break;
    case COMPANION_MSG_ERROR:
        ESP_LOGW(TAG, "服务端错误: %s %s", msg.code, msg.text);
        // 先走状态机(回 IDLE 会刷新提示语为默认),再盖错误文案。
        session_event(COMPANION_EV_SERVER_ERROR);
        if (ui_lock()) {
            companion_ui_set_hint(msg.text[0] ? msg.text : msg.code);
            bsp_lvgl_unlock();
        }
        break;
    case COMPANION_MSG_DEVICE_COMMAND:
        // M2 范围:M1 设备端收到仅记日志,不执行、不回 command_result
        // (契约 §7:服务端会按 BAD_MESSAGE 处理,字段已冻结)。
        ESP_LOGW(TAG, "收到 device_command(M1 忽略): id=%s name=%s", msg.id, msg.code);
        break;
    case COMPANION_MSG_UNKNOWN:
        ESP_LOGD(TAG, "未知消息类型,忽略: %.60s", json);
        break;
    default:
        ESP_LOGW(TAG, "坏消息,忽略: %.60s", json);
        break;
    }
}

static void drain_net_queue(void)
{
    companion_net_msg_t nm;
    while (xQueueReceive(s_net_queue, &nm, 0) == pdTRUE) {
        switch (nm.ev) {
        case COMPANION_NET_EV_CONNECTED:
            send_hello();
            s_ever_connected = true;
            session_event(COMPANION_EV_CONNECTED);
            if (ui_lock()) {
                companion_ui_set_connection(COMPANION_UI_CONN_ON);
                bsp_lvgl_unlock();
            }
            break;
        case COMPANION_NET_EV_DISCONNECTED:
            session_event(COMPANION_EV_DISCONNECTED);
            break;
        case COMPANION_NET_EV_TEXT:
            handle_server_text(nm.text);
            break;
        default:
            break;
        }
    }
}

// ---------------------------------------------------------------------------
// 模式:STA(正常对话) ↔ 配网门户
// ---------------------------------------------------------------------------

static void restart_timer_cb(void *arg)
{
    (void)arg;
    esp_restart();
}

static void schedule_restart(uint64_t delay_us)
{
    if (s_restart_timer) {
        esp_timer_stop(s_restart_timer);
        esp_timer_start_once(s_restart_timer, delay_us);
    }
}

// 进入配网门户:停 STA/WS 管线,开热点 + 网页配置;会话状态固定 CONNECTING。
static void enter_portal_mode(void)
{
    // 会话状态机先归位 CONNECTING(若在会话中,顺带停掉上行/播放器)。
    if (s_state != COMPANION_ST_CONNECTING) {
        session_event(COMPANION_EV_DISCONNECTED);
    }
    companion_net_stop_sta();

    esp_err_t err = companion_portal_start(&s_cfg, s_ap_ssid, sizeof(s_ap_ssid));
    s_portal = (err == ESP_OK);
    if (ui_lock()) {
        if (s_portal) {
            companion_ui_show_setup(s_ap_ssid, "192.168.4.1");
        } else {
            companion_ui_set_hint("配网启动失败,请重启设备");
        }
        bsp_lvgl_unlock();
    }
    if (!s_portal) {
        ESP_LOGE(TAG, "配网门户启动失败: %s", esp_err_to_name(err));
    }
}

// 进入 STA 模式:按配置连接 Wi-Fi;失败由失败计数回落门户。
static void enter_sta_mode(void)
{
    s_portal = false;
    esp_err_t err = companion_net_connect_sta(s_cfg.wifi_ssid, s_cfg.wifi_psk,
                                              s_cfg.server_url);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "STA 启动失败: %s(进配网门户)", esp_err_to_name(err));
        enter_portal_mode();
    }
}

// 重新配网(长按 UP):清除 NVS 配置,屏幕提示后重启进门户。
static void reprovision(void)
{
    ESP_LOGW(TAG, "长按 UP:清除配置并重启进入配网");
    companion_config_clear();
    if (ui_lock()) {
        companion_ui_set_hint("已清除配置,重启进入配网…");
        bsp_lvgl_unlock();
    }
    schedule_restart(800 * 1000);
}

// ---------------------------------------------------------------------------
// 按键处理(主循环上下文)
// ---------------------------------------------------------------------------

// 本地音量 ±10(按下即调,即时反馈)
static void volume_step(bsp_btn_t btn)
{
    int vol = companion_audio_volume() + (btn == BSP_BTN_UP ? VOLUME_STEP : -VOLUME_STEP);
    if (vol < 0) vol = 0;
    if (vol > 100) vol = 100;
    companion_audio_set_volume((uint8_t)vol);
    if (ui_lock()) {
        companion_ui_set_volume(vol);
        bsp_lvgl_unlock();
    }
}

static void handle_button(bsp_btn_t btn, bsp_btn_ev_t ev)
{
    // 门户模式没有音频/会话可控制,按键全部忽略(门户里长按 UP 也无意义)。
    if (s_portal) return;

    switch (btn) {
    case BSP_BTN_OK:
        if (ev == BSP_BTN_PRESS) {
            session_event(COMPANION_EV_PTT_DOWN);
        } else if (ev == BSP_BTN_RELEASE) {
            session_event(COMPANION_EV_PTT_UP);
        } else if (ev == BSP_BTN_LONG) {
            // 长按 OK:ERROR 态=重试;其他态=断开并立即重连服务器。
            ESP_LOGI(TAG, "长按 OK:手动重连");
            if (s_state == COMPANION_ST_ERROR) {
                session_event(COMPANION_EV_RETRY);
            } else {
                session_event(COMPANION_EV_DISCONNECTED);
                companion_net_retry_now();
            }
        }
        break;
    case BSP_BTN_UP:
        if (ev == BSP_BTN_LONG) {
            reprovision(); // 长按 UP:清除配置,重启进配网
        } else if (ev == BSP_BTN_PRESS) {
            volume_step(btn);
        }
        break;
    case BSP_BTN_DOWN:
        if (ev == BSP_BTN_PRESS) {
            volume_step(btn);
        }
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------------------
// 主循环
// ---------------------------------------------------------------------------

static void main_loop(void *arg)
{
    (void)arg;
    app_event_t ev;
    for (;;) {
        if (xQueueReceive(s_app_queue, &ev, pdMS_TO_TICKS(100)) == pdTRUE) {
            switch (ev.kind) {
            case APP_EV_BUTTON:
                handle_button((bsp_btn_t)ev.button.btn, (bsp_btn_ev_t)ev.button.ev);
                break;
            case APP_EV_FAULT:
                ESP_LOGE(TAG, "本地音频故障");
                session_event(COMPANION_EV_LOCAL_FAULT);
                break;
            case APP_EV_BATTERY_TICK: {
                int soc = bsp_battery_soc(); // I2C 读,主循环上下文可承受
                if (ui_lock()) {
                    companion_ui_set_battery(soc);
                    bsp_lvgl_unlock();
                }
                break;
            }
            default:
                break;
            }
        }
        drain_net_queue();
        companion_net_poll();

        // STA 连续失败 → 回落配网门户(约 5 次 / 30s)
        if (!s_portal && companion_net_sta_active() &&
            companion_net_sta_fail_count() >= STA_FAIL_FALLBACK) {
            ESP_LOGW(TAG, "Wi-Fi 连续失败 %d 次,回落配网门户", STA_FAIL_FALLBACK);
            enter_portal_mode();
        }
    }
}

// ---------------------------------------------------------------------------
// 装配
// ---------------------------------------------------------------------------

esp_err_t companion_app_start(bool audio_ok, bool battery_ok)
{
    (void)battery_ok; // 电量计缺失由 soc=-1 优雅降级,无需特判

    s_app_queue = xQueueCreate(APP_QUEUE_DEPTH, sizeof(app_event_t));
    if (!s_app_queue) return ESP_ERR_NO_MEM;

    // Opus 编解码器是整块大内存(实测合计 ~60KB),必须抢在 Wi-Fi 驱动/UI 之前
    // 分配,否则堆被切碎后解码器创建失败(-2 内存不足,真机教训 2026-10-14)。
    if (audio_ok) {
        audio_ok = companion_audio_init(on_audio_fault, NULL) == ESP_OK;
        if (!audio_ok) {
            ESP_LOGE(TAG, "音频不可用,应用将以 ERROR 态启动(可长按 OK 重试)");
        }
    }
    ESP_LOGI(TAG, "内存检查点[音频]: %lu / 最大块 %lu",
             (unsigned long)esp_get_free_heap_size(),
             (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));

    esp_err_t err = companion_net_init(&s_net_queue);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "网络初始化失败: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "内存检查点[网络]: %lu / 最大块 %lu",
             (unsigned long)esp_get_free_heap_size(),
             (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));

    // 配置:NVS > Kconfig 默认 > 空(空 SSID → 配网门户)。须在 net_init 之后
    // (nvs_flash_init 由 net 栈准备)。
    companion_config_load(&s_cfg);

    // 界面(持锁创建)
    if (!ui_lock()) return ESP_ERR_TIMEOUT;
    err = companion_ui_init();
    if (err == ESP_OK) {
        companion_ui_set_battery(battery_ok ? bsp_battery_soc() : -1);
        companion_ui_set_volume(companion_audio_volume());
    }
    bsp_lvgl_unlock();
    if (err != ESP_OK) return err;
    ESP_LOGI(TAG, "内存检查点[界面]: %lu / 最大块 %lu",
             (unsigned long)esp_get_free_heap_size(),
             (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));

    // 延迟重启定时器(配网保存 / 重新配网共用)
    const esp_timer_create_args_t rst_args = {
        .callback = restart_timer_cb,
        .name = "comp_rst",
        .dispatch_method = ESP_TIMER_TASK,
    };
    if (esp_timer_create(&rst_args, &s_restart_timer) != ESP_OK) return ESP_ERR_NO_MEM;

    // 按键
    err = bsp_button_init(on_button, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "按键初始化失败: %s(界面可看,无法对话)", esp_err_to_name(err));
    }

    // 电量周期刷新
    const esp_timer_create_args_t timer_args = {
        .callback = on_battery_tick,
        .name = "comp_batt",
        .dispatch_method = ESP_TIMER_TASK,
    };
    if (esp_timer_create(&timer_args, &s_battery_timer) == ESP_OK) {
        esp_timer_start_periodic(s_battery_timer, BATTERY_PERIOD_US);
    }

    // 主循环任务
    if (xTaskCreate(main_loop, "companion", MAIN_LOOP_STACK, NULL, MAIN_LOOP_PRIO,
                    &s_loop_task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    // 启动决策:无 Wi-Fi 凭证 → 配网门户(不启动音频/WS 管线);
    // 有凭证 → STA,连续失败由主循环回落门户。
    if (s_cfg.wifi_ssid[0] == '\0') {
        ESP_LOGW(TAG, "无 Wi-Fi 凭证,进入配网门户");
        enter_portal_mode();
    } else {
        // 音频(含 Opus 编解码器与收发任务);失败不阻塞装配:进 ERROR 态。
        if (audio_ok) {
            audio_ok = companion_audio_init(on_audio_fault, NULL) == ESP_OK;
        }
        if (!audio_ok) {
            ESP_LOGE(TAG, "音频不可用,应用将以 ERROR 态启动(可长按 OK 重试)");
        }
        enter_sta_mode();
        if (!audio_ok && !s_portal) {
            // 走队列注入,避免与主循环并发改状态机。
            post_event(APP_EV_FAULT, 0, 0);
        }
    }

    ESP_LOGI(TAG, "装配完成 free heap: %lu 字节(最大块 %lu),模式: %s",
             (unsigned long)esp_get_free_heap_size(),
             (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
             s_portal ? "配网门户" : "STA");
    return ESP_OK;
}
