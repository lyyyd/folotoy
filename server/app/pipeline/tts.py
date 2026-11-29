"""TTS（语音合成）Provider 抽象与 Mock 实现。

Mock 尝试用 opuslib 把生成的 PCM 提示音编码为真实 Opus 帧下行；
若宿主无 libopus（opuslib 导入失败），优雅降级为不产出二进制帧
（会话层仍正常下发 tts_start / tts_stop / llm_text）。
真实 TTS（云 API 或自部署 CosyVoice 等）在 M2+ 落地，本模块仅定义接口。
"""

from __future__ import annotations

import asyncio
import logging
import math
import struct
from abc import ABC, abstractmethod
from typing import AsyncIterator

from app.config import Settings

logger = logging.getLogger(__name__)

# 契约 §2 下行音频参数：Opus / 16kHz / 单声道 / 60ms 帧（960 采样点）
SAMPLE_RATE = 16000
CHANNELS = 1
FRAME_SAMPLES = 960

try:  # opuslib 依赖宿主 libopus，属于可选增强，不在 requirements 中
    import opuslib

    _HAS_OPUSLIB = True
except Exception:  # 导入失败即视为宿主无 libopus
    opuslib = None
    _HAS_OPUSLIB = False


class TTSProvider(ABC):
    """语音合成接口。真实实现需将文本合成为 Opus 帧流。"""

    @abstractmethod
    def synthesize(self, text: str) -> AsyncIterator[bytes]:
        """按 60ms 帧流式产出 Opus 音频包。"""


class MockTTS(TTSProvider):
    """Mock 实现：生成一段柔和的正弦提示音并编码为 Opus 帧。

    无 libopus 时降级为不产出任何二进制帧（available=False）。
    """

    def __init__(self):
        self.available = _HAS_OPUSLIB
        if not self.available:
            logger.info(
                "未检测到 libopus（opuslib 导入失败），Mock TTS 优雅降级："
                "只发 tts_start / tts_stop 与 llm_text，不下发二进制音频帧"
            )

    def _make_encoder(self):
        """每次合成独立创建编码器（Opus 编码器有流状态）。"""

        try:
            return opuslib.Encoder(SAMPLE_RATE, CHANNELS, opuslib.APPLICATION_VOIP)
        except Exception:
            logger.exception("创建 Opus 编码器失败，本轮合成降级为无音频帧")
            return None

    @staticmethod
    def _tone_pcm(frame_index: int) -> bytes:
        """生成一帧 440Hz 正弦提示音 PCM（16-bit 小端，带淡入淡出）。"""

        total_frames = 15  # 约 0.9 秒
        samples = []
        for n in range(FRAME_SAMPLES):
            t = (frame_index * FRAME_SAMPLES + n) / SAMPLE_RATE
            # 首尾各 2 帧线性淡入淡出，避免爆音
            gain = min(1.0, frame_index / 2, (total_frames - 1 - frame_index) / 2)
            value = int(8000 * gain * math.sin(2 * math.pi * 440 * t))
            samples.append(struct.pack("<h", value))
        return b"".join(samples)

    async def synthesize(self, text: str) -> AsyncIterator[bytes]:
        if not self.available:
            return
        encoder = self._make_encoder()
        if encoder is None:
            return
        logger.info("MockTTS：合成提示音 Opus 帧（文本长度 %d）", len(text))
        for i in range(15):
            pcm = self._tone_pcm(i)
            yield encoder.encode(pcm, FRAME_SAMPLES)
            await asyncio.sleep(0.01)


def create_tts_provider(settings: Settings) -> TTSProvider:
    """按配置创建 TTS Provider。M1 仅有 mock；其他取值告警并降级为 mock。"""

    if settings.tts_provider != "mock":
        logger.warning(
            "TTS Provider「%s」尚未实现（M2+），降级为 mock",
            settings.tts_provider,
        )
    return MockTTS()
