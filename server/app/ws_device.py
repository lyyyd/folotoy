"""设备 WebSocket 端点：/ws/device。

握手流程（契约 §1/§4）：连接建立后首条消息必须是 hello，
依次校验协议版本与设备令牌；失败下发对应 error 后关闭连接。
"""

from __future__ import annotations

import asyncio
import logging
import time

from fastapi import APIRouter, WebSocket, WebSocketDisconnect

from app.config import Settings
from app.pipeline.asr import create_asr_provider
from app.pipeline.llm import create_llm_provider
from app.pipeline.tts import create_tts_provider
from app.protocol import (
    PROTOCOL_VERSION,
    AudioParams,
    DeviceHello,
    ErrorCode,
    ErrorMessage,
    ProtocolError,
    ServerHello,
    dumps,
    parse_device_message,
)
from app.session import ConnectionManager, DeviceSession

logger = logging.getLogger(__name__)

router = APIRouter()


async def _fail_handshake(websocket: WebSocket, code: ErrorCode, message: str) -> None:
    """握手失败：下发 error 后关闭连接。"""

    logger.warning("握手失败：%s：%s", code.value, message)
    try:
        await websocket.send_text(dumps(ErrorMessage(code=code, message=message)))
    finally:
        await websocket.close(code=1000)


@router.websocket("/ws/device")
async def device_endpoint(websocket: WebSocket) -> None:
    await websocket.accept()

    settings: Settings = websocket.app.state.settings
    manager: ConnectionManager = websocket.app.state.connection_manager

    # 首条消息必须是 hello（带超时保护）
    try:
        raw = await asyncio.wait_for(
            websocket.receive_text(), timeout=settings.hello_timeout_s
        )
    except (asyncio.TimeoutError, WebSocketDisconnect):
        await _fail_handshake(websocket, ErrorCode.BAD_MESSAGE, "首条消息必须是 hello")
        return

    try:
        message = parse_device_message(raw)
        if not isinstance(message, DeviceHello):
            raise ProtocolError(ErrorCode.BAD_MESSAGE, "首条消息必须是 hello")
    except ProtocolError as exc:
        await _fail_handshake(websocket, exc.code, exc.message)
        return

    # 协议版本校验
    if message.protocol_version != PROTOCOL_VERSION:
        await _fail_handshake(
            websocket,
            ErrorCode.PROTOCOL_VERSION_UNSUPPORTED,
            f"协议版本 {message.protocol_version} 不支持，当前版本 {PROTOCOL_VERSION}",
        )
        return

    # 令牌校验（M1 固定令牌）
    if message.token != settings.device_token:
        await _fail_handshake(websocket, ErrorCode.AUTH_FAILED, "设备令牌校验失败")
        return

    session = DeviceSession(
        websocket=websocket,
        hello=message,
        settings=settings,
        asr=create_asr_provider(settings),
        llm=create_llm_provider(settings),
        tts=create_tts_provider(settings),
        manager=manager,
    )
    # 单设备单连接：同一 device_id 顶掉旧连接
    await manager.register(session)

    # 握手应答（契约 §4.2）
    await websocket.send_text(
        dumps(
            ServerHello(
                session_id=session.session_id,
                server_time=int(time.time()),
                audio=AudioParams(),
            )
        )
    )

    await session.run()
