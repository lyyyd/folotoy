// main/companion_proto.c —— 见头文件注释。协议依据 docs/contracts/device-protocol.md。
#include "companion_proto.h"

#include <stdint.h>
#include <string.h>

// ============================================================================
// JSON writer:定长缓冲,写入即检查溢出;溢出后丢弃后续内容,finish 报 -1。
// ============================================================================

typedef struct {
    char *p;
    size_t left;   // 含 NUL 位置的剩余空间
    bool overflow;
} jw_t;

static void jw_init(jw_t *w, char *buf, size_t cap)
{
    w->p = buf;
    w->left = cap;
    w->overflow = false;
    if (cap > 0) buf[0] = '\0';
}

static void jw_byte(jw_t *w, char c)
{
    if (w->left <= 1) { // 预留 NUL
        w->overflow = true;
        return;
    }
    *w->p++ = c;
    *w->p = '\0';
    w->left--;
}

static void jw_raw(jw_t *w, const char *s)
{
    while (*s) jw_byte(w, *s++);
}

// 字符串值:转义引号/反斜杠/控制字符为 \u00XX;UTF-8 多字节(>=0x80)原样透传。
static void jw_str(jw_t *w, const char *s)
{
    static const char HEX[] = "0123456789abcdef";
    jw_byte(w, '"');
    for (const unsigned char *u = (const unsigned char *)s; *u; u++) {
        if (*u == '"' || *u == '\\') {
            jw_byte(w, '\\');
            jw_byte(w, (char)*u);
        } else if (*u < 0x20) {
            jw_raw(w, "\\u00");
            jw_byte(w, HEX[*u >> 4]);
            jw_byte(w, HEX[*u & 0xF]);
        } else {
            jw_byte(w, (char)*u);
        }
    }
    jw_byte(w, '"');
}

static int jw_finish(jw_t *w)
{
    if (w->overflow) return -1;
    // p 已累计写入;长度 = 起始指针差值不方便拿,改用 left 反推由调用方 strlen。
    return 0;
}

int companion_proto_build_hello(char *buf, size_t cap, const companion_hello_info_t *info)
{
    if (!buf || !info || !info->device_id || !info->token || !info->fw_version) return -1;
    jw_t w;
    jw_init(&w, buf, cap);
    jw_raw(&w, "{\"type\":\"hello\",\"device_id\":");
    jw_str(&w, info->device_id);
    jw_raw(&w, ",\"token\":");
    jw_str(&w, info->token);
    jw_raw(&w, ",\"fw_version\":");
    jw_str(&w, info->fw_version);
    jw_raw(&w, ",\"protocol_version\":1,\"audio\":{\"format\":\""
               COMPANION_AUDIO_FORMAT "\",\"sample_rate\":16000,\"channels\":1,"
               "\"frame_duration_ms\":60}}");
    if (jw_finish(&w) != 0) return -1;
    return (int)strlen(buf);
}

int companion_proto_build_listen_start(char *buf, size_t cap)
{
    const char *MSG = "{\"type\":\"listen_start\",\"mode\":\"button\"}";
    if (!buf || cap < strlen(MSG) + 1) return -1;
    memcpy(buf, MSG, strlen(MSG) + 1);
    return (int)strlen(MSG);
}

int companion_proto_build_listen_stop(char *buf, size_t cap)
{
    const char *MSG = "{\"type\":\"listen_stop\"}";
    if (!buf || cap < strlen(MSG) + 1) return -1;
    memcpy(buf, MSG, strlen(MSG) + 1);
    return (int)strlen(MSG);
}

// ============================================================================
// JSON reader:极简递归下降。只实现本协议所需:对象/数组可嵌套跳过,
// 字符串支持 \" \\ \/ \b \f \n \r \t 与 \uXXXX(BMP;代理对合并为一个码点)。
// ============================================================================

typedef struct {
    const char *p;
    const char *end;
} js_t;

static void js_ws(js_t *j)
{
    while (j->p < j->end && (*j->p == ' ' || *j->p == '\t' || *j->p == '\r' || *j->p == '\n')) {
        j->p++;
    }
}

static bool js_match(js_t *j, char c)
{
    js_ws(j);
    if (j->p >= j->end || *j->p != c) return false;
    j->p++;
    return true;
}

static bool js_literal(js_t *j, const char *lit)
{
    size_t n = strlen(lit);
    if ((size_t)(j->end - j->p) < n || memcmp(j->p, lit, n) != 0) return false;
    j->p += n;
    return true;
}

// UTF-8 编码一个码点;返回写入字节数(buf 至少 4 字节)。
static int utf8_encode(char *buf, uint32_t cp)
{
    if (cp < 0x80) {
        buf[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        buf[0] = (char)(0xC0 | (cp >> 6));
        buf[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        buf[0] = (char)(0xE0 | (cp >> 12));
        buf[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    buf[0] = (char)(0xF0 | (cp >> 18));
    buf[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    buf[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    buf[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static int hex4(js_t *j, uint32_t *out)
{
    if (j->end - j->p < 4) return -1;
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        char c = j->p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (uint32_t)(c - 'A' + 10);
        else return -1;
    }
    j->p += 4;
    *out = v;
    return 0;
}

// 解析带引号字符串。out 为 NULL 时只校验不解码;cap 含 NUL。超长内容截断,
// 但截断只发生在码点边界,且输入必须完整合法(否则返回 false)。
static bool js_string(js_t *j, char *out, size_t cap)
{
    if (!js_match(j, '"')) return false;
    size_t used = 0;
    while (j->p < j->end) {
        char c = *j->p++;
        if (c == '"') {
            // 追加条件(used + enc_len < cap)保证此处 used < cap 恒成立。
            if (out) out[used] = '\0';
            return true;
        }
        char enc[4];
        int enc_len = 0;
        if (c == '\\') {
            if (j->p >= j->end) return false;
            char e = *j->p++;
            switch (e) {
            case '"':  enc[0] = '"';  enc_len = 1; break;
            case '\\': enc[0] = '\\'; enc_len = 1; break;
            case '/':  enc[0] = '/';  enc_len = 1; break;
            case 'b':  enc[0] = '\b'; enc_len = 1; break;
            case 'f':  enc[0] = '\f'; enc_len = 1; break;
            case 'n':  enc[0] = '\n'; enc_len = 1; break;
            case 'r':  enc[0] = '\r'; enc_len = 1; break;
            case 't':  enc[0] = '\t'; enc_len = 1; break;
            case 'u': {
                uint32_t cp;
                if (hex4(j, &cp) != 0) return false;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    // 高代理:尝试合并 "\uDC00-\uDFFF" 低代理为一个码点。
                    if (j->end - j->p >= 6 && j->p[0] == '\\' && j->p[1] == 'u') {
                        js_t save = *j;
                        j->p += 2;
                        uint32_t lo;
                        if (hex4(j, &lo) == 0 && lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        } else {
                            *j = save; // 不是合法低代理:回退,高代理按替换符处理
                            cp = 0xFFFD;
                        }
                    } else {
                        cp = 0xFFFD;
                    }
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    cp = 0xFFFD; // 孤立低代理
                }
                enc_len = utf8_encode(enc, cp);
                break;
            }
            default:
                return false; // 非法转义
            }
        } else if ((unsigned char)c < 0x20) {
            return false; // 裸控制字符不合法
        } else {
            enc[0] = c; // 含 UTF-8 多字节:逐字节透传(输入默认合法 UTF-8)
            enc_len = 1;
        }
        if (out && used + (size_t)enc_len < cap) {
            memcpy(out + used, enc, (size_t)enc_len);
            used += (size_t)enc_len;
        }
    }
    return false; // 未闭合
}

static bool js_skip_value(js_t *j);

static bool js_skip_number(js_t *j)
{
    js_ws(j);
    const char *start = j->p;
    if (j->p < j->end && *j->p == '-') j->p++;
    bool digit = false;
    while (j->p < j->end) {
        char c = *j->p;
        if (c >= '0' && c <= '9') {
            digit = true;
        } else if (c != '.' && c != 'e' && c != 'E' && c != '+' && c != '-') {
            break;
        }
        j->p++;
    }
    return digit && j->p > start;
}

static bool js_skip_object(js_t *j)
{
    if (!js_match(j, '{')) return false;
    js_ws(j);
    if (js_match(j, '}')) return true;
    for (;;) {
        if (!js_string(j, NULL, 0)) return false; // 键必须是字符串
        if (!js_match(j, ':')) return false;
        if (!js_skip_value(j)) return false;
        js_ws(j);
        if (js_match(j, ',')) continue;
        return js_match(j, '}');
    }
}

static bool js_skip_array(js_t *j)
{
    if (!js_match(j, '[')) return false;
    js_ws(j);
    if (js_match(j, ']')) return true;
    for (;;) {
        if (!js_skip_value(j)) return false;
        js_ws(j);
        if (js_match(j, ',')) continue;
        return js_match(j, ']');
    }
}

static bool js_skip_value(js_t *j)
{
    js_ws(j);
    if (j->p >= j->end) return false;
    switch (*j->p) {
    case '{': return js_skip_object(j);
    case '[': return js_skip_array(j);
    case '"': return js_string(j, NULL, 0);
    case 't': return js_literal(j, "true");
    case 'f': return js_literal(j, "false");
    case 'n': return js_literal(j, "null");
    default:  return js_skip_number(j);
    }
}

static bool js_bool(js_t *j, bool *out)
{
    js_ws(j);
    if (js_literal(j, "true")) {
        if (out) *out = true;
        return true;
    }
    if (js_literal(j, "false")) {
        if (out) *out = false;
        return true;
    }
    return false;
}

companion_msg_type_t companion_proto_parse(const char *json, size_t len, companion_msg_t *out)
{
    if (!json || !out) return COMPANION_MSG_BAD;
    js_t j = { json, json + len };
    char type[24] = { 0 };

    if (!js_match(&j, '{')) return COMPANION_MSG_BAD;
    js_ws(&j);
    if (js_match(&j, '}')) return COMPANION_MSG_BAD; // 空对象没有 type

    for (;;) {
        char key[24];
        if (!js_string(&j, key, sizeof(key))) return COMPANION_MSG_BAD;
        if (!js_match(&j, ':')) return COMPANION_MSG_BAD;

        bool ok;
        if (strcmp(key, "type") == 0) {
            ok = js_string(&j, type, sizeof(type));
        } else if (strcmp(key, "text") == 0 || strcmp(key, "message") == 0) {
            ok = js_string(&j, out->text, sizeof(out->text));
        } else if (strcmp(key, "final") == 0) {
            ok = js_bool(&j, &out->final);
        } else if (strcmp(key, "done") == 0) {
            ok = js_bool(&j, &out->done);
        } else if (strcmp(key, "code") == 0 || strcmp(key, "name") == 0) {
            ok = js_string(&j, out->code, sizeof(out->code));
        } else if (strcmp(key, "session_id") == 0 || strcmp(key, "id") == 0) {
            ok = js_string(&j, out->id, sizeof(out->id));
        } else {
            ok = js_skip_value(&j); // 未知字段(含嵌套 audio/args 对象):容忍跳过
        }
        if (!ok) return COMPANION_MSG_BAD;

        js_ws(&j);
        if (js_match(&j, ',')) continue;
        if (js_match(&j, '}')) break;
        return COMPANION_MSG_BAD;
    }

    if (type[0] == '\0') return COMPANION_MSG_BAD;
    if (strcmp(type, "hello") == 0) return COMPANION_MSG_HELLO;
    if (strcmp(type, "asr_text") == 0) return COMPANION_MSG_ASR_TEXT;
    if (strcmp(type, "llm_text") == 0) return COMPANION_MSG_LLM_TEXT;
    if (strcmp(type, "tts_start") == 0) return COMPANION_MSG_TTS_START;
    if (strcmp(type, "tts_stop") == 0) return COMPANION_MSG_TTS_STOP;
    if (strcmp(type, "device_command") == 0) return COMPANION_MSG_DEVICE_COMMAND;
    if (strcmp(type, "error") == 0) return COMPANION_MSG_ERROR;
    return COMPANION_MSG_UNKNOWN;
}

bool companion_proto_get_string(const char *json, size_t len, const char *key,
                                char *out, size_t cap)
{
    if (!json || !key || !out || cap == 0) return false;
    js_t j = { json, json + len };
    bool found = false;

    if (!js_match(&j, '{')) return false;
    js_ws(&j);
    if (js_match(&j, '}')) return false; // 空对象:键不存在

    for (;;) {
        char k[48];
        if (!js_string(&j, k, sizeof(k))) return false;
        if (!js_match(&j, ':')) return false;

        js_ws(&j);
        if (!found && strcmp(k, key) == 0 && j.p < j.end && *j.p == '"') {
            if (!js_string(&j, out, cap)) return false;
            found = true;
        } else {
            if (!js_skip_value(&j)) return false; // 坏消息整体作废
        }

        js_ws(&j);
        if (js_match(&j, ',')) continue;
        if (js_match(&j, '}')) break;
        return false;
    }
    return found;
}
