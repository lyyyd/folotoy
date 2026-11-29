"""协议消息模型与编解码。

严格依据 docs/contracts/device-protocol.md（v0.1 M1 冻结稿）§4/§5 实现。
M2 消息（abort / command_result / device_command / wake 模式）仅建模，
M1 收到后按 BAD_MESSAGE 忽略（契约 §7）。
"""

from __future__ import annotations

import json
import time
from enum import Enum
from itertools import count
from typing import Annotated, Literal, Union

from pydantic import BaseModel, Field, TypeAdapter, ValidationError

# 当前实现的协议版本
PROTOCOL_VERSION = 1


class ErrorCode(str, Enum):
    """契约 §5 错误码。"""

    AUTH_FAILED = "AUTH_FAILED"
    PROTOCOL_VERSION_UNSUPPORTED = "PROTOCOL_VERSION_UNSUPPORTED"
    BAD_MESSAGE = "BAD_MESSAGE"
    ASR_FAILED = "ASR_FAILED"
    LLM_FAILED = "LLM_FAILED"
    TTS_FAILED = "TTS_FAILED"
    INTERNAL_ERROR = "INTERNAL_ERROR"


class ProtocolError(Exception):
    """协议层错误：消息格式非法或状态机不允许。"""

    def __init__(self, code: ErrorCode, message: str):
        super().__init__(message)
        self.code = code
        self.message = message


class AudioParams(BaseModel):
    """音频参数（契约 §2）：Opus / 16kHz / 单声道 / 60ms 帧。"""

    format: str = "opus"
    sample_rate: int = 16000
    channels: int = 1
    frame_duration_ms: int = 60


# ---------------------------------------------------------------------------
# 设备 → 云端（契约 §4.1）
# ---------------------------------------------------------------------------


class DeviceHello(BaseModel):
    """连接后首条握手消息。"""

    type: Literal["hello"]
    device_id: str
    token: str
    fw_version: str = ""
    protocol_version: int
    audio: AudioParams = AudioParams()


class ListenStart(BaseModel):
    """开始收音。mode=button 为 M1 唯一支持；wake 为唤醒词预留（M2）。"""

    type: Literal["listen_start"]
    mode: str = "button"


class ListenStop(BaseModel):
    """结束收音，服务端进入 thinking。"""

    type: Literal["listen_stop"]


class Abort(BaseModel):
    """打断当前播报（M2，M1 收到按 BAD_MESSAGE 忽略）。"""

    type: Literal["abort"]
    reason: str | None = None


class CommandResult(BaseModel):
    """设备指令执行结果（M2，M1 收到按 BAD_MESSAGE 忽略）。"""

    type: Literal["command_result"]
    id: str
    ok: bool
    error: str | None = None


DeviceMessage = Annotated[
    Union[DeviceHello, ListenStart, ListenStop, Abort, CommandResult],
    Field(discriminator="type"),
]

_device_message_adapter = TypeAdapter(DeviceMessage)


def parse_device_message(raw: str) -> DeviceMessage:
    """解析设备上行文本帧，非法时抛出 ProtocolError(BAD_MESSAGE)。"""

    try:
        data = json.loads(raw)
    except json.JSONDecodeError as exc:
        raise ProtocolError(ErrorCode.BAD_MESSAGE, "消息不是合法 JSON") from exc
    if not isinstance(data, dict):
        raise ProtocolError(ErrorCode.BAD_MESSAGE, "消息必须是 JSON 对象")
    try:
        return _device_message_adapter.validate_python(data)
    except ValidationError as exc:
        raise ProtocolError(ErrorCode.BAD_MESSAGE, "消息格式非法或类型不支持") from exc


# ---------------------------------------------------------------------------
# 云端 → 设备（契约 §4.2）
# ---------------------------------------------------------------------------


class ServerHello(BaseModel):
    """握手应答。"""

    type: Literal["hello"] = "hello"
    session_id: str
    server_time: int
    audio: AudioParams = AudioParams()


class AsrText(BaseModel):
    """语音识别文本。final=false 中间结果，final=true 最终结果。"""

    type: Literal["asr_text"] = "asr_text"
    text: str
    final: bool


class LlmText(BaseModel):
    """大模型生成文本（流式追加）。done=true 表示本轮生成结束。"""

    type: Literal["llm_text"] = "llm_text"
    text: str
    done: bool


class TtsStart(BaseModel):
    type: Literal["tts_start"] = "tts_start"


class TtsStop(BaseModel):
    type: Literal["tts_stop"] = "tts_stop"


class ErrorMessage(BaseModel):
    type: Literal["error"] = "error"
    code: ErrorCode
    message: str


def dumps(message: BaseModel) -> str:
    """服务端消息序列化为 JSON 文本帧。"""

    return message.model_dump_json()


_session_seq = count(1)


def new_session_id() -> str:
    """生成形如 s-20261012-0001 的会话 ID。"""

    day = time.strftime("%Y%m%d")
    return f"s-{day}-{next(_session_seq):04d}"
