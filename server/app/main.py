"""FastAPI 应用入口。

启动方式：
    uvicorn app.main:app --host 127.0.0.1 --port 8100
或：
    python -m app.main   # 读取 .env / 环境变量中的 SERVER_HOST / SERVER_PORT
"""

from __future__ import annotations

import logging

import uvicorn
from fastapi import FastAPI

from app.config import Settings
from app.session import ConnectionManager
from app.ws_device import router as ws_device_router

logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s %(levelname)s [%(name)s] %(message)s",
)


def create_app(settings: Settings | None = None) -> FastAPI:
    app = FastAPI(title="FoloToy 云端服务端（M1 聊天 MVP）")
    app.state.settings = settings or Settings()
    app.state.connection_manager = ConnectionManager()
    app.include_router(ws_device_router)

    @app.get("/health")
    async def health() -> dict:
        return {"status": "ok", "online_devices": app.state.connection_manager.online_count}

    return app


app = create_app()


def main() -> None:
    settings = Settings()
    uvicorn.run(
        "app.main:app",
        host=settings.server_host,
        port=settings.server_port,
        # 心跳（契约 §6）：WebSocket 协议层 ping/pong，每 30s 发起，两次无响应断开
        ws_ping_interval=settings.heartbeat_interval_s,
        ws_ping_timeout=settings.heartbeat_timeout_s,
    )


if __name__ == "__main__":
    main()
