// main/companion_ui.h —— 儿童语音陪伴界面(全新设计,不沿用 demo 外壳)。
//
// 240×320 竖屏,布局:
//   ┌──────────────────────────┐
//   │ ● 状态文本      音量 电量 │  顶部状态栏(30px)
//   │         ( 小脸 )         │  中部表情区(限高 134px ≈ 42% 屏高):
//   │                          │  圆脸+双眼+嘴,随会话状态播放眨眼/转眼/开合动画
//   │        状态提示语         │
//   │ ┌──────────────────────┐ │
//   │ │ 你:……               │ │  底部滚动文本区(120px,16px 字 ≥5 行)
//   │ │ 伴:……(流式)         │ │
//   │ └──────────────────────┘ │
//   └──────────────────────────┘
// 配网门户设置页隐藏小脸,文本区上移铺满(引导文本完整可见)。
//
// 线程约束:本模块所有函数都必须在持有 bsp_lvgl_lock() 的上下文中调用。
#pragma once

#include <stdbool.h>

#include "companion_state.h"
#include "esp_err.h"

// 连接指示灯语义(顶部状态栏左侧圆点)。
typedef enum {
    COMPANION_UI_CONN_OFF = 0, // 灰:未连接(启动/退避重连中)
    COMPANION_UI_CONN_ON,      // 绿:已连接
    COMPANION_UI_CONN_FAIL,   // 红:连接失败/断开
    COMPANION_UI_CONN_SETUP,  // 灰:配网门户模式(AP 热点等待配置)
} companion_ui_conn_t;

// 创建整个界面并加载屏幕。失败返回错误码(内存不足等),不阻塞启动。
esp_err_t companion_ui_init(void);

// 更新连接指示灯与状态文本。
void companion_ui_set_connection(companion_ui_conn_t conn);

// 电量百分比;soc < 0 时不显示数字(优雅降级)。
void companion_ui_set_battery(int soc);

// 本地音量 0..100 显示。
void companion_ui_set_volume(int percent);

// 切换表情与状态提示语(驱动眨眼/转眼/嘴巴开合动画)。
void companion_ui_set_face(companion_state_t state);

// ASR 文本:"你:"行。final=false 刷新该行;final=true 落定换行。
void companion_ui_set_asr(const char *text, bool final);

// LLM 流式文本:追加到"伴:"行;done=true 落定换行。新一轮首块自动换行起行。
void companion_ui_append_llm(const char *text, bool done);

// 状态栏旁的即时提示(覆盖状态提示语区域之外的临时信息,如错误码)。
void companion_ui_set_hint(const char *text);

// 配网门户设置页:灰点+"配网模式",隐藏小脸让位文本,引导(热点名/地址/步骤)
// 上移铺满文本区,完整可见、自动换行。门户不进不出(保存后重启),不恢复会话界面。
void companion_ui_show_setup(const char *ap_ssid, const char *ip);
