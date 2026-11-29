#!/usr/bin/env python3
"""模拟设备脚本：对真实运行的服务端走完一整轮 mock 对话。

用法（先启动服务端）：
    .venv/bin/python scripts/simulate_device.py
    .venv/bin/python scripts/simulate_device.py --url ws://127.0.0.1:8100/ws/device --frames 20
"""

from __future__ import annotations

import argparse
import asyncio
import json
import os
import sys

import websockets


async def run(url: str, device_id: str, token: str, frames: int) -> bool:
    async with websockets.connect(url) as ws:
        # 1. 握手
        hello = {
            "type": "hello",
            "device_id": device_id,
            "token": token,
            "fw_version": "0.1.0-sim",
            "protocol_version": 1,
            "audio": {"format": "opus", "sample_rate": 16000, "channels": 1, "frame_duration_ms": 60},
        }
        await ws.send(json.dumps(hello))
        reply = json.loads(await ws.recv())
        if reply.get("type") == "error":
            print(f"[设备] 握手被拒：{reply['code']} {reply['message']}")
            return False
        print(f"[设备] 握手成功：session_id={reply['session_id']}")

        # 2. 开始收音并上行假 Opus 帧
        await ws.send(json.dumps({"type": "listen_start", "mode": "button"}))
        print(f"[设备] listen_start，上行 {frames} 个假 Opus 帧……")
        for _ in range(frames):
            await ws.send(os.urandom(40))
            await asyncio.sleep(0.06)  # 模拟 60ms 帧间隔
        await ws.send(json.dumps({"type": "listen_stop"}))
        print("[设备] listen_stop，等待云端应答……")

        # 3. 接收应答直到 tts_stop / error
        binary_frames = 0
        llm_text = ""
        while True:
            raw = await asyncio.wait_for(ws.recv(), timeout=30)
            if isinstance(raw, bytes):
                binary_frames += 1
                continue
            msg = json.loads(raw)
            t = msg.get("type")
            if t == "asr_text":
                print(f"[云端] asr_text(final={msg['final']})：{msg['text']}")
            elif t == "llm_text":
                llm_text += msg["text"]
                if msg["done"]:
                    print(f"[云端] llm_text 完成：{llm_text}")
            elif t == "tts_start":
                print("[云端] tts_start，开始接收下行音频……")
            elif t == "tts_stop":
                print(f"[云端] tts_stop，共收到 {binary_frames} 个 Opus 帧")
                return True
            elif t == "error":
                print(f"[云端] error：{msg['code']} {msg['message']}")
                return False


def main() -> int:
    parser = argparse.ArgumentParser(description="模拟设备端到端对跑脚本")
    parser.add_argument("--url", default="ws://127.0.0.1:8100/ws/device")
    parser.add_argument("--device-id", default="aa:bb:cc:dd:ee:ff")
    parser.add_argument("--token", default="dev-token")
    parser.add_argument("--frames", type=int, default=10)
    args = parser.parse_args()

    try:
        ok = asyncio.run(run(args.url, args.device_id, args.token, args.frames))
    except (OSError, asyncio.TimeoutError) as exc:
        print(f"[设备] 连接/收发失败：{exc}")
        return 1
    print("[设备] 一轮对话完成 ✅" if ok else "[设备] 一轮对话失败 ❌")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
