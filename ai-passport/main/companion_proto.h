// main/companion_proto.h —— 设备↔云端协议消息 build/parse(纯逻辑)。
//
// 唯一依据:docs/contracts/device-protocol.md(M1 冻结稿)。
//   - 文本帧:JSON(UTF-8);二进制帧:Opus 音频(不在本模块,见 companion_audio)。
//   - 自带极简扁平 JSON 读写器:不依赖 cJSON;解析支持 \uXXXX(BMP,含代理对)
//     与标准字符串转义;未知字段一律跳过(容忍服务端新增字段)。
// 不依赖 ESP-IDF/LVGL,可在宿主侧单测。
#pragma once

#include <stdbool.h>
#include <stddef.h>

// 协议常量(契约 §1/§2/§4.1 hello)。
#define COMPANION_PROTOCOL_VERSION 1
#define COMPANION_AUDIO_FORMAT     "opus"
#define COMPANION_AUDIO_SAMPLE_RATE 16000
#define COMPANION_AUDIO_CHANNELS   1
#define COMPANION_AUDIO_FRAME_MS   60

// 解析缓冲上限。text 容纳 asr_text/llm_text 的 text 与 error.message;
// 超长内容截断(保证 NUL 结尾,UTF-8 按字符边界截断)。
#define COMPANION_PROTO_TEXT_MAX 768
#define COMPANION_PROTO_CODE_MAX 32 // error.code / device_command.name
#define COMPANION_PROTO_ID_MAX   48 // device_command.id / hello.session_id

// 云端→设备消息类型(契约 §4.2)。
typedef enum {
    COMPANION_MSG_BAD = 0,       // 非法 JSON / 缺 type / type 非字符串
    COMPANION_MSG_UNKNOWN,       // 合法但 type 未识别(M2+ 新消息,容忍忽略)
    COMPANION_MSG_HELLO,         // 服务端握手应答
    COMPANION_MSG_ASR_TEXT,
    COMPANION_MSG_LLM_TEXT,
    COMPANION_MSG_TTS_START,
    COMPANION_MSG_TTS_STOP,
    COMPANION_MSG_DEVICE_COMMAND, // M2 范围:M1 仅识别(记日志),不执行
    COMPANION_MSG_ERROR,
} companion_msg_type_t;

typedef struct {
    companion_msg_type_t type;
    char text[COMPANION_PROTO_TEXT_MAX]; // asr_text.text / llm_text.text / error.message
    bool final;                          // asr_text.final
    bool done;                           // llm_text.done
    char code[COMPANION_PROTO_CODE_MAX]; // error.code / device_command.name
    char id[COMPANION_PROTO_ID_MAX];     // hello.session_id / device_command.id
} companion_msg_t;

// ---- 设备→云端 build ----
// 返回值:写入字节数(不含 NUL);缓冲不足返回 -1。输出保证 NUL 结尾。

typedef struct {
    const char *device_id;  // "aa:bb:cc:dd:ee:ff"
    const char *token;      // 设备令牌
    const char *fw_version; // 固件版本
} companion_hello_info_t;

int companion_proto_build_hello(char *buf, size_t cap, const companion_hello_info_t *info);
int companion_proto_build_listen_start(char *buf, size_t cap); // {"type":"listen_start","mode":"button"}
int companion_proto_build_listen_stop(char *buf, size_t cap);  // {"type":"listen_stop"}

// ---- 云端→设备 parse ----
// json 不必 NUL 结尾(len 界定了输入)。返回消息类型;out 各字段按消息填充,
// 未出现的字段保持调用前清零值(建议调用方用 = {0} 初始化)。
companion_msg_type_t companion_proto_parse(const char *json, size_t len, companion_msg_t *out);

// ---- 通用字段读取(配网 POST 等自定义 JSON 用)----
// 在顶层对象中查找 key,把字符串值解码到 out(cap 含 NUL,超长按字符边界截断)。
// 仅当键存在且值为字符串时返回 true;坏消息/键缺失/值非字符串返回 false。
bool companion_proto_get_string(const char *json, size_t len, const char *key,
                                char *out, size_t cap);
