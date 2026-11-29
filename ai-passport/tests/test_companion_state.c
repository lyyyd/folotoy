// tests/test_companion_state.c —— 状态机宿主测试:合法/非法迁移全覆盖。
#include <assert.h>
#include <stdio.h>

#include "companion_state.h"

static companion_state_t step(companion_state_t st, companion_event_t ev,
                              companion_actions_t *act)
{
    *act = 0xFFFFFFFFu; // 确保 handle 总是重写 actions
    return companion_state_handle(st, ev, act);
}

int main(void)
{
    companion_actions_t act;

    // ---- 主流程:连接 → 按键说话 → 思考 → 播报 → 回空闲(契约 §3)----
    assert(step(COMPANION_ST_CONNECTING, COMPANION_EV_CONNECTED, &act) == COMPANION_ST_IDLE);
    assert(act == 0);

    assert(step(COMPANION_ST_IDLE, COMPANION_EV_PTT_DOWN, &act) == COMPANION_ST_LISTENING);
    assert(act == (COMPANION_ACT_SEND_LISTEN_START | COMPANION_ACT_UPLINK_START));

    assert(step(COMPANION_ST_LISTENING, COMPANION_EV_PTT_UP, &act) == COMPANION_ST_THINKING);
    assert(act == (COMPANION_ACT_UPLINK_STOP | COMPANION_ACT_SEND_LISTEN_STOP));

    assert(step(COMPANION_ST_THINKING, COMPANION_EV_TTS_START, &act) == COMPANION_ST_SPEAKING);
    assert(act == COMPANION_ACT_PLAYER_START);

    assert(step(COMPANION_ST_SPEAKING, COMPANION_EV_TTS_STOP, &act) == COMPANION_ST_IDLE);
    assert(act == COMPANION_ACT_PLAYER_STOP);

    // ---- 服务端 error:任何阶段回 IDLE(契约 §3)----
    assert(step(COMPANION_ST_LISTENING, COMPANION_EV_SERVER_ERROR, &act) == COMPANION_ST_IDLE);
    assert(act == COMPANION_ACT_UPLINK_STOP);
    assert(step(COMPANION_ST_THINKING, COMPANION_EV_SERVER_ERROR, &act) == COMPANION_ST_IDLE);
    assert(act == 0);
    assert(step(COMPANION_ST_SPEAKING, COMPANION_EV_SERVER_ERROR, &act) == COMPANION_ST_IDLE);
    assert(act == COMPANION_ACT_PLAYER_STOP);
    assert(step(COMPANION_ST_IDLE, COMPANION_EV_SERVER_ERROR, &act) == COMPANION_ST_IDLE);
    assert(act == 0);

    // ---- 断线:任何会话状态回 CONNECTING 并发起重连 ----
    assert(step(COMPANION_ST_IDLE, COMPANION_EV_DISCONNECTED, &act) == COMPANION_ST_CONNECTING);
    assert(act == COMPANION_ACT_NET_CONNECT);
    assert(step(COMPANION_ST_LISTENING, COMPANION_EV_DISCONNECTED, &act) == COMPANION_ST_CONNECTING);
    assert(act == (COMPANION_ACT_UPLINK_STOP | COMPANION_ACT_NET_CONNECT));
    assert(step(COMPANION_ST_THINKING, COMPANION_EV_DISCONNECTED, &act) == COMPANION_ST_CONNECTING);
    assert(act == COMPANION_ACT_NET_CONNECT);
    assert(step(COMPANION_ST_SPEAKING, COMPANION_EV_DISCONNECTED, &act) == COMPANION_ST_CONNECTING);
    assert(act == (COMPANION_ACT_PLAYER_STOP | COMPANION_ACT_NET_CONNECT));
    assert(step(COMPANION_ST_ERROR, COMPANION_EV_DISCONNECTED, &act) == COMPANION_ST_CONNECTING);
    assert(act == COMPANION_ACT_NET_CONNECT);

    // ---- 本地故障 ----
    assert(step(COMPANION_ST_IDLE, COMPANION_EV_LOCAL_FAULT, &act) == COMPANION_ST_ERROR);
    assert(act == 0);
    assert(step(COMPANION_ST_LISTENING, COMPANION_EV_LOCAL_FAULT, &act) == COMPANION_ST_ERROR);
    assert(act == COMPANION_ACT_UPLINK_STOP);
    assert(step(COMPANION_ST_SPEAKING, COMPANION_EV_LOCAL_FAULT, &act) == COMPANION_ST_ERROR);
    assert(act == COMPANION_ACT_PLAYER_STOP);
    assert(step(COMPANION_ST_CONNECTING, COMPANION_EV_LOCAL_FAULT, &act) == COMPANION_ST_ERROR);
    assert(act == 0);

    // ---- ERROR 恢复:仅 RETRY(或断线)可离开 ----
    assert(step(COMPANION_ST_ERROR, COMPANION_EV_RETRY, &act) == COMPANION_ST_CONNECTING);
    assert(act == COMPANION_ACT_NET_CONNECT);
    assert(step(COMPANION_ST_ERROR, COMPANION_EV_CONNECTED, &act) == COMPANION_ST_ERROR);
    assert(act == 0);
    assert(step(COMPANION_ST_ERROR, COMPANION_EV_PTT_DOWN, &act) == COMPANION_ST_ERROR);
    assert(act == 0);

    // ---- 非法/无意义事件:一律忽略 ----
    assert(step(COMPANION_ST_IDLE, COMPANION_EV_PTT_UP, &act) == COMPANION_ST_IDLE);
    assert(act == 0);
    assert(step(COMPANION_ST_IDLE, COMPANION_EV_TTS_STOP, &act) == COMPANION_ST_IDLE);
    assert(act == 0);
    assert(step(COMPANION_ST_CONNECTING, COMPANION_EV_PTT_DOWN, &act) == COMPANION_ST_CONNECTING);
    assert(act == 0);
    assert(step(COMPANION_ST_CONNECTING, COMPANION_EV_TTS_START, &act) == COMPANION_ST_CONNECTING);
    assert(act == 0);
    assert(step(COMPANION_ST_THINKING, COMPANION_EV_PTT_DOWN, &act) == COMPANION_ST_THINKING);
    assert(act == 0);
    assert(step(COMPANION_ST_SPEAKING, COMPANION_EV_PTT_DOWN, &act) == COMPANION_ST_SPEAKING);
    assert(act == 0); // M1 无 barge-in
    assert(step(COMPANION_ST_SPEAKING, COMPANION_EV_TTS_START, &act) == COMPANION_ST_SPEAKING);
    assert(act == 0); // 重复 tts_start 容忍
    assert(step(COMPANION_ST_LISTENING, COMPANION_EV_PTT_DOWN, &act) == COMPANION_ST_LISTENING);
    assert(act == 0); // 重复按下(按键回弹)不产生第二个 listen_start

    // ---- 宽容接收:IDLE 直接收到 tts_start;LISTENING 中收到 tts_start ----
    assert(step(COMPANION_ST_IDLE, COMPANION_EV_TTS_START, &act) == COMPANION_ST_SPEAKING);
    assert(act == COMPANION_ACT_PLAYER_START);
    assert(step(COMPANION_ST_LISTENING, COMPANION_EV_TTS_START, &act) == COMPANION_ST_SPEAKING);
    assert(act == (COMPANION_ACT_UPLINK_STOP | COMPANION_ACT_PLAYER_START));

    // actions 输出参数可空
    assert(companion_state_handle(COMPANION_ST_IDLE, COMPANION_EV_PTT_DOWN, NULL) ==
           COMPANION_ST_LISTENING);

    // 状态名稳定(日志依赖)
    assert(companion_state_name(COMPANION_ST_CONNECTING)[0] == 'C');
    assert(companion_state_name(COMPANION_ST_ERROR)[0] == 'E');

    printf("test_companion_state: OK\n");
    return 0;
}
