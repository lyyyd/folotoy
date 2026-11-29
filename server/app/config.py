"""服务端配置（pydantic-settings，支持 .env 与环境变量）。"""

from pydantic import AliasChoices, Field
from pydantic_settings import BaseSettings, SettingsConfigDict


class Settings(BaseSettings):
    """服务端运行配置。

    所有字段均可通过同名大写环境变量或 .env 文件覆盖，
    例如 SERVER_HOST、DEVICE_TOKEN、LLM_PROVIDER、DEEPSEEK_API_KEY。
    """

    model_config = SettingsConfigDict(
        env_file=".env",
        env_file_encoding="utf-8",
        extra="ignore",
        populate_by_name=True,
    )

    # 监听地址与端口
    server_host: str = "127.0.0.1"
    server_port: int = 8100

    # 设备令牌（M1 开发期固定令牌，正式令牌体系在 M3 落地）
    device_token: str = "dev-token"

    # LLM Provider：mock / deepseek / doubao / doubao_ark / qwen
    # 选择某家但 key 未配置时，自动降级为 mock
    llm_provider: str = "mock"

    # DeepSeek（base_url=https://api.deepseek.com）
    deepseek_api_key: str | None = None
    deepseek_model: str = "deepseek-chat"

    # 豆包 / 火山方舟（base_url=https://ark.cn-beijing.volces.com/api/v3）
    # key 同时接受官方习惯的 ARK_API_KEY（优先级：DOUBAO_API_KEY > ARK_API_KEY）
    # doubao：OpenAI 兼容 REST，model 默认方舟推理接入点，可用 DOUBAO_MODEL 覆盖
    doubao_api_key: str | None = Field(
        default=None, validation_alias=AliasChoices("DOUBAO_API_KEY", "ARK_API_KEY")
    )
    doubao_model: str = "doubao-seed-2-1-pro-260915"
    # doubao_ark：火山引擎官方 Ark SDK responses API，支持 web_search 实时问答
    doubao_ark_model: str = "deepseek-v4-1-flash-260910"
    doubao_web_search: bool = True

    # 通义千问 / 阿里百炼（base_url=https://dashscope.aliyuncs.com/compatible-mode/v1）
    qwen_api_key: str | None = None
    qwen_model: str = "qwen-plus"

    # ASR / TTS Provider：M1 仅有 mock 实现，真实实现留接口（M2+）
    asr_provider: str = "mock"
    tts_provider: str = "mock"

    # 连接管理参数（契约 §6）
    heartbeat_interval_s: float = 30.0  # WebSocket 协议层 ping 间隔
    heartbeat_timeout_s: float = 60.0   # 两次 ping 无响应即断开
    idle_timeout_s: float = 600.0       # 连续 10 分钟无 listen_start 主动断开
    hello_timeout_s: float = 10.0       # 连接建立后等待首条 hello 的超时
