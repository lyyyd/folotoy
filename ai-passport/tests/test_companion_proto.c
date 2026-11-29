// tests/test_companion_proto.c —— 协议 build/parse 宿主测试。
// 覆盖:往返、\uXXXX 中文、转义、坏消息、未知字段/未知类型容忍、截断安全。
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "companion_proto.h"

static companion_msg_type_t parse(const char *json, companion_msg_t *out)
{
    memset(out, 0, sizeof(*out));
    return companion_proto_parse(json, strlen(json), out);
}

int main(void)
{
    char buf[512];
    companion_msg_t msg;

    // ---- build:hello 字段与音频参数(契约 §4.1)----
    companion_hello_info_t info = {
        .device_id = "aa:bb:cc:dd:ee:ff",
        .token = "dev-token",
        .fw_version = "0.1.0",
    };
    int n = companion_proto_build_hello(buf, sizeof(buf), &info);
    assert(n > 0 && n == (int)strlen(buf));
    assert(strstr(buf, "\"type\":\"hello\""));
    assert(strstr(buf, "\"device_id\":\"aa:bb:cc:dd:ee:ff\""));
    assert(strstr(buf, "\"token\":\"dev-token\""));
    assert(strstr(buf, "\"fw_version\":\"0.1.0\""));
    assert(strstr(buf, "\"protocol_version\":1"));
    assert(strstr(buf, "\"audio\":{\"format\":\"opus\",\"sample_rate\":16000,"
                      "\"channels\":1,\"frame_duration_ms\":60}"));
    // hello 自身可被解析器读回(type 在前,嵌套 audio 被跳过)
    assert(parse(buf, &msg) == COMPANION_MSG_HELLO);

    // token 含特殊字符时正确转义
    companion_hello_info_t tricky = { .device_id = "d", .token = "a\"b\\c", .fw_version = "v" };
    n = companion_proto_build_hello(buf, sizeof(buf), &tricky);
    assert(n > 0);
    assert(strstr(buf, "\"token\":\"a\\\"b\\\\c\""));
    assert(parse(buf, &msg) == COMPANION_MSG_HELLO);

    // 缓冲不足 → -1,且不越界写
    char small[16];
    memset(small, 0x5A, sizeof(small));
    assert(companion_proto_build_hello(small, sizeof(small), &info) == -1);
    assert(companion_proto_build_listen_start(small, 8) == -1);

    // ---- build:listen_start / listen_stop ----
    n = companion_proto_build_listen_start(buf, sizeof(buf));
    assert(n > 0 && strcmp(buf, "{\"type\":\"listen_start\",\"mode\":\"button\"}") == 0);
    n = companion_proto_build_listen_stop(buf, sizeof(buf));
    assert(n > 0 && strcmp(buf, "{\"type\":\"listen_stop\"}") == 0);

    // ---- parse:asr_text,\uXXXX 中文,final 标志 ----
    assert(parse("{\"type\":\"asr_text\",\"text\":\"\\u4f60\\u597d\",\"final\":true}",
                 &msg) == COMPANION_MSG_ASR_TEXT);
    assert(strcmp(msg.text, "\xE4\xBD\xA0\xE5\xA5\xBD") == 0); // "你好" 的 UTF-8
    assert(msg.final == true);

    // asr_text 中间结果
    assert(parse("{\"type\":\"asr_text\",\"text\":\"\\u7ed9\\u6211\",\"final\":false}",
                 &msg) == COMPANION_MSG_ASR_TEXT);
    assert(msg.final == false);

    // ---- parse:llm_text,原始 UTF-8 中文 + done ----
    assert(parse("{\"type\":\"llm_text\",\"text\":\"\xE5\xA5\xBD\xE5\x91\x80\xEF\xBC\x8C\","
                 "\"done\":false}", &msg) == COMPANION_MSG_LLM_TEXT);
    assert(strcmp(msg.text, "\xE5\xA5\xBD\xE5\x91\x80\xEF\xBC\x8C") == 0);
    assert(msg.done == false);
    assert(parse("{\"type\":\"llm_text\",\"text\":\"\",\"done\":true}",
                 &msg) == COMPANION_MSG_LLM_TEXT);
    assert(msg.done == true);

    // ---- parse:tts_start / tts_stop ----
    assert(parse("{\"type\":\"tts_start\"}", &msg) == COMPANION_MSG_TTS_START);
    assert(parse("{\"type\":\"tts_stop\"}", &msg) == COMPANION_MSG_TTS_STOP);

    // ---- parse:error(code + message)----
    assert(parse("{\"type\":\"error\",\"code\":\"LLM_FAILED\","
                 "\"message\":\"\\u6a21\\u578b\\u4e0d\\u53ef\\u7528\"}",
                 &msg) == COMPANION_MSG_ERROR);
    assert(strcmp(msg.code, "LLM_FAILED") == 0);
    assert(strcmp(msg.text, "\xE6\xA8\xA1\xE5\x9E\x8B\xE4\xB8\x8D\xE5\x8F\xAF\xE7\x94\xA8") == 0);

    // ---- parse:服务端 hello(session_id + 嵌套 audio + 数字字段)----
    assert(parse("{\"type\":\"hello\",\"session_id\":\"s-20261012-0001\","
                 "\"server_time\":1760271600,"
                 "\"audio\":{\"format\":\"opus\",\"sample_rate\":16000,\"channels\":1,"
                 "\"frame_duration_ms\":60}}", &msg) == COMPANION_MSG_HELLO);
    assert(strcmp(msg.id, "s-20261012-0001") == 0);

    // ---- parse:device_command(M2:M1 仅识别)----
    assert(parse("{\"type\":\"device_command\",\"id\":\"cmd-123\",\"name\":\"volume_set\","
                 "\"args\":{\"level\":70}}", &msg) == COMPANION_MSG_DEVICE_COMMAND);
    assert(strcmp(msg.code, "volume_set") == 0);
    assert(strcmp(msg.id, "cmd-123") == 0);

    // ---- 转义字符 ----
    assert(parse("{\"type\":\"llm_text\",\"text\":\"a\\\"b\\\\c\\n\\t\",\"done\":true}",
                 &msg) == COMPANION_MSG_LLM_TEXT);
    assert(strcmp(msg.text, "a\"b\\c\n\t") == 0);

    // ---- 代理对(非 BMP)→ 4 字节 UTF-8 ----
    assert(parse("{\"type\":\"asr_text\",\"text\":\"\\ud83d\\ude00\",\"final\":true}",
                 &msg) == COMPANION_MSG_ASR_TEXT);
    assert(strcmp(msg.text, "\xF0\x9F\x98\x80") == 0); // U+1F600

    // ---- 未知 type 容忍;M2 abort 识别为 UNKNOWN ----
    assert(parse("{\"type\":\"abort\",\"reason\":\"user_speech\"}", &msg) == COMPANION_MSG_UNKNOWN);
    assert(parse("{\"type\":\"future_msg\",\"data\":{\"a\":[1,2,{\"b\":\"c\"}]},"
                 "\"flag\":true}", &msg) == COMPANION_MSG_UNKNOWN);

    // ---- 未知字段容忍(出现在已知字段前后)----
    assert(parse("{\"extra\":[1,{\"x\":\"y\"}],\"type\":\"tts_stop\",\"zzz\":null}",
                 &msg) == COMPANION_MSG_TTS_STOP);

    // ---- 坏消息 ----
    assert(parse("{\"type\":", &msg) == COMPANION_MSG_BAD);       // 截断
    assert(parse("not json", &msg) == COMPANION_MSG_BAD);         // 非 JSON
    assert(parse("{}", &msg) == COMPANION_MSG_BAD);               // 无 type
    assert(parse("{\"text\":\"x\"}", &msg) == COMPANION_MSG_BAD); // 无 type
    assert(parse("{\"type\":123}", &msg) == COMPANION_MSG_BAD);   // type 非字符串
    assert(parse("{\"type\":\"hello\",\"text\":\"未闭合", &msg) == COMPANION_MSG_BAD);
    assert(parse("[1,2]", &msg) == COMPANION_MSG_BAD);            // 顶层非对象
    assert(parse("{\"type\":\"error\",\"code\":\"BAD_MESSAGE\",\"message\":\"\\x\"}",
                 &msg) == COMPANION_MSG_BAD);                     // 非法转义

    // ---- 超长 text 截断:保证 NUL 结尾且不越界 ----
    {
        char *json = malloc(2048);
        assert(json);
        strcpy(json, "{\"type\":\"llm_text\",\"text\":\"");
        size_t off = strlen(json);
        memset(json + off, 'a', 800);
        strcpy(json + off + 800, "\",\"done\":false}");
        assert(parse(json, &msg) == COMPANION_MSG_LLM_TEXT);
        assert(strlen(msg.text) == COMPANION_PROTO_TEXT_MAX - 1);
        assert(msg.text[COMPANION_PROTO_TEXT_MAX - 1] == '\0');
        free(json);
    }

    printf("test_companion_proto: OK\n");
    return 0;
}
