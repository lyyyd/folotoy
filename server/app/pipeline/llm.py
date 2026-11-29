"""LLM Provider 抽象、OpenAI 兼容客户端、Ark responses 客户端与 Mock 实现。

- DeepSeek / 豆包（火山方舟 OpenAI 兼容 REST）/ 通义千问（阿里百炼）三家
  统一用官方 openai SDK，共用 `_OpenAICompatibleLLM`；
- 豆包另有火山引擎官方 Ark SDK 的 responses API 渠道（`LLM_PROVIDER=doubao_ark`），
  支持 web_search 工具（实时问答，如天气），流式优先、非流式兜底；
- 选择某家但 key 未配置（或 Ark SDK 未安装）时，告警并自动降级为 Mock LLM。
"""

from __future__ import annotations

import asyncio
import logging
from abc import ABC, abstractmethod
from dataclasses import dataclass
from typing import AsyncIterator

from openai import AsyncOpenAI

from app.config import Settings

try:  # 火山引擎官方 Ark SDK（可选依赖，未安装时 doubao_ark 渠道降级 mock）
    from volcenginesdkarkruntime import AsyncArk

    _HAS_ARK_SDK = True
except Exception:
    AsyncArk = None
    _HAS_ARK_SDK = False

logger = logging.getLogger(__name__)

# 幼儿陪伴人格：温柔、简短、口语化，适合 3-6 岁儿童
SYSTEM_PROMPT = (
    "你叫小伴，是一个温柔耐心的幼儿陪伴伙伴，正在和一个3到6岁的小朋友说话。"
    "回答要简短、口语化、充满爱意，一次不超过三句话。"
    "用小朋友能听懂的简单词语，多鼓励、多提问，引导孩子表达。"
    "可以讲简短有趣的小故事、唱儿歌、玩词语游戏。"
    "绝不讲可怕、暴力的内容，不提任何危险行为，不回答超出幼儿理解的问题，"
    "遇到这类问题就温柔地转移到有趣的话题上。"
)


class LLMProvider(ABC):
    """大模型流式对话接口。"""

    @abstractmethod
    def stream_chat(self, messages: list[dict]) -> AsyncIterator[str]:
        """流式生成回复，逐段产出文本增量。"""


class MockLLM(LLMProvider):
    """Mock 实现：流式回显固定的儿童风格回复。"""

    MOCK_REPLY = (
        "好呀！从前有座山，山上住着一只白白的小兔子。"
        "它每天都会竖起长长的耳朵，等一个爱听故事的小朋友。"
        "宝贝，你想和小兔子做朋友吗？"
    )

    async def stream_chat(self, messages: list[dict]) -> AsyncIterator[str]:
        logger.info("MockLLM：流式回显固定回复")
        # 按小段切分模拟流式输出
        step = 6
        for i in range(0, len(self.MOCK_REPLY), step):
            yield self.MOCK_REPLY[i : i + step]
            await asyncio.sleep(0.01)


class _OpenAICompatibleLLM(LLMProvider):
    """OpenAI 兼容 chat completions 流式客户端（DeepSeek / 豆包 / 通义千问共用）。

    底层为官方 openai SDK 的 AsyncOpenAI；API 报错 / 网络失败直接上抛，
    由会话层统一转为 LLM_FAILED。
    """

    def __init__(self, api_key: str, base_url: str, model: str):
        self.base_url = base_url
        self.model = model
        self._client = AsyncOpenAI(api_key=api_key, base_url=base_url, timeout=60.0)

    async def stream_chat(self, messages: list[dict]) -> AsyncIterator[str]:
        stream = await self._client.chat.completions.create(
            model=self.model,
            messages=messages,
            stream=True,
        )
        async for chunk in stream:
            if not chunk.choices:
                # 部分 Provider 会下发 choices 为空的统计尾包
                continue
            content = chunk.choices[0].delta.content
            if content:
                yield content


class _ArkResponsesLLM(LLMProvider):
    """豆包 Ark SDK responses API 客户端（LLM_PROVIDER=doubao_ark）。

    支持 web_search 工具（实时问答，如天气）；流式优先，流式不可用（且尚未
    产出任何增量）时降级为非流式一次性产出。API 报错 / 网络失败直接上抛，
    由会话层统一转为 LLM_FAILED。
    """

    def __init__(self, api_key: str, base_url: str, model: str, web_search: bool):
        self.base_url = base_url
        self.model = model
        self.web_search = web_search
        self._client = AsyncArk(api_key=api_key, base_url=base_url)

    @property
    def _tools(self) -> list[dict] | None:
        # 火山方舟 web_search 工具（SDK 会自动附加 ark-beta-web-search 头）
        return [{"type": "web_search", "max_keyword": 2}] if self.web_search else None

    @staticmethod
    def _split_messages(messages: list[dict]) -> tuple[str | None, list[dict]]:
        """system 消息合并为 responses API 的 instructions，其余作为 input。"""

        instructions = "\n".join(
            m["content"] for m in messages if m.get("role") == "system"
        )
        input_items = [m for m in messages if m.get("role") != "system"]
        return instructions or None, input_items

    @staticmethod
    def _extract_text(response) -> str:
        """从非流式 Response 中提取全部输出文本。"""

        parts: list[str] = []
        for item in getattr(response, "output", None) or []:
            if getattr(item, "type", None) != "message":
                continue
            for content in getattr(item, "content", None) or []:
                text = getattr(content, "text", None)
                if text:
                    parts.append(text)
        return "".join(parts)

    async def stream_chat(self, messages: list[dict]) -> AsyncIterator[str]:
        instructions, input_items = self._split_messages(messages)
        kwargs = dict(
            model=self.model,
            instructions=instructions,
            input=input_items,
            tools=self._tools,
        )
        yielded = False
        try:
            stream = await self._client.responses.create(stream=True, **kwargs)
            async for event in stream:
                # 只取文本增量事件，过滤工具调用 / 生命周期等非文本事件
                if getattr(event, "type", None) != "response.output_text.delta":
                    continue
                delta = getattr(event, "delta", None)
                if delta:
                    yielded = True
                    yield delta
            return
        except Exception:
            if yielded:
                # 已产出部分增量，不能再走非流式兜底（避免文本重复），直接上抛
                raise
            logger.warning("Ark responses 流式调用失败，降级为非流式一次性产出", exc_info=True)

        response = await self._client.responses.create(stream=False, **kwargs)
        text = self._extract_text(response)
        if text:
            yield text


@dataclass(frozen=True)
class _ProviderSpec:
    """一家 OpenAI 兼容 Provider 的接入信息。"""

    display_name: str  # 中文名，用于日志
    base_url: str
    key_field: str     # Settings 中 API key 的字段名
    model_field: str   # Settings 中模型名的字段名（各家均有默认值，可用环境变量覆盖）


# 各家 Provider 的固定接入信息；base_url 为官方 OpenAI 兼容端点
_PROVIDER_SPECS: dict[str, _ProviderSpec] = {
    "deepseek": _ProviderSpec(
        display_name="DeepSeek",
        base_url="https://api.deepseek.com",
        key_field="deepseek_api_key",
        model_field="deepseek_model",
    ),
    "doubao": _ProviderSpec(
        display_name="豆包（火山方舟）",
        base_url="https://ark.cn-beijing.volces.com/api/v3",
        key_field="doubao_api_key",
        model_field="doubao_model",
    ),
    "qwen": _ProviderSpec(
        display_name="通义千问（阿里百炼）",
        base_url="https://dashscope.aliyuncs.com/compatible-mode/v1",
        key_field="qwen_api_key",
        model_field="qwen_model",
    ),
}


# 豆包 Ark SDK（responses API）固定接入信息
_ARK_BASE_URL = "https://ark.cn-beijing.volces.com/api/v3"


def _create_doubao_ark(settings: Settings) -> LLMProvider:
    """创建豆包 Ark SDK responses Provider；缺 key 或 SDK 未安装时降级 mock。"""

    if not _HAS_ARK_SDK:
        logger.warning(
            "LLM_PROVIDER=doubao_ark 但 volcengine-python-sdk[ark] 未安装/导入失败，降级为 MockLLM"
        )
        return MockLLM()
    if not settings.doubao_api_key:
        logger.warning(
            "LLM_PROVIDER=doubao_ark 但未配置 DOUBAO_API_KEY / ARK_API_KEY，降级为 MockLLM"
        )
        return MockLLM()
    if not settings.doubao_ark_model:
        logger.warning("LLM_PROVIDER=doubao_ark 但 DOUBAO_ARK_MODEL 为空，降级为 MockLLM")
        return MockLLM()
    logger.info(
        "使用 豆包（Ark SDK responses） LLM：base_url=%s model=%s web_search=%s",
        _ARK_BASE_URL, settings.doubao_ark_model, settings.doubao_web_search,
    )
    return _ArkResponsesLLM(
        api_key=settings.doubao_api_key,
        base_url=_ARK_BASE_URL,
        model=settings.doubao_ark_model,
        web_search=settings.doubao_web_search,
    )


def create_llm_provider(settings: Settings) -> LLMProvider:
    """按配置创建 LLM Provider。

    选择某家但 key 未配置（豆包 key 可用 DOUBAO_API_KEY 或 ARK_API_KEY）时，
    告警并降级为 MockLLM；未知取值告警并降级为 mock。
    """

    provider = settings.llm_provider
    if provider == "mock":
        return MockLLM()
    if provider == "doubao_ark":
        return _create_doubao_ark(settings)
    spec = _PROVIDER_SPECS.get(provider)
    if spec is None:
        logger.warning("未知 LLM Provider「%s」，降级为 mock", provider)
        return MockLLM()

    api_key = getattr(settings, spec.key_field)
    if not api_key:
        logger.warning(
            "LLM_PROVIDER=%s 但未配置 %s，降级为 MockLLM",
            provider, spec.key_field.upper(),
        )
        return MockLLM()

    model = getattr(settings, spec.model_field)
    if not model:
        logger.warning(
            "LLM_PROVIDER=%s 但 %s 为空，降级为 MockLLM",
            provider, spec.model_field.upper(),
        )
        return MockLLM()

    logger.info("使用 %s LLM：base_url=%s model=%s", spec.display_name, spec.base_url, model)
    return _OpenAICompatibleLLM(api_key=api_key, base_url=spec.base_url, model=model)
