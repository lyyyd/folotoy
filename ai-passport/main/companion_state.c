// main/companion_state.c —— 状态迁移表。见头文件注释与协议契约 §3。
#include "companion_state.h"

companion_state_t companion_state_handle(companion_state_t state, companion_event_t ev,
                                         companion_actions_t *actions)
{
    companion_actions_t act = 0;
    companion_state_t next = state;

    switch (state) {
    case COMPANION_ST_CONNECTING:
        switch (ev) {
        case COMPANION_EV_CONNECTED:
            next = COMPANION_ST_IDLE;
            break;
        case COMPANION_EV_LOCAL_FAULT:
            // 音频不可用,连上也无法会话:直接进 ERROR 等重试。
            next = COMPANION_ST_ERROR;
            break;
        default:
            break;
        }
        break;

    case COMPANION_ST_IDLE:
        switch (ev) {
        case COMPANION_EV_PTT_DOWN:
            next = COMPANION_ST_LISTENING;
            act = COMPANION_ACT_SEND_LISTEN_START | COMPANION_ACT_UPLINK_START;
            break;
        case COMPANION_EV_TTS_START:
            // 宽容接收:契约中 tts_start 出现在 thinking 之后;服务端若主动播报也接受。
            next = COMPANION_ST_SPEAKING;
            act = COMPANION_ACT_PLAYER_START;
            break;
        case COMPANION_EV_DISCONNECTED:
            next = COMPANION_ST_CONNECTING;
            act = COMPANION_ACT_NET_CONNECT;
            break;
        case COMPANION_EV_LOCAL_FAULT:
            next = COMPANION_ST_ERROR;
            break;
        default:
            break;
        }
        break;

    case COMPANION_ST_LISTENING:
        switch (ev) {
        case COMPANION_EV_PTT_UP:
            next = COMPANION_ST_THINKING;
            act = COMPANION_ACT_UPLINK_STOP | COMPANION_ACT_SEND_LISTEN_STOP;
            break;
        case COMPANION_EV_SERVER_ERROR:
            next = COMPANION_ST_IDLE;
            act = COMPANION_ACT_UPLINK_STOP;
            break;
        case COMPANION_EV_TTS_START:
            // 宽容接收:服务端提前结束收音直接播报。
            next = COMPANION_ST_SPEAKING;
            act = COMPANION_ACT_UPLINK_STOP | COMPANION_ACT_PLAYER_START;
            break;
        case COMPANION_EV_DISCONNECTED:
            next = COMPANION_ST_CONNECTING;
            act = COMPANION_ACT_UPLINK_STOP | COMPANION_ACT_NET_CONNECT;
            break;
        case COMPANION_EV_LOCAL_FAULT:
            next = COMPANION_ST_ERROR;
            act = COMPANION_ACT_UPLINK_STOP;
            break;
        default:
            break;
        }
        break;

    case COMPANION_ST_THINKING:
        switch (ev) {
        case COMPANION_EV_TTS_START:
            next = COMPANION_ST_SPEAKING;
            act = COMPANION_ACT_PLAYER_START;
            break;
        case COMPANION_EV_SERVER_ERROR:
            next = COMPANION_ST_IDLE;
            break;
        case COMPANION_EV_DISCONNECTED:
            next = COMPANION_ST_CONNECTING;
            act = COMPANION_ACT_NET_CONNECT;
            break;
        case COMPANION_EV_LOCAL_FAULT:
            next = COMPANION_ST_ERROR;
            break;
        default:
            // M1 无打断:thinking 阶段的按键事件忽略。
            break;
        }
        break;

    case COMPANION_ST_SPEAKING:
        switch (ev) {
        case COMPANION_EV_TTS_STOP:
            next = COMPANION_ST_IDLE;
            act = COMPANION_ACT_PLAYER_STOP;
            break;
        case COMPANION_EV_SERVER_ERROR:
            next = COMPANION_ST_IDLE;
            act = COMPANION_ACT_PLAYER_STOP;
            break;
        case COMPANION_EV_DISCONNECTED:
            next = COMPANION_ST_CONNECTING;
            act = COMPANION_ACT_PLAYER_STOP | COMPANION_ACT_NET_CONNECT;
            break;
        case COMPANION_EV_LOCAL_FAULT:
            next = COMPANION_ST_ERROR;
            act = COMPANION_ACT_PLAYER_STOP;
            break;
        default:
            // M1 无 barge-in:播报中的按键与重复 tts_start 都忽略。
            break;
        }
        break;

    case COMPANION_ST_ERROR:
        switch (ev) {
        case COMPANION_EV_RETRY:
        case COMPANION_EV_DISCONNECTED:
            next = COMPANION_ST_CONNECTING;
            act = COMPANION_ACT_NET_CONNECT;
            break;
        default:
            break;
        }
        break;

    default:
        break;
    }

    if (actions) *actions = act;
    return next;
}

const char *companion_state_name(companion_state_t state)
{
    switch (state) {
    case COMPANION_ST_CONNECTING: return "CONNECTING";
    case COMPANION_ST_IDLE:       return "IDLE";
    case COMPANION_ST_LISTENING:  return "LISTENING";
    case COMPANION_ST_THINKING:   return "THINKING";
    case COMPANION_ST_SPEAKING:   return "SPEAKING";
    case COMPANION_ST_ERROR:      return "ERROR";
    default:                      return "?";
    }
}
