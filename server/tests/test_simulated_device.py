"""模拟设备端到端测试：走完一整轮语音对话，断言消息顺序与状态语义。

流程（契约 §3/§4）：
    hello → listen_start → 上行若干假 Opus 帧 → listen_stop
    → asr_text(final) → llm_text（流式，done=true 结束） → tts_start → [Opus 帧] → tts_stop
另含：单设备单连接顶掉旧连接（契约 §1）。
"""

from __future__ import annotations

import asyncio
import json
import os

import pytest
import websockets
from websockets.exceptions import ConnectionClosed

from app.pipeline.asr import MockASR
from app.pipeline.llm import MockLLM

from conftest import handshake


async def _run_one_round(ws, frame_count: int = 5) -> list[tuple[str, object]]:
    """跑一轮收音-应答，返回 (消息类型, 载荷) 事件序列（二进制帧类型为 "binary"）。"""

    await ws.send(json.dumps({"type": "listen_start", "mode": "button"}))
    for _ in range(frame_count):
        await ws.send(os.urandom(40))  # 假 Opus 帧（Mock ASR 忽略内容）
    await ws.send(json.dumps({"type": "listen_stop"}))

    events: list[tuple[str, object]] = []
    while True:
        raw = await asyncio.wait_for(ws.recv(), timeout=10)
        if isinstance(raw, bytes):
            events.append(("binary", raw))
            continue
        msg = json.loads(raw)
        events.append((msg["type"], msg))
        if msg["type"] in ("tts_stop", "error"):
            break
    return events


async def test_full_round_mock_pipeline(live_server):
    """完整一轮：断言握手应答、消息顺序、ASR/LLM 内容与二进制帧位置。"""

    async with websockets.connect(live_server) as ws:
        hello = await handshake(ws)
        assert hello["type"] == "hello"
        assert hello["session_id"].startswith("s-")
        assert isinstance(hello["server_time"], int)
        assert hello["audio"] == {
            "format": "opus",
            "sample_rate": 16000,
            "channels": 1,
            "frame_duration_ms": 60,
        }

        events = await _run_one_round(ws, frame_count=5)
        types = [t for t, _ in events]

        # 不应出现 error
        assert "error" not in types

        # 第一条必须是 asr_text 最终结果（MockASR 固定文本）
        assert types[0] == "asr_text"
        asr_msg = events[0][1]
        assert asr_msg["final"] is True
        assert asr_msg["text"] == MockASR.MOCK_TEXT

        # 随后是 llm_text 流：若干 done=false，最后一条 done=true
        llm_msgs = [m for t, m in events if t == "llm_text"]
        assert len(llm_msgs) >= 2
        assert all(m["done"] is False for m in llm_msgs[:-1])
        assert llm_msgs[-1]["done"] is True
        assert "".join(m["text"] for m in llm_msgs) == MockLLM.MOCK_REPLY

        # llm 流结束后依次是 tts_start → [二进制 Opus 帧] → tts_stop
        assert types[-1] == "tts_stop"
        i_tts_start = types.index("tts_start")
        i_tts_stop = types.index("tts_stop")
        assert i_tts_start < i_tts_stop
        last_llm_index = max(i for i, (t, _) in enumerate(events) if t == "llm_text")
        assert i_tts_start == last_llm_index + 1
        for i, (t, _) in enumerate(events):
            if t == "binary":
                assert i_tts_start < i < i_tts_stop, "二进制帧只允许出现在 tts_start/tts_stop 之间"

        # 播报结束回到 idle：可以再开一轮
        events2 = await _run_one_round(ws, frame_count=3)
        assert events2[0][0] == "asr_text"
        assert events2[-1][0] == "tts_stop"


async def test_single_connection_per_device(live_server):
    """同一 device_id 新连接建立时，旧连接被服务端主动关闭（契约 §1）。"""

    device_id = "11:22:33:44:55:66"
    ws_a = await websockets.connect(live_server)
    try:
        hello_a = await handshake(ws_a, device_id=device_id)
        assert hello_a["type"] == "hello"

        async with websockets.connect(live_server) as ws_b:
            hello_b = await handshake(ws_b, device_id=device_id)
            assert hello_b["type"] == "hello"
            # 新会话应有新的 session_id
            assert hello_b["session_id"] != hello_a["session_id"]

            # 旧连接被顶替关闭
            with pytest.raises(ConnectionClosed):
                await asyncio.wait_for(ws_a.recv(), timeout=5)

            # 新连接可正常走完一轮
            events = await _run_one_round(ws_b, frame_count=2)
            assert events[0][0] == "asr_text"
            assert events[-1][0] == "tts_stop"
    finally:
        await ws_a.close()
