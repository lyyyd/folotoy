"""LLM 工厂与 openai SDK 流式调用单测。

覆盖：
- 工厂按 provider 注入正确的 base_url / model（deepseek / doubao / qwen）；
- 豆包 key 的 ARK_API_KEY 别名与优先级（DOUBAO_API_KEY > ARK_API_KEY）；
- 缺 key 降级 MockLLM（三家各一）；unknown provider 降级；
- mock AsyncOpenAI 流式返回，验证逐 chunk 产出、None 过滤与异常上抛。
"""

from __future__ import annotations

from types import SimpleNamespace

import pytest

import app.pipeline.llm as llm_module
from app.config import Settings
from app.pipeline.llm import (
    SYSTEM_PROMPT,
    MockLLM,
    _ArkResponsesLLM,
    _OpenAICompatibleLLM,
    create_llm_provider,
)

# ---------------------------------------------------------------------------
# 工厂：正确注入 base_url / model
# ---------------------------------------------------------------------------


def test_mock_provider_by_default():
    """缺省 LLM_PROVIDER=mock → MockLLM。"""

    assert isinstance(create_llm_provider(Settings(_env_file=None, llm_provider="mock")), MockLLM)


def test_deepseek_factory():
    llm = create_llm_provider(Settings(_env_file=None, llm_provider="deepseek", deepseek_api_key="sk-test"))
    assert isinstance(llm, _OpenAICompatibleLLM)
    assert llm.base_url == "https://api.deepseek.com"
    assert llm.model == "deepseek-chat"  # 默认模型


def test_deepseek_factory_custom_model():
    llm = create_llm_provider(
        Settings(
            llm_provider="deepseek",
            deepseek_api_key="sk-test",
            deepseek_model="deepseek-reasoner",
        )
    )
    assert llm.model == "deepseek-reasoner"


def test_doubao_factory_default_model():
    """豆包 key 已配、model 未配 → 使用默认接入点 doubao-seed-2-1-pro-260915。"""

    llm = create_llm_provider(Settings(_env_file=None, llm_provider="doubao", doubao_api_key="ark-test"))
    assert isinstance(llm, _OpenAICompatibleLLM)
    assert llm.base_url == "https://ark.cn-beijing.volces.com/api/v3"
    assert llm.model == "doubao-seed-2-1-pro-260915"


def test_doubao_factory_custom_model():
    llm = create_llm_provider(
        Settings(
            llm_provider="doubao",
            doubao_api_key="ark-test",
            doubao_model="ep-20261013-abcde",
        )
    )
    assert llm.model == "ep-20261013-abcde"


def test_doubao_key_via_ark_api_key(monkeypatch):
    """豆包 key 支持官方习惯的 ARK_API_KEY 环境变量。"""

    monkeypatch.setenv("ARK_API_KEY", "ark-from-env")
    settings = Settings(_env_file=None, llm_provider="doubao")
    assert settings.doubao_api_key == "ark-from-env"
    llm = create_llm_provider(settings)
    assert isinstance(llm, _OpenAICompatibleLLM)


def test_doubao_key_priority(monkeypatch):
    """DOUBAO_API_KEY 优先于 ARK_API_KEY。"""

    monkeypatch.setenv("DOUBAO_API_KEY", "doubao-wins")
    monkeypatch.setenv("ARK_API_KEY", "ark-loses")
    settings = Settings(_env_file=None)
    assert settings.doubao_api_key == "doubao-wins"


def test_qwen_factory():
    llm = create_llm_provider(Settings(_env_file=None, llm_provider="qwen", qwen_api_key="dashscope-test"))
    assert isinstance(llm, _OpenAICompatibleLLM)
    assert llm.base_url == "https://dashscope.aliyuncs.com/compatible-mode/v1"
    assert llm.model == "qwen-plus"  # 默认模型


def test_qwen_factory_custom_model():
    llm = create_llm_provider(
        Settings(_env_file=None, llm_provider="qwen", qwen_api_key="dashscope-test", qwen_model="qwen-turbo")
    )
    assert llm.model == "qwen-turbo"


# ---------------------------------------------------------------------------
# 工厂：缺 key 降级 mock
# ---------------------------------------------------------------------------


def test_deepseek_missing_key_falls_back():
    llm = create_llm_provider(Settings(_env_file=None, llm_provider="deepseek", deepseek_api_key=None))
    assert isinstance(llm, MockLLM)


def test_doubao_missing_key_falls_back():
    llm = create_llm_provider(Settings(_env_file=None, llm_provider="doubao", doubao_api_key=None))
    assert isinstance(llm, MockLLM)


def test_qwen_missing_key_falls_back():
    llm = create_llm_provider(Settings(_env_file=None, llm_provider="qwen", qwen_api_key=None))
    assert isinstance(llm, MockLLM)


def test_unknown_provider_falls_back():
    llm = create_llm_provider(Settings(_env_file=None, llm_provider="someone-else"))
    assert isinstance(llm, MockLLM)


# ---------------------------------------------------------------------------
# doubao_ark 工厂：注入与降级
# ---------------------------------------------------------------------------


def test_doubao_ark_factory():
    llm = create_llm_provider(Settings(_env_file=None, llm_provider="doubao_ark", doubao_api_key="ark-test"))
    assert isinstance(llm, _ArkResponsesLLM)
    assert llm.base_url == "https://ark.cn-beijing.volces.com/api/v3"
    assert llm.model == "deepseek-v4-1-flash-260910"  # 默认模型（方舟托管 DeepSeek）
    assert llm.web_search is True                     # 默认开启 web_search


def test_doubao_ark_factory_custom_config():
    llm = create_llm_provider(
        Settings(
            _env_file=None,
            llm_provider="doubao_ark",
            doubao_api_key="ark-test",
            doubao_ark_model="ep-20261013-abcde",
            doubao_web_search=False,
        )
    )
    assert llm.model == "ep-20261013-abcde"
    assert llm.web_search is False


def test_doubao_ark_key_via_ark_api_key(monkeypatch):
    """doubao_ark 复用 DOUBAO_API_KEY / ARK_API_KEY 别名机制。"""

    monkeypatch.setenv("ARK_API_KEY", "ark-from-env")
    llm = create_llm_provider(Settings(_env_file=None, llm_provider="doubao_ark"))
    assert isinstance(llm, _ArkResponsesLLM)


def test_doubao_ark_missing_key_falls_back():
    llm = create_llm_provider(Settings(_env_file=None, llm_provider="doubao_ark", doubao_api_key=None))
    assert isinstance(llm, MockLLM)


def test_doubao_ark_sdk_missing_falls_back(monkeypatch):
    """Ark SDK 未安装/导入失败 → 告警降级 mock。"""

    monkeypatch.setattr(llm_module, "_HAS_ARK_SDK", False)
    llm = create_llm_provider(Settings(_env_file=None, llm_provider="doubao_ark", doubao_api_key="ark-test"))
    assert isinstance(llm, MockLLM)


# ---------------------------------------------------------------------------
# doubao_ark 流式 / 非流式兜底（mock Ark client）
# ---------------------------------------------------------------------------


def _make_fake_ark(*, stream_events=None, stream_error=None, final_text="你好宝贝"):
    """构造假的 AsyncArk：responses.create 记录调用参数并按配置返回流式/非流式结果。"""

    calls: list[dict] = []

    class _FakeEventStream:
        def __init__(self):
            self._it = iter(stream_events or [])

        def __aiter__(self):
            return self

        async def __anext__(self):
            try:
                return next(self._it)
            except StopIteration:
                raise StopAsyncIteration

    class _FakeResponses:
        async def create(self, stream, **kwargs):
            calls.append({"stream": stream, **kwargs})
            if stream:
                if stream_error is not None:
                    raise stream_error
                return _FakeEventStream()
            content = SimpleNamespace(type="output_text", text=final_text)
            message = SimpleNamespace(type="message", content=[content])
            return SimpleNamespace(output=[message])

    return SimpleNamespace(responses=_FakeResponses()), calls


def _patch_ark(monkeypatch, fake_client):
    monkeypatch.setattr(llm_module, "AsyncArk", lambda **kwargs: fake_client)


def _delta_event(text: str):
    return SimpleNamespace(type="response.output_text.delta", delta=text)


async def test_ark_stream_chat_yields_deltas(monkeypatch):
    """流式：逐事件产出文本增量，非文本事件被过滤，tools/instructions 正确传入。"""

    events = [
        SimpleNamespace(type="response.created"),          # 生命周期事件
        _delta_event("你好"),
        SimpleNamespace(type="response.web_search_call.searching"),  # 工具事件
        _delta_event("宝贝"),
        _delta_event(None),                                 # 空增量
        SimpleNamespace(type="response.completed"),
    ]
    fake, calls = _make_fake_ark(stream_events=events)
    _patch_ark(monkeypatch, fake)

    llm = _ArkResponsesLLM(api_key="k", base_url="https://x/v3", model="m", web_search=True)
    chunks = [
        c
        async for c in llm.stream_chat(
            [
                {"role": "system", "content": SYSTEM_PROMPT},
                {"role": "user", "content": "北京的天气怎么样？"},
            ]
        )
    ]
    assert chunks == ["你好", "宝贝"]

    assert len(calls) == 1
    call = calls[0]
    assert call["stream"] is True
    assert call["model"] == "m"
    assert call["instructions"] == SYSTEM_PROMPT  # system 消息进入 instructions
    assert call["input"] == [{"role": "user", "content": "北京的天气怎么样？"}]
    assert call["tools"] == [{"type": "web_search", "max_keyword": 2}]


async def test_ark_web_search_off_sends_no_tools(monkeypatch):
    fake, calls = _make_fake_ark(stream_events=[_delta_event("好")])
    _patch_ark(monkeypatch, fake)
    llm = _ArkResponsesLLM(api_key="k", base_url="https://x/v3", model="m", web_search=False)
    _ = [c async for c in llm.stream_chat([{"role": "user", "content": "hi"}])]
    assert calls[0]["tools"] is None


async def test_ark_stream_fallback_to_non_stream(monkeypatch):
    """流式不可用（未产出任何增量即失败）→ 非流式一次性产出，日志说明降级。"""

    fake, calls = _make_fake_ark(stream_error=RuntimeError("流式不可用"), final_text="完整回复")
    _patch_ark(monkeypatch, fake)
    llm = _ArkResponsesLLM(api_key="k", base_url="https://x/v3", model="m", web_search=True)
    chunks = [c async for c in llm.stream_chat([{"role": "user", "content": "hi"}])]
    assert chunks == ["完整回复"]
    assert [c["stream"] for c in calls] == [True, False]


async def test_ark_both_modes_fail_propagates(monkeypatch):
    """流式与非流式都失败 → 异常上抛（由会话层统一转为 LLM_FAILED）。"""

    fake, _ = _make_fake_ark(stream_error=RuntimeError("流式失败"))
    # 非流式也失败
    async def _fail(stream, **kwargs):
        raise RuntimeError("非流式也失败")

    fake.responses.create = _fail
    _patch_ark(monkeypatch, fake)
    llm = _ArkResponsesLLM(api_key="k", base_url="https://x/v3", model="m", web_search=True)
    with pytest.raises(RuntimeError, match="非流式也失败"):
        _ = [c async for c in llm.stream_chat([{"role": "user", "content": "hi"}])]


# ---------------------------------------------------------------------------
# openai SDK 流式调用（mock AsyncOpenAI）
# ---------------------------------------------------------------------------


def _make_fake_client(chunks_content: list):
    """构造一个假的 AsyncOpenAI：chat.completions.create 返回异步 chunk 流。

    chunks_content 元素为文本增量；None 表示 delta.content 为空；
    "EMPTY_CHOICES" 表示 choices 为空的尾包。
    """

    chunks = []
    for item in chunks_content:
        if item == "EMPTY_CHOICES":
            chunks.append(SimpleNamespace(choices=[]))
        else:
            delta = SimpleNamespace(content=item)
            chunks.append(SimpleNamespace(choices=[SimpleNamespace(delta=delta)]))

    class _FakeStream:
        def __init__(self):
            self._it = iter(chunks)

        def __aiter__(self):
            return self

        async def __anext__(self):
            try:
                return next(self._it)
            except StopIteration:
                raise StopAsyncIteration

    class _FakeCompletions:
        async def create(self, model, messages, stream):
            assert stream is True
            return _FakeStream()

    return SimpleNamespace(chat=SimpleNamespace(completions=_FakeCompletions()))


def _patch_openai(monkeypatch, fake_client):
    monkeypatch.setattr(llm_module, "AsyncOpenAI", lambda **kwargs: fake_client)


async def test_stream_chat_yields_deltas(monkeypatch):
    """逐 chunk 产出文本增量；None delta 与空 choices 尾包被过滤。"""

    _patch_openai(monkeypatch, _make_fake_client(["你好", None, "宝贝", "EMPTY_CHOICES", "！"]))
    llm = _OpenAICompatibleLLM(api_key="k", base_url="https://example.com/v1", model="m")
    chunks = [c async for c in llm.stream_chat([{"role": "user", "content": "hi"}])]
    assert chunks == ["你好", "宝贝", "！"]
    assert "".join(chunks) == "你好宝贝！"


async def test_stream_chat_propagates_api_error(monkeypatch):
    """API 报错 / 网络失败 → 异常上抛（由会话层统一转为 LLM_FAILED）。"""

    class _FailingCompletions:
        async def create(self, model, messages, stream):
            raise RuntimeError("模拟网络失败")

    fake = SimpleNamespace(chat=SimpleNamespace(completions=_FailingCompletions()))
    _patch_openai(monkeypatch, fake)
    llm = _OpenAICompatibleLLM(api_key="k", base_url="https://example.com/v1", model="m")
    with pytest.raises(RuntimeError, match="模拟网络失败"):
        _ = [c async for c in llm.stream_chat([{"role": "user", "content": "hi"}])]
