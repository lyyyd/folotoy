"""测试公共设施：在本机随机端口拉起真实 uvicorn 服务供 websockets 客户端对跑。"""

from __future__ import annotations

import json
import socket
import sys
import threading
import time
from pathlib import Path

import pytest
import uvicorn

# 保证可以 import app.*（pytest 从 server/ 根目录运行时通常已就绪，此处兜底）
sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from app.config import Settings  # noqa: E402
from app.main import create_app  # noqa: E402

DEFAULT_DEVICE_ID = "aa:bb:cc:dd:ee:ff"
DEFAULT_TOKEN = "dev-token"

# 测试用默认应用：显式禁用 .env，避免用户本地真实配置（如 LLM_PROVIDER=doubao + 真实 key）
# 污染测试，保证端到端用例始终跑在 mock 管线上
_default_app = create_app(Settings(_env_file=None))


class LiveServer:
    """在独立线程中运行的 uvicorn 服务（用于端到端测试）。"""

    def __init__(self, app):
        sock = socket.socket()
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
        sock.close()
        config = uvicorn.Config(app, host="127.0.0.1", port=port, log_level="warning")
        self.server = uvicorn.Server(config)
        self.thread = threading.Thread(target=self.server.run, daemon=True)
        self.ws_url = f"ws://127.0.0.1:{port}/ws/device"

    def start(self) -> None:
        self.thread.start()
        for _ in range(200):
            if self.server.started:
                return
            time.sleep(0.05)
        raise RuntimeError("测试服务器启动超时")

    def stop(self) -> None:
        self.server.should_exit = True
        self.thread.join(timeout=10)


@pytest.fixture()
def live_server():
    """默认配置（mock 管线、dev-token）的实时服务，返回 /ws/device 地址。"""

    server = LiveServer(_default_app)
    server.start()
    yield server.ws_url
    server.stop()


@pytest.fixture()
def live_server_factory():
    """按自定义配置创建实时服务（用于空闲超时等场景）。

    接收 Settings 的字段关键字参数；同样禁用 .env，配置完全由入参决定。
    """

    servers: list[LiveServer] = []

    def make(**settings_kwargs) -> str:
        server = LiveServer(create_app(Settings(_env_file=None, **settings_kwargs)))
        server.start()
        servers.append(server)
        return server.ws_url

    yield make
    for server in servers:
        server.stop()


def hello_payload(
    device_id: str = DEFAULT_DEVICE_ID,
    token: str = DEFAULT_TOKEN,
    protocol_version: int = 1,
) -> str:
    return json.dumps(
        {
            "type": "hello",
            "device_id": device_id,
            "token": token,
            "fw_version": "0.1.0-test",
            "protocol_version": protocol_version,
            "audio": {
                "format": "opus",
                "sample_rate": 16000,
                "channels": 1,
                "frame_duration_ms": 60,
            },
        }
    )


async def handshake(ws, **kwargs) -> dict:
    """发送 hello 并返回服务端握手应答。"""

    await ws.send(hello_payload(**kwargs))
    return json.loads(await ws.recv())
