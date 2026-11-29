"""设备会话：会话状态机、消息分发、管线编排、空闲超时与单设备单连接管理。

状态机（契约 §3）：
    idle ──listen_start──► listening ──listen_stop──► thinking ──► speaking ──tts_stop──► idle
任意管线阶段失败：服务端发 error，双方回到 idle。
"""

from __future__ import annotations

import asyncio
import logging
from enum import Enum

from fastapi import WebSocket, WebSocketDisconnect
from starlette.websockets import WebSocketState

from app.config import Settings
from app.pipeline.asr import ASRProvider
from app.pipeline.llm import LLMProvider, SYSTEM_PROMPT
from app.pipeline.tts import TTSProvider
from app.protocol import (
    Abort,
    AsrText,
    CommandResult,
    DeviceHello,
    ErrorCode,
    ErrorMessage,
    ListenStart,
    ListenStop,
    LlmText,
    ProtocolError,
    TtsStart,
    TtsStop,
    dumps,
    new_session_id,
    parse_device_message,
)

logger = logging.getLogger(__name__)


class SessionState(str, Enum):
    """契约 §3 会话状态。"""

    IDLE = "idle"
    LISTENING = "listening"
    THINKING = "thinking"
    SPEAKING = "speaking"


class DeviceSession:
    """一台设备的一条 WebSocket 连接及其会话状态。"""

    def __init__(
        self,
        websocket: WebSocket,
        hello: DeviceHello,
        settings: Settings,
        asr: ASRProvider,
        llm: LLMProvider,
        tts: TTSProvider,
        manager: "ConnectionManager",
    ):
        self.websocket = websocket
        self.device_id = hello.device_id
        self.fw_version = hello.fw_version
        self.session_id = new_session_id()
        self.settings = settings
        self.asr = asr
        self.llm = llm
        self.tts = tts
        self.manager = manager

        self.state = SessionState.IDLE
        self.audio_frames: list[bytes] = []  # 本轮收音上行的 Opus 帧
        self.total_audio_frames = 0          # 连接累计帧数（透传计数）
        self.total_audio_bytes = 0

        self._pipeline_task: asyncio.Task | None = None
        self._watchdog_task: asyncio.Task | None = None
        self._idle_event = asyncio.Event()
        self._closed = False

    # ------------------------------------------------------------------
    # 主循环
    # ------------------------------------------------------------------

    async def run(self) -> None:
        """收包主循环：文本帧走消息分发，二进制帧走音频计数。"""

        self._watchdog_task = asyncio.create_task(self._idle_watchdog())
        logger.info(
            "会话开始：session_id=%s device_id=%s fw=%s",
            self.session_id, self.device_id, self.fw_version,
        )
        try:
            while True:
                message = await self.websocket.receive()
                if message["type"] == "websocket.disconnect":
                    break
                text = message.get("text")
                if text is not None:
                    await self._handle_text(text)
                    continue
                data = message.get("bytes")
                if data is not None:
                    await self._handle_binary(data)
        except WebSocketDisconnect:
            pass
        except Exception:
            logger.exception("会话 %s 收包循环异常", self.session_id)
        finally:
            await self._cleanup()

    # ------------------------------------------------------------------
    # 消息分发
    # ------------------------------------------------------------------

    async def _handle_text(self, raw: str) -> None:
        try:
            message = parse_device_message(raw)
        except ProtocolError as exc:
            await self.send_error(exc.code, exc.message)
            return

        if isinstance(message, ListenStart):
            await self._on_listen_start(message)
        elif isinstance(message, ListenStop):
            await self._on_listen_stop()
        elif isinstance(message, (Abort, CommandResult, DeviceHello)):
            # M2 预留消息（abort / command_result）与重复 hello：按 BAD_MESSAGE 忽略（契约 §7）
            await self.send_error(
                ErrorCode.BAD_MESSAGE, f"M1 暂不支持的消息类型：{message.type}"
            )
        else:  # 理论不可达（TypeAdapter 已过滤未知类型）
            await self.send_error(ErrorCode.BAD_MESSAGE, "未知消息类型")

    async def _handle_binary(self, data: bytes) -> None:
        if self.state is not SessionState.LISTENING:
            await self.send_error(
                ErrorCode.BAD_MESSAGE, f"当前状态 {self.state.value} 不允许发送音频帧"
            )
            return
        self.audio_frames.append(data)
        self.total_audio_frames += 1
        self.total_audio_bytes += len(data)

    async def _on_listen_start(self, message: ListenStart) -> None:
        if message.mode != "button":
            # wake 唤醒词模式为 M2 预留
            await self.send_error(
                ErrorCode.BAD_MESSAGE, f"M1 暂不支持 listen_start mode={message.mode}"
            )
            return
        if self.state is not SessionState.IDLE:
            await self.send_error(
                ErrorCode.BAD_MESSAGE, f"当前状态 {self.state.value} 不允许 listen_start"
            )
            return
        self.state = SessionState.LISTENING
        self.audio_frames = []
        self._idle_event.set()  # 重置空闲超时计时
        logger.info("会话 %s：idle → listening（mode=button）", self.session_id)

    async def _on_listen_stop(self) -> None:
        if self.state is not SessionState.LISTENING:
            await self.send_error(
                ErrorCode.BAD_MESSAGE, f"当前状态 {self.state.value} 不允许 listen_stop"
            )
            return
        frames = self.audio_frames
        self.audio_frames = []
        logger.info(
            "会话 %s：listening → thinking（本轮上行 %d 帧）", self.session_id, len(frames)
        )
        self._pipeline_task = asyncio.create_task(self._run_pipeline(frames))

    # ------------------------------------------------------------------
    # 管线编排：thinking → speaking → idle（契约 §3）
    # ------------------------------------------------------------------

    async def _run_pipeline(self, frames: list[bytes]) -> None:
        try:
            self.state = SessionState.THINKING

            # ASR
            try:
                text = await self.asr.transcribe(frames)
            except Exception as exc:
                logger.exception("会话 %s：ASR 失败", self.session_id)
                await self._fail(ErrorCode.ASR_FAILED, f"语音识别失败：{exc}")
                return
            await self.send_json(AsrText(text=text, final=True))

            # LLM（流式）
            messages = [
                {"role": "system", "content": SYSTEM_PROMPT},
                {"role": "user", "content": text},
            ]
            reply_parts: list[str] = []
            try:
                async for chunk in self.llm.stream_chat(messages):
                    reply_parts.append(chunk)
                    await self.send_json(LlmText(text=chunk, done=False))
            except Exception as exc:
                logger.exception("会话 %s：LLM 失败", self.session_id)
                await self._fail(ErrorCode.LLM_FAILED, "模型服务暂不可用")
                return
            await self.send_json(LlmText(text="", done=True))
            reply = "".join(reply_parts)

            # TTS
            self.state = SessionState.SPEAKING
            logger.info("会话 %s：thinking → speaking", self.session_id)
            await self.send_json(TtsStart())
            frame_count = 0
            try:
                async for frame in self.tts.synthesize(reply):
                    await self.websocket.send_bytes(frame)
                    frame_count += 1
            except Exception as exc:
                logger.exception("会话 %s：TTS 失败", self.session_id)
                await self._fail(ErrorCode.TTS_FAILED, f"语音合成失败：{exc}")
                return
            await self.send_json(TtsStop())
            logger.info(
                "会话 %s：speaking → idle（下行 %d 个 Opus 帧）", self.session_id, frame_count
            )
            self.state = SessionState.IDLE
        except asyncio.CancelledError:
            # 连接关闭导致管线被取消，无需再发 error
            raise
        except Exception as exc:
            logger.exception("会话 %s：管线未分类异常", self.session_id)
            await self._fail(ErrorCode.INTERNAL_ERROR, f"服务端内部错误：{exc}")

    async def _fail(self, code: ErrorCode, message: str) -> None:
        """管线失败：发 error 并回到 idle（契约 §3）。"""

        await self.send_error(code, message)
        self.state = SessionState.IDLE

    # ------------------------------------------------------------------
    # 发送与关闭
    # ------------------------------------------------------------------

    async def send_json(self, message) -> None:
        if not self._closed:
            await self.websocket.send_text(dumps(message))

    async def send_error(self, code: ErrorCode, message: str) -> None:
        logger.warning("会话 %s：下发错误 %s：%s", self.session_id, code.value, message)
        try:
            await self.send_json(ErrorMessage(code=code, message=message))
        except Exception:
            logger.debug("会话 %s：错误消息下发失败（连接可能已断开）", self.session_id)

    async def close(self, code: int = 1000, reason: str = "") -> None:
        """主动关闭连接（顶替旧连接 / 空闲超时）。幂等，可安全重复调用。"""

        if self._closed:
            return
        self._closed = True
        if self._pipeline_task is not None:
            self._pipeline_task.cancel()
        try:
            if self.websocket.application_state is WebSocketState.CONNECTED:
                await self.websocket.close(code=code, reason=reason)
        except Exception:
            logger.debug("会话 %s：关闭连接时出现异常（对端可能已断开）", self.session_id)

    # ------------------------------------------------------------------
    # 空闲超时（契约 §6：连续 10 分钟无 listen_start 主动关闭）
    # ------------------------------------------------------------------

    async def _idle_watchdog(self) -> None:
        try:
            while not self._closed:
                try:
                    await asyncio.wait_for(
                        self._idle_event.wait(), timeout=self.settings.idle_timeout_s
                    )
                    self._idle_event.clear()
                except asyncio.TimeoutError:
                    logger.info(
                        "会话 %s：连续 %.0f 秒无 listen_start，空闲超时主动关闭",
                        self.session_id, self.settings.idle_timeout_s,
                    )
                    await self.close(code=1000, reason="空闲超时")
                    return
        except asyncio.CancelledError:
            pass

    async def _cleanup(self) -> None:
        self._closed = True
        if self._watchdog_task is not None:
            self._watchdog_task.cancel()
        if self._pipeline_task is not None:
            self._pipeline_task.cancel()
        await self.manager.unregister(self)
        logger.info(
            "会话结束：session_id=%s device_id=%s 累计上行 %d 帧 / %d 字节",
            self.session_id, self.device_id, self.total_audio_frames, self.total_audio_bytes,
        )


class ConnectionManager:
    """单设备单连接管理：同一 device_id 新连接建立时顶掉旧连接（契约 §1）。"""

    def __init__(self):
        self._sessions: dict[str, DeviceSession] = {}
        self._lock = asyncio.Lock()

    async def register(self, session: DeviceSession) -> None:
        async with self._lock:
            old = self._sessions.get(session.device_id)
            if old is not None:
                logger.info(
                    "设备 %s 新连接建立，顶替旧会话 %s", session.device_id, old.session_id
                )
                await old.close(code=1000, reason="新连接建立，旧连接被顶替")
            self._sessions[session.device_id] = session

    async def unregister(self, session: DeviceSession) -> None:
        async with self._lock:
            # 仅当登记的仍是本会话时才移除，避免顶掉新连接
            if self._sessions.get(session.device_id) is session:
                del self._sessions[session.device_id]

    @property
    def online_count(self) -> int:
        return len(self._sessions)
