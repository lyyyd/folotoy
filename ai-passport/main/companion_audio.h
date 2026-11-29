// main/companion_audio.h —— Opus 音频上行/下行。
//
// 音频参数(契约 §2,两端一致):Opus 16kHz 单声道 60ms 帧;
// 上行 32kbps / complexity 0(参考 docs/reference/shinku-chen 两篇实测:
// C3 无 PSRAM 上 complexity 0 是刻意选择,编码任务用 24KB 静态栈)。
//
// 上行任务:bsp_audio_read(960 采样=1920B)→ Opus 编码 → WS 二进制帧。
// 下行:WS 二进制帧 → 环形队列(40 帧 × ≤512B,约 2.4s 抖动缓冲)→
// Opus 解码 → bsp_audio_write;欠载补静音帧保持 I2S 连续。
//
// 编解码用 espressif/esp_audio_codec 的直接 API(esp_opus_enc_*/esp_opus_dec_*),
// 编解码器句柄常驻不反复开关,避免无 PSRAM 上的堆碎片。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define COMPANION_AUDIO_SAMPLE_RATE 16000
#define COMPANION_AUDIO_BITS        16
#define COMPANION_AUDIO_CHANNELS    1
#define COMPANION_AUDIO_FRAME_MS    60
#define COMPANION_AUDIO_FRAME_SAMPLES 960
#define COMPANION_AUDIO_PCM_BYTES   1920 // 960 × 16bit
#define COMPANION_AUDIO_OPUS_CAP    512  // 单 Opus 包上限(32kbps×60ms≈240B,留足)
#define COMPANION_AUDIO_RX_FRAMES   20 // 下行缓冲 20 帧(1.2s 抖动容忍);BSS 减半省 10KB 给堆

// 本地音频故障回调(上行读/编码连续失败):在音频任务上下文调用,
// 实现里只能做入队级操作。
typedef void (*companion_audio_fault_cb_t)(void *user);

// 初始化:设置 PCM 格式 16k/16bit/单声道,创建 Opus 编解码器与收发任务。
// 之前必须已成功 bsp_audio_init()。fault_cb 可 NULL。幂等:ERROR 重试可重复调用。
esp_err_t companion_audio_init(companion_audio_fault_cb_t fault_cb, void *user);

// 上行开关(幂等)。start 后立即开始读麦;stop 最多延迟一帧(60ms)生效。
void companion_audio_uplink_start(void);
void companion_audio_uplink_stop(void);
bool companion_audio_uplink_active(void);

// 播报开关(幂等)。start 清空环形队列并复位解码器;stop 停止写喇叭。
void companion_audio_player_start(void);
void companion_audio_player_stop(void);

// WS 二进制帧入口:在 WS 客户端任务上下文调用,仅拷贝入队,绝不阻塞。
// 播放器未激活时收到的帧直接丢弃(记数),队列满时丢弃新帧。
void companion_audio_rx_push(const uint8_t *data, size_t len);

// 本地音量 0..100。
void companion_audio_set_volume(uint8_t percent);
uint8_t companion_audio_volume(void);
