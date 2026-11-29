# FoloToy 云端服务端（M1 聊天 MVP）

儿童 AI 陪伴系统的云端服务端。本工程是独立 git 仓库，与设备固件（`ai-passport/`）、家长 APP（`app/`）并列，跨端接口以 `../docs/contracts/device-protocol.md`（v0.1 M1 冻结稿）为唯一协议依据。

## 架构

```
设备（ESP32-C3）                云端服务端（本工程）
─────────────                ──────────────────────────────
WebSocket /ws/device  ──►  app/ws_device.py   端点与握手鉴权
  文本帧：JSON 控制消息       app/session.py     会话状态机、单设备单连接、空闲超时
  二进制帧：Opus 音频          app/protocol.py   协议消息模型（契约 §4/§5）
                             app/pipeline/
                               asr.py          ASR 接口 + Mock（真实实现留接口）
                               llm.py          LLM 抽象 + OpenAI 兼容客户端（openai SDK：DeepSeek/豆包/通义千问）+ Ark responses（doubao_ark）+ Mock
                               tts.py          TTS 接口 + Mock（opuslib 可选，缺失即降级）
                             app/config.py     pydantic-settings 配置（.env / 环境变量）
                             app/main.py       FastAPI 入口
```

会话状态机（契约 §3）：`idle → listening → thinking → speaking → idle`；任意管线阶段失败下发 `error` 并回到 `idle`。

一轮对话的服务端流程：`listen_stop` 触发管线 → ASR 产出 `asr_text(final=true)` → LLM 流式产出若干 `llm_text(done=false)` 与一条 `done=true` → `tts_start` → 下行 Opus 二进制帧 → `tts_stop` → 回到 `idle`。

## 配置

复制 `.env.example` 为 `.env` 按需修改（`.env` 已被 git 忽略，请勿提交真实密钥）：

| 变量 | 缺省 | 说明 |
| --- | --- | --- |
| `SERVER_HOST` / `SERVER_PORT` | `127.0.0.1` / `8100` | 监听地址与端口（本机 8000 已被 bee-backend 占用，故默认 8100） |
| `DEVICE_TOKEN` | `dev-token` | M1 固定设备令牌（M3 落地正式令牌体系） |
| `LLM_PROVIDER` | `mock` | `mock` / `deepseek` / `doubao` / `doubao_ark` / `qwen`；选了某家但 key 未配置时自动降级为 mock |
| `DEEPSEEK_API_KEY` / `DEEPSEEK_MODEL` | 空 / `deepseek-chat` | DeepSeek（base_url 固定 `https://api.deepseek.com`） |
| `DOUBAO_API_KEY` / `DOUBAO_MODEL` | 空 / `doubao-seed-2-1-pro-260915` | 豆包·火山方舟 OpenAI 兼容 REST（`provider=doubao`）；key 也可用官方习惯的 `ARK_API_KEY`（`DOUBAO_API_KEY` 优先） |
| `DOUBAO_ARK_MODEL` / `DOUBAO_WEB_SEARCH` | `deepseek-v4-1-flash-260910` / `true` | 豆包·Ark SDK responses API（`provider=doubao_ark`，需 `volcengine-python-sdk[ark]`）；`web_search` 支撑实时问答（如天气），`false` 关闭；key 复用 `DOUBAO_API_KEY` / `ARK_API_KEY` |
| `QWEN_API_KEY` / `QWEN_MODEL` | 空 / `qwen-plus` | 通义千问·阿里百炼（base_url 固定 `https://dashscope.aliyuncs.com/compatible-mode/v1`） |
| `ASR_PROVIDER` / `TTS_PROVIDER` | `mock` | M1 仅有 mock，其他取值告警并降级 |
| `HEARTBEAT_INTERVAL_S` / `HEARTBEAT_TIMEOUT_S` | `30` / `60` | 心跳：每 30s 协议层 ping，两次无响应断开（契约 §6） |
| `IDLE_TIMEOUT_S` | `600` | 连续 10 分钟无 `listen_start` 主动关闭（契约 §6） |
| `HELLO_TIMEOUT_S` | `10` | 连接建立后等待首条 `hello` 的超时 |

豆包有两个渠道：`doubao`（OpenAI 兼容 REST，chat completions）与 `doubao_ark`（火山引擎官方 Ark SDK responses API，支持 `web_search` 实时问答，如"今天天气怎么样"）。两者复用同一份 key（`DOUBAO_API_KEY` / `ARK_API_KEY`），model 配置各自独立（`DOUBAO_MODEL` / `DOUBAO_ARK_MODEL`）。

## 启动

```bash
python3 -m venv .venv          # 要求 Python ≥ 3.10
.venv/bin/pip install -r requirements.txt

# 方式一：uvicorn 直接启动
.venv/bin/uvicorn app.main:app --host 127.0.0.1 --port 8100

# 方式二：读取 .env 中的 SERVER_HOST/PORT 与心跳参数启动
.venv/bin/python -m app.main
```

健康检查：`GET /health` 返回 `{"status": "ok", "online_devices": N}`。

## 测试

```bash
.venv/bin/python -m pytest
```

- `tests/test_protocol.py`：协议层单测——错误令牌、版本不支持、首条非 hello、非法 JSON、状态机违规、M2 消息按 `BAD_MESSAGE` 忽略、空闲超时。
- `tests/test_llm_factory.py`：LLM 工厂与流式单测——各家 Provider 的 base_url/model 注入、`ARK_API_KEY` 别名与优先级、缺 key / Ark SDK 缺失降级 mock、mock openai SDK 与 mock Ark client 验证逐 chunk 流式产出、Ark 流式失败降级非流式与异常上抛。
- `tests/test_simulated_device.py`：模拟设备端到端——用 websockets 客户端对真实拉起的 uvicorn 走完一整轮（hello → listen_start → 假 Opus 帧 → listen_stop → asr_text / llm_text / tts_start / tts_stop），断言消息顺序与内容；另含单设备单连接顶掉旧连接。
- `scripts/simulate_device.py`：手动对跑脚本，先启动服务端再执行 `.venv/bin/python scripts/simulate_device.py`。

## Mock TTS 与 libopus 说明

`opuslib` 不在 requirements 中（可选增强）。Mock TTS 启动时尝试导入 opuslib：

- 宿主有 libopus：生成约 0.9s 的 440Hz PCM 提示音，编码为真实 Opus 帧在 `tts_start`/`tts_stop` 之间下行；
- 宿主无 libopus（如本开发机）：优雅降级——照常下发 `tts_start` / `llm_text` / `tts_stop`，不发二进制帧，日志中说明。

安装方式（可选）：`brew install opus` 后 `.venv/bin/pip install opuslib`。

## M1 范围与后续路线

M1 已实现（契约 §7 冻结范围）：

- `hello` 握手（token 校验、协议版本校验）、握手应答
- `listen_start(mode=button)` / `listen_stop`、二进制 Opus 帧上行透传计数
- `asr_text` / `llm_text`（流式）/ `tts_start` / 音频下行 / `tts_stop` / `error`
- 会话状态机、单设备单连接顶掉旧连接、协议层心跳（30s ping / 两次无响应断开）、10 分钟空闲超时
- LLM Provider 抽象：DeepSeek / 豆包 / 通义千问 OpenAI 兼容流式（openai SDK），另有豆包 Ark SDK responses 渠道（`doubao_ark`，web_search 实时问答，流式优先非流式兜底）；缺 key（或 Ark SDK 未安装）自动降级 Mock
- M2 消息（`abort` / `command_result` / `device_command` / `wake` 模式）按 `BAD_MESSAGE` 忽略，连接保持

明确不做（留接口/留配置，不写实现）：

- 真实 ASR / TTS（云 API 或自部署 FunASR/CosyVoice）——M2+
- `abort` 打断、`device_command` 设备工具调用——M2
- 账号体系、记忆模块、多轮对话历史——M3（当前 LLM 为单轮无记忆调用）

后续路线见 `../docs/requirements.md` §9（M2 设备工具化 → M3 账号与记忆 → M4 APP 作业闭环 …）。

## 协议行为约定（实现侧补充说明）

- 状态机违规（如 idle 中收到 `listen_stop`、listening 中重复 `listen_start`）下发 `error(BAD_MESSAGE)` 并保持当前状态与连接；管线阶段失败（`ASR_FAILED`/`LLM_FAILED`/`TTS_FAILED`）下发 error 后回到 `idle`（契约 §3）。
- 握手失败（非 hello 首包 / 版本不支持 / 令牌错误）下发对应 error 后立即关闭连接。
- `llm_text` 流结束标志为一条 `text=""` 且 `done=true` 的消息；会话 ID 形如 `s-20261012-0001`（日期 + 进程内递增序号，重启后序号回零）。
