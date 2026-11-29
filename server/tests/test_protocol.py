"""协议层单测：握手校验、非法消息、状态机约束、M2 消息忽略、空闲超时。

依据 docs/contracts/device-protocol.md §4/§5/§6/§7。
"""

from __future__ import annotations

import asyncio
import json

import pytest
import websockets
from websockets.exceptions import ConnectionClosed

from conftest import handshake, hello_payload


async def _recv_error(ws) -> dict:
    """接收一条消息并断言它是 error。"""

    raw = await asyncio.wait_for(ws.recv(), timeout=5)
    msg = json.loads(raw)
    assert msg["type"] == "error"
    return msg


async def _assert_closed(ws) -> None:
    """断言连接已被服务端关闭。"""

    with pytest.raises(ConnectionClosed):
        await asyncio.wait_for(ws.recv(), timeout=5)


async def test_wrong_token_rejected(live_server):
    """令牌错误 → AUTH_FAILED，随后服务端关闭连接（契约 §5）。"""

    async with websockets.connect(live_server) as ws:
        await ws.send(hello_payload(token="wrong-token"))
        error = await _recv_error(ws)
        assert error["code"] == "AUTH_FAILED"
        await _assert_closed(ws)


async def test_unsupported_protocol_version(live_server):
    """协议版本不支持 → PROTOCOL_VERSION_UNSUPPORTED，随后关闭（契约 §5）。"""

    async with websockets.connect(live_server) as ws:
        await ws.send(hello_payload(protocol_version=2))
        error = await _recv_error(ws)
        assert error["code"] == "PROTOCOL_VERSION_UNSUPPORTED"
        await _assert_closed(ws)


async def test_first_message_must_be_hello(live_server):
    """首条消息不是 hello → BAD_MESSAGE，随后关闭（契约 §1）。"""

    async with websockets.connect(live_server) as ws:
        await ws.send(json.dumps({"type": "listen_start", "mode": "button"}))
        error = await _recv_error(ws)
        assert error["code"] == "BAD_MESSAGE"
        await _assert_closed(ws)


async def test_invalid_json_after_handshake(live_server):
    """握手成功后发非法 JSON → BAD_MESSAGE，连接保持可用。"""

    async with websockets.connect(live_server) as ws:
        hello = await handshake(ws)
        assert hello["type"] == "hello"
        await ws.send("这不是JSON")
        error = await _recv_error(ws)
        assert error["code"] == "BAD_MESSAGE"
        # 连接保持：随后的合法 listen_stop 只会再触发状态机错误而非断连
        await ws.send(json.dumps({"type": "listen_stop"}))
        error2 = await _recv_error(ws)
        assert error2["code"] == "BAD_MESSAGE"


async def test_listen_stop_in_idle_rejected(live_server):
    """idle 状态下 listen_stop → BAD_MESSAGE（状态机不允许，契约 §5）。"""

    async with websockets.connect(live_server) as ws:
        await handshake(ws)
        await ws.send(json.dumps({"type": "listen_stop"}))
        error = await _recv_error(ws)
        assert error["code"] == "BAD_MESSAGE"


async def test_listen_start_while_listening_rejected(live_server):
    """listening 状态下重复 listen_start → BAD_MESSAGE。"""

    async with websockets.connect(live_server) as ws:
        await handshake(ws)
        await ws.send(json.dumps({"type": "listen_start", "mode": "button"}))
        await ws.send(json.dumps({"type": "listen_start", "mode": "button"}))
        error = await _recv_error(ws)
        assert error["code"] == "BAD_MESSAGE"


async def test_wake_mode_reserved(live_server):
    """listen_start mode=wake 为 M2 预留，M1 收到按 BAD_MESSAGE 忽略（契约 §7）。"""

    async with websockets.connect(live_server) as ws:
        await handshake(ws)
        await ws.send(json.dumps({"type": "listen_start", "mode": "wake"}))
        error = await _recv_error(ws)
        assert error["code"] == "BAD_MESSAGE"


async def test_abort_ignored_as_bad_message(live_server):
    """abort 为 M2 消息，M1 收到按 BAD_MESSAGE 忽略且连接保持（契约 §7）。"""

    async with websockets.connect(live_server) as ws:
        await handshake(ws)
        await ws.send(json.dumps({"type": "abort", "reason": "user_speech"}))
        error = await _recv_error(ws)
        assert error["code"] == "BAD_MESSAGE"
        # 连接保持：仍可正常开始一轮收音
        await ws.send(json.dumps({"type": "listen_start", "mode": "button"}))
        await ws.send(json.dumps({"type": "listen_stop"}))
        asr = json.loads(await asyncio.wait_for(ws.recv(), timeout=5))
        assert asr["type"] == "asr_text"


async def test_command_result_ignored_as_bad_message(live_server):
    """command_result 为 M2 消息，M1 收到按 BAD_MESSAGE 忽略（契约 §7）。"""

    async with websockets.connect(live_server) as ws:
        await handshake(ws)
        await ws.send(json.dumps({"type": "command_result", "id": "cmd-1", "ok": True, "error": None}))
        error = await _recv_error(ws)
        assert error["code"] == "BAD_MESSAGE"


async def test_binary_frame_outside_listening_rejected(live_server):
    """非 listening 状态收到二进制音频帧 → BAD_MESSAGE。"""

    async with websockets.connect(live_server) as ws:
        await handshake(ws)
        await ws.send(b"\x00\x01\x02\x03")
        error = await _recv_error(ws)
        assert error["code"] == "BAD_MESSAGE"


async def test_idle_timeout_closes_connection(live_server_factory):
    """连续无 listen_start 达到空闲超时，服务端主动关闭（契约 §6）。"""

    url = live_server_factory(idle_timeout_s=0.3)
    async with websockets.connect(url) as ws:
        hello = await handshake(ws)
        assert hello["type"] == "hello"
        await _assert_closed(ws)
