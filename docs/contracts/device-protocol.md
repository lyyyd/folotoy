# 设备与云端通信协议契约

> 版本：v0.1（M1 冻结稿）
> 适用：AI Passport 固件 ↔ 云端 Agent Harness
> 说明：参考小智 WebSocket+Opus 思路，**纯自研**。本文档是设备端与服务端的唯一协议依据，改动需两端同步。

---

## 1. 传输层

- WebSocket，端点：`/ws/device`（生产 `wss://`，开发期 `ws://`）。
- **文本帧**：JSON（UTF-8），承载控制消息；**二进制帧**：承载 Opus 音频，不含任何额外头。
- 鉴权：连接建立后首条消息必须是 `hello`，携带设备令牌。M1 开发期使用固定测试令牌，正式令牌体系在 M3 账号里程碑落地。
- 单设备单连接：同一 `device_id` 新连接建立时，旧连接由服务端主动关闭。

## 2. 音频参数

| 方向 | 编码 | 采样率 | 声道 | 帧长 |
| --- | --- | --- | --- | --- |
| 上行（设备→云） | Opus | 16000 Hz | 单声道 | 60 ms |
| 下行（云→设备） | Opus | 16000 Hz | 单声道 | 60 ms |

- 每个二进制帧 = 一个 Opus 包（960 采样点 @60ms）。
- 上行在 `listen_start` 与 `listen_stop` 之间连续发送；下行在 `tts_start` 与 `tts_stop` 之间连续发送。

## 3. 会话状态机

```
idle ──listen_start──► listening ──listen_stop──► thinking ──► speaking ──tts_stop──► idle
                          │                          │              │
                          └────────── 任意阶段失败：服务端发 error，双方回到 idle ◄──┘
```

- `listening`：设备采集并上行音频。
- `thinking`：服务端执行 ASR → LLM，期间下发 `asr_text` / `llm_text`。
- `speaking`：服务端下行 TTS 音频流。
- `abort`（M2）：播报中被打断，服务端立即停止下行音频并回 `tts_stop`。

## 4. 消息定义

### 4.1 设备 → 云端

**hello**（连接后首条）
```json
{
  "type": "hello",
  "device_id": "aa:bb:cc:dd:ee:ff",
  "token": "dev-token",
  "fw_version": "0.1.0",
  "protocol_version": 1,
  "audio": {"format": "opus", "sample_rate": 16000, "channels": 1, "frame_duration_ms": 60}
}
```

**listen_start**：开始收音。`mode` 取值 `"button"`（按键触发，M1 唯一支持）/ `"wake"`（唤醒词，预留）。
```json
{"type": "listen_start", "mode": "button"}
```

**二进制音频帧**：见 §2。

**listen_stop**：结束收音，服务端进入 thinking。
```json
{"type": "listen_stop"}
```

**abort**（M2）：打断当前播报。
```json
{"type": "abort", "reason": "user_speech"}
```

**command_result**：设备指令执行结果（M2）。
```json
{"type": "command_result", "id": "cmd-123", "ok": true, "error": null}
```

### 4.2 云端 → 设备

**hello**（握手应答）
```json
{
  "type": "hello",
  "session_id": "s-20261012-0001",
  "server_time": 1760271600,
  "audio": {"format": "opus", "sample_rate": 16000, "channels": 1, "frame_duration_ms": 60}
}
```

**asr_text**：语音识别文本。`final=false` 为中间结果，`final=true` 为最终结果。
```json
{"type": "asr_text", "text": "给我讲个故事", "final": true}
```

**llm_text**：大模型生成文本（供屏幕显示，流式追加）。`done=true` 表示本轮生成结束。
```json
{"type": "llm_text", "text": "好呀，从前有座山……", "done": false}
```

**tts_start / tts_stop**：播报开始/结束，两者之间为二进制 Opus 音频帧。
```json
{"type": "tts_start"}
{"type": "tts_stop"}
```

**device_command**（M2）：设备工具调用。`name` ∈ `volume_set`（args: `{"level": 0-100}`）、`brightness_set`（同）、`factory_reset`（无参数，需家长确认流程）。设备执行后回 `command_result`。
```json
{"type": "device_command", "id": "cmd-123", "name": "volume_set", "args": {"level": 70}}
```

**error**：任何阶段失败。
```json
{"type": "error", "code": "LLM_FAILED", "message": "模型服务暂不可用"}
```

## 5. 错误码

| code | 含义 |
| --- | --- |
| `AUTH_FAILED` | 令牌校验失败，随后服务端关闭连接 |
| `PROTOCOL_VERSION_UNSUPPORTED` | 协议版本不支持 |
| `BAD_MESSAGE` | 消息格式非法或状态机不允许 |
| `ASR_FAILED` / `LLM_FAILED` / `TTS_FAILED` | 管线对应环节失败 |
| `INTERNAL_ERROR` | 未分类服务端错误 |

## 6. 连接管理

- 心跳：WebSocket 协议层 ping/pong，服务端每 30 s 发起，两次无响应即断开。
- 空闲超时：连续 10 分钟无 `listen_start`，服务端主动关闭（设备需自动重连）。

## 7. M1 范围冻结

M1 只实现：`hello`、`listen_start(mode=button)`、音频上行、`listen_stop`、`asr_text`、`llm_text`、`tts_start`、音频下行、`tts_stop`、`error`。
`abort`、`device_command`、`command_result`、`wake` 模式在 M2 实现，字段在本版冻结，M1 实现收到后按 `BAD_MESSAGE` 忽略即可。
