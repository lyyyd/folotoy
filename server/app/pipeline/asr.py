"""ASR（语音识别）Provider 抽象与 Mock 实现。

真实 ASR（云 API 或自部署 FunASR 等）在 M2+ 落地，本模块仅定义接口。
"""

from __future__ import annotations

import logging
from abc import ABC, abstractmethod
from typing import Sequence

from app.config import Settings

logger = logging.getLogger(__name__)


class ASRProvider(ABC):
    """语音识别接口。真实实现需将 Opus 帧序列转写为中文文本。"""

    @abstractmethod
    async def transcribe(self, frames: Sequence[bytes]) -> str:
        """将一次收音的 Opus 音频帧转写为文本。"""


class MockASR(ASRProvider):
    """Mock 实现：忽略音频内容，固定返回一句儿童口语。"""

    MOCK_TEXT = "给我讲个故事"

    async def transcribe(self, frames: Sequence[bytes]) -> str:
        logger.info("MockASR：收到 %d 个音频帧，返回固定文本「%s」", len(frames), self.MOCK_TEXT)
        return self.MOCK_TEXT


def create_asr_provider(settings: Settings) -> ASRProvider:
    """按配置创建 ASR Provider。M1 仅有 mock；其他取值告警并降级为 mock。"""

    if settings.asr_provider != "mock":
        logger.warning(
            "ASR Provider「%s」尚未实现（M2+），降级为 mock",
            settings.asr_provider,
        )
    return MockASR()
