// main/companion.h —— 儿童语音陪伴应用入口。
//
// 由 main.c 在 BSP 初始化完成后调用;装配状态机/协议/UI/网络/音频模块,
// 启动应用主循环(事件队列消费)。函数本身不阻塞,主循环在独立任务里运行。
#pragma once

#include <stdbool.h>

#include "esp_err.h"

// 启动应用。audio_ok/battery_ok 为 main.c 里 BSP 初始化结果:
// audio_ok=false 时应用进入 ERROR 态(界面提示,可长按 OK 重试);
// battery_ok=false 时电量区域优雅降级(soc=-1 不显示数字)。
esp_err_t companion_app_start(bool audio_ok, bool battery_ok);
