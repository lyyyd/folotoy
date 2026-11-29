// main/companion_state.h —— 儿童语音陪伴:会话状态机(纯逻辑)。
//
// 不依赖 ESP-IDF/LVGL,可在宿主侧单测。状态机只做"状态 + 事件 → 新状态 + 动作位图"
// 的纯映射;动作(发消息、启停音频、重连)由 companion.c 编排执行。
//
// 协议依据:docs/contracts/device-protocol.md §3 会话状态机(M1 冻结范围)。
#pragma once

#include <stdint.h>

// 会话状态。CONNECTING 涵盖"从未连上"与"断线退避重连"两种情形(UI 同样显示未连接)。
typedef enum {
    COMPANION_ST_CONNECTING = 0, // 无 WS 连接(启动中 / 断线重连退避中)
    COMPANION_ST_IDLE,           // 已连接,会话空闲
    COMPANION_ST_LISTENING,      // 按键收音上行中(listen_start 之后)
    COMPANION_ST_THINKING,       // listen_stop 之后,等待服务端 ASR/LLM/TTS
    COMPANION_ST_SPEAKING,       // tts_start..tts_stop 之间,下行播报中
    COMPANION_ST_ERROR,          // 本地故障(音频/编码器不可用),等待重试
} companion_state_t;

// 驱动事件。按键事件由主循环从队列取出后注入;网络/协议事件同路注入。
typedef enum {
    COMPANION_EV_CONNECTED = 0, // WS 连接建立(hello 已发出)
    COMPANION_EV_DISCONNECTED,  // WS 断开 / Wi-Fi 丢失 / 连接失败
    COMPANION_EV_PTT_DOWN,      // OK 键按下(对讲按下说话)
    COMPANION_EV_PTT_UP,        // OK 键松开(结束说话)
    COMPANION_EV_TTS_START,     // 服务端 tts_start
    COMPANION_EV_TTS_STOP,      // 服务端 tts_stop
    COMPANION_EV_SERVER_ERROR,  // 服务端 error 消息(契约:双方回 idle)
    COMPANION_EV_LOCAL_FAULT,   // 本地音频/编解码故障
    COMPANION_EV_RETRY,         // ERROR 状态下的重试(长按 OK 或兜底超时)
} companion_event_t;

// 动作位图:状态迁移要求编排层执行的副作用。
typedef uint32_t companion_actions_t;
#define COMPANION_ACT_NET_CONNECT        (1u << 0) // 发起/调度一次连接
#define COMPANION_ACT_SEND_LISTEN_START  (1u << 1)
#define COMPANION_ACT_SEND_LISTEN_STOP   (1u << 2)
#define COMPANION_ACT_UPLINK_START       (1u << 3) // 启动上行(读 PCM→编码→发送)
#define COMPANION_ACT_UPLINK_STOP        (1u << 4)
#define COMPANION_ACT_PLAYER_START       (1u << 5) // 清空下行队列、复位解码器
#define COMPANION_ACT_PLAYER_STOP        (1u << 6)

// 处理一次事件,返回新状态;actions 非 NULL 时回填动作位图(无动作时为 0)。
// 状态机对"当前状态下无意义的事件"一律忽略(保持原状态、无动作),例如
// IDLE 中收到 PTT_UP;宽容接收是为了不让服务端的时序抖动卡死会话。
companion_state_t companion_state_handle(companion_state_t state, companion_event_t ev,
                                         companion_actions_t *actions);

// 状态名(日志用),返回值静态常量。
const char *companion_state_name(companion_state_t state);
