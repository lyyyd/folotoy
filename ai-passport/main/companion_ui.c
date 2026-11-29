// main/companion_ui.c —— 儿童语音陪伴界面实现。所有函数须在 bsp_lvgl_lock() 内调用。
//
// 设计要点:
//   - 表情全部由 LVGL 基础图形(圆/弧/矩形)绘制,不依赖图片素材;
//   - 状态动画用 lv_anim(属性动画)驱动,眨眼用 lv_timer 周期触发;
//   - 文本区用单一 label + 应用侧环形文本缓冲,超长从头部按行丢弃,
//     追加/截断都按 UTF-8 字符边界处理,绝不切碎多字节字符;
//   - 字体 Option B:自生成 Noto Sans SC 子集 app_font_sc_16(GB2312 一级字库
//     + ASCII + 标点,见 assets/README.md),Montserrat 14 兜底已在生成时内置。
#include "companion_ui.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "lvgl.h"

static const char *TAG = "companion_ui";

// ---- 配色(暖色系,儿童友好)----
#define COL_BG       0xFFF3D6 // 奶油底
#define COL_FACE     0xFFD34D // 暖黄圆脸
#define COL_FACE_ERR 0xC7D0D8 // 故障灰蓝
#define COL_EYE      0xFFFFFF
#define COL_PUPIL    0x40302A
#define COL_CHEEK    0xFF9E9E
#define COL_MOUTH    0x7A4A1F
#define COL_PANEL    0xFFFFFF
#define COL_TEXT     0x4A3B30
#define COL_DOT_OFF  0x9AA0A6
#define COL_DOT_ON   0x34C759
#define COL_DOT_FAIL 0xFF3B30

#define SCREEN_W 240
#define SCREEN_H 320
#define BAR_H    30

// 文本区缓冲:2KB 环形文本(约 20+ 行 16px 中文),超出从头部按行丢弃。
#define LOG_CAP 2048

static lv_obj_t *s_screen;
static lv_obj_t *s_dot;
static lv_obj_t *s_conn_label;
static lv_obj_t *s_vol_label;
static lv_obj_t *s_batt_label;
static lv_obj_t *s_face;
static lv_obj_t *s_eye_l, *s_eye_r;
static lv_obj_t *s_pupil_l, *s_pupil_r;
static lv_obj_t *s_cheek_l, *s_cheek_r;
static lv_obj_t *s_mouth_smile; // lv_arc:微笑弧线
static lv_obj_t *s_mouth_open;  // 椭圆:说话时开合
static lv_obj_t *s_hint;
static lv_obj_t *s_face_wrap; // 小脸容器(设置页整体隐藏以让位文本)
static lv_obj_t *s_log_panel;
static lv_obj_t *s_log;
static lv_timer_t *s_blink_timer;

// 应用中文字体(Option B):assets/fonts/app_font_sc_16.c,Noto Sans SC 子集,
// 兜底 Montserrat 14 已在生成时内置(--lv-fallback,见 assets/README.md)。
LV_FONT_DECLARE(app_font_sc_16);

static char s_log_buf[LOG_CAP];
static bool s_you_open; // "你:"行未落定(ASR 中间结果在刷新)
static bool s_llm_open; // "伴:"行未落定(流式追加中)
static companion_state_t s_face_state = COMPANION_ST_CONNECTING;
static bool s_blink_enabled; // 眨眼开关:IDLE 与配网等待时开启

// ---------------------------------------------------------------------------
// 文本区
// ---------------------------------------------------------------------------

static void log_refresh(void)
{
    lv_label_set_text(s_log, s_log_buf);
    lv_obj_scroll_to_y(s_log_panel, LV_COORD_MAX, LV_ANIM_ON);
}

static void log_drop_oldest_line(void)
{
    char *nl = strchr(s_log_buf, '\n');
    if (nl) {
        memmove(s_log_buf, nl + 1, strlen(nl + 1) + 1);
    } else {
        s_log_buf[0] = '\0';
    }
}

// 追加一段 UTF-8 文本;空间不足先从头部丢整行,单块仍超长则只留尾部
// (起点跳过 UTF-8 续字节,保证不切碎字符)。
static void log_append(const char *s)
{
    size_t len = strlen(s);
    while (strlen(s_log_buf) + len >= sizeof(s_log_buf) - 1) {
        if (s_log_buf[0] == '\0') break; // 空缓冲也放不下:交给尾部截断
        log_drop_oldest_line();
    }
    size_t room = sizeof(s_log_buf) - 1 - strlen(s_log_buf);
    if (len > room) {
        size_t start = len - room;
        while (start < len && (s[start] & 0xC0) == 0x80) start++;
        s += start;
    }
    strcat(s_log_buf, s);
}

// 把最后一行整体替换为 prefix+text(用于 ASR 中间结果原地刷新)。
static void log_replace_tail_line(const char *prefix, const char *text)
{
    size_t pos = strlen(s_log_buf);
    while (pos > 0 && s_log_buf[pos - 1] != '\n') pos--;
    s_log_buf[pos] = '\0';
    log_append(prefix);
    log_append(text);
}

void companion_ui_set_asr(const char *text, bool final)
{
    if (!text) return;
    if (s_llm_open) { // 上一轮播报文本未完结:先落定,保证"你:"是新行
        log_append("\n");
        s_llm_open = false;
    }
    log_replace_tail_line("\xE4\xBD\xA0\xEF\xBC\x9A", text); // "你:"
    s_you_open = true;
    if (final) {
        log_append("\n");
        s_you_open = false;
    }
    log_refresh();
}

void companion_ui_append_llm(const char *text, bool done)
{
    if (!text) return;
    if (s_you_open) { // ASR 中间结果未落定:先落定
        log_append("\n");
        s_you_open = false;
    }
    if (!s_llm_open) {
        log_append("\xE4\xBC\xB4\xEF\xBC\x9A"); // "伴:"
        s_llm_open = true;
    }
    log_append(text);
    if (done) {
        log_append("\n");
        s_llm_open = false;
    }
    log_refresh();
}

// ---------------------------------------------------------------------------
// 状态栏
// ---------------------------------------------------------------------------

void companion_ui_set_connection(companion_ui_conn_t conn)
{
    uint32_t col;
    const char *txt;
    switch (conn) {
    case COMPANION_UI_CONN_ON:
        col = COL_DOT_ON;
        txt = "\xE5\x9C\xA8\xE7\xBA\xBF";   // "在线"
        break;
    case COMPANION_UI_CONN_FAIL:
        col = COL_DOT_FAIL;
        txt = "\xE6\x9C\xAA\xE8\xBF\x9E\xE6\x8E\xA5"; // "未连接"
        break;
    case COMPANION_UI_CONN_SETUP:
        col = COL_DOT_OFF;
        txt = "\xE9\x85\x8D\xE7\xBD\x91\xE6\xA8\xA1\xE5\xBC\x8F"; // "配网模式"
        break;
    default:
        col = COL_DOT_OFF;
        txt = "\xE8\xBF\x9E\xE6\x8E\xA5\xE4\xB8\xAD"; // "连接中"
        break;
    }
    lv_obj_set_style_bg_color(s_dot, lv_color_hex(col), 0);
    lv_label_set_text(s_conn_label, txt);
}

void companion_ui_set_battery(int soc)
{
    if (soc < 0) {
        lv_label_set_text(s_batt_label, ""); // 电量计不可用:不显示数字
    } else {
        lv_label_set_text_fmt(s_batt_label, "%d%%", soc);
    }
}

void companion_ui_set_volume(int percent)
{
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    lv_label_set_text_fmt(s_vol_label, "\xE9\x9F\xB3\xE9\x87\x8F%d", percent); // "音量%d"
}

void companion_ui_set_hint(const char *text)
{
    lv_label_set_text(s_hint, text ? text : "");
}

// ---------------------------------------------------------------------------
// 表情动画:只用位置/尺寸等几何属性,绝不用 transform(缩放/旋转/平移)样式 ——
// LVGL 对带变换的部件必须离屏 layer 渲染,layer 从 LVGL 内存池分配,池耗尽或
// 碎片化后渲染任务每帧重试 → taskLVGL 100% 空转饿死 IDLE(真机看门狗教训)。
// ---------------------------------------------------------------------------

// 面部件基准几何(face 局部坐标);状态切换必须回到基准。
enum { EYE_W = 22, EYE_H = 22, EYE_L_X = 25, EYE_L_Y = 37, EYE_R_X = 63, EYE_R_Y = 37 };
enum { PUPIL_W = 9, PUPIL_H = 9, PUPIL_X = 6, PUPIL_Y = 6 };
enum { MOUTH_W = 25, MOUTH_H = 22, MOUTH_X = 42, MOUTH_Y = 70 };

static void anim_eye_h_cb(void *obj, int32_t v) // 眨眼:高度挤压(顶对齐,圆形自动变椭圆)
{
    lv_obj_set_height((lv_obj_t *)obj, v);
}

static void anim_pupil_dx_cb(void *obj, int32_t v) // 眼珠水平偏移(基准 + 偏移)
{
    lv_obj_t *o = (lv_obj_t *)obj;
    lv_obj_set_pos(o, PUPIL_X + v, lv_obj_get_y(o));
}

static void anim_pupil_dy_cb(void *obj, int32_t v) // 眼珠垂直偏移
{
    lv_obj_t *o = (lv_obj_t *)obj;
    lv_obj_set_pos(o, lv_obj_get_x(o), PUPIL_Y + v);
}

static void start_anim(lv_obj_t *obj, lv_anim_exec_xcb_t cb, int32_t from, int32_t to,
                       uint32_t dur, uint32_t playback, uint32_t delay, bool infinite)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_duration(&a, dur);
    lv_anim_set_playback_duration(&a, playback);
    lv_anim_set_delay(&a, delay);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
    lv_anim_set_repeat_count(&a, infinite ? LV_ANIM_REPEAT_INFINITE : 1);
    lv_anim_set_exec_cb(&a, cb);
    lv_anim_start(&a);
}

// 眨眼:由周期定时器触发,只在眨眼开关开启时执行(IDLE / 配网等待)。
static void blink_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!s_blink_enabled) return;
    start_anim(s_eye_l, anim_eye_h_cb, EYE_H, 3, 110, 110, 0, false);
    start_anim(s_eye_r, anim_eye_h_cb, EYE_H, 3, 110, 110, 0, false);
}

// 复位表情部件的几何与动画(状态切换前先回到基准)。
static void face_reset(void)
{
    s_blink_enabled = false;
    lv_obj_t *parts[] = { s_eye_l, s_eye_r, s_pupil_l, s_pupil_r, s_mouth_open };
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
        lv_anim_delete(parts[i], NULL);
    }
    lv_obj_set_pos(s_eye_l, EYE_L_X, EYE_L_Y);
    lv_obj_set_size(s_eye_l, EYE_W, EYE_H);
    lv_obj_set_pos(s_eye_r, EYE_R_X, EYE_R_Y);
    lv_obj_set_size(s_eye_r, EYE_W, EYE_H);
    lv_obj_set_pos(s_pupil_l, PUPIL_X, PUPIL_Y);
    lv_obj_set_size(s_pupil_l, PUPIL_W, PUPIL_H);
    lv_obj_set_pos(s_pupil_r, PUPIL_X, PUPIL_Y);
    lv_obj_set_size(s_pupil_r, PUPIL_W, PUPIL_H);
    lv_obj_set_pos(s_mouth_open, MOUTH_X, MOUTH_Y);
    lv_obj_set_size(s_mouth_open, MOUTH_W, MOUTH_H);
    lv_obj_set_style_bg_color(s_face, lv_color_hex(COL_FACE), 0);
    lv_obj_add_flag(s_mouth_open, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_mouth_smile, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_cheek_l, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_cheek_r, LV_OBJ_FLAG_HIDDEN);
}

void companion_ui_set_face(companion_state_t state)
{
    s_face_state = state;
    face_reset();

    const char *hint = "";
    switch (state) {
    case COMPANION_ST_CONNECTING:
        hint = "\xE8\xBF\x9E\xE6\x8E\xA5\xE4\xB8\xAD\xE2\x80\xA6"; // "连接中…"
        // 半睁眼:等待的小困倦感(高度压扁)
        lv_obj_set_height(s_eye_l, 13);
        lv_obj_set_height(s_eye_r, 13);
        break;
    case COMPANION_ST_IDLE:
        hint = "\xE6\x8C\x89\xE4\xBD\x8F OK \xE8\xB7\x9F\xE6\x88\x91\xE8\xAF\xB4\xE8\xAF\x9D"; // "按住 OK 跟我说话"
        s_blink_enabled = true;
        break;
    case COMPANION_ST_LISTENING:
        hint = "\xE6\x88\x91\xE5\x9C\xA8\xE5\x90\xAC\xE2\x80\xA6"; // "我在听…"
        lv_obj_set_size(s_eye_l, 30, 30);
        lv_obj_set_size(s_eye_r, 30, 30);
        lv_obj_remove_flag(s_cheek_l, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_cheek_r, LV_OBJ_FLAG_HIDDEN);
        break;
    case COMPANION_ST_THINKING:
        hint = "\xE8\xAE\xA9\xE6\x88\x91\xE6\x83\xB3\xE6\x83\xB3\xE2\x80\xA6"; // "让我想想…"
        // 眼珠转圈:x/y 两个相位错开的往返动画近似圆周运动
        start_anim(s_pupil_l, anim_pupil_dx_cb, -3, 3, 500, 500, 0, true);
        start_anim(s_pupil_l, anim_pupil_dy_cb, -3, 3, 500, 500, 250, true);
        start_anim(s_pupil_r, anim_pupil_dx_cb, -3, 3, 500, 500, 0, true);
        start_anim(s_pupil_r, anim_pupil_dy_cb, -3, 3, 500, 500, 250, true);
        break;
    case COMPANION_ST_SPEAKING:
        hint = "";
        lv_obj_add_flag(s_mouth_smile, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_mouth_open, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_cheek_l, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_cheek_r, LV_OBJ_FLAG_HIDDEN);
        // 嘴巴开合(高度动画)
        start_anim(s_mouth_open, anim_eye_h_cb, 8, 26, 170, 170, 0, true);
        break;
    case COMPANION_ST_ERROR:
        hint = "\xE5\x87\xBA\xE9\x94\x99\xE4\xBA\x86\xEF\xBC\x8C\xE9\x95\xBF\xE6\x8C\x89 OK \xE9\x87\x8D\xE8\xAF\x95"; // "出错了,长按 OK 重试"
        lv_obj_set_style_bg_color(s_face, lv_color_hex(COL_FACE_ERR), 0);
        lv_obj_set_height(s_eye_l, 5); // 眯眼
        lv_obj_set_height(s_eye_r, 5);
        break;
    }
    lv_label_set_text(s_hint, hint);
}

void companion_ui_show_setup(const char *ap_ssid, const char *ip)
{
    companion_ui_set_connection(COMPANION_UI_CONN_SETUP);

    // 小脸让位:设置页文本优先,隐藏表情区,提示语与文本区上移铺满
    lv_obj_add_flag(s_face_wrap, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_pos(s_hint, 8, 40);
    lv_obj_set_pos(s_log_panel, 8, 68);
    lv_obj_set_size(s_log_panel, SCREEN_W - 16, SCREEN_H - 68 - 8); // 244px ≈ 12 行
    lv_label_set_text(s_hint, "等待配置…");

    // 引导文本写进滚动文本区(门户模式以重启离开,不恢复会话内容)
    snprintf(s_log_buf, sizeof(s_log_buf),
             "配网指南\n"
             "1. 手机连接热点(免密码):\n%s\n"
             "2. 浏览器打开:\n%s\n"
             "3. 选择 Wi-Fi 填密码\n"
             "保存后我会自动重启",
             ap_ssid ? ap_ssid : "?", ip ? ip : "?");
    s_you_open = false;
    s_llm_open = false;
    log_refresh();
}

// ---------------------------------------------------------------------------
// 字形覆盖自检:把界面固定文案逐码点过一遍字体(含 fallback 链),
// 缺字以 U+XXXX 打日志 —— 构建成功 ≠ 能显示,见 lvgl-chinese-fonts.md §6。
// ---------------------------------------------------------------------------

static void glyph_self_check(void)
{
    static const char *TEXT =
        "\xE5\x9C\xA8\xE7\xBA\xBF"         // 在线
        "\xE6\x9C\xAA\xE8\xBF\x9E\xE6\x8E\xA5" // 未连接
        "\xE8\xBF\x9E\xE6\x8E\xA5\xE4\xB8\xAD" // 连接中
        "\xE9\x9F\xB3\xE9\x87\x8F"         // 音量
        "\xE4\xBD\xA0\xE4\xBC\xB4"         // 你伴
        "\xE6\x8C\x89\xE4\xBD\x8F\xE8\xB7\x9F\xE6\x88\x91\xE8\xAF\xB4\xE8\xAF\x9D" // 按住跟我说话
        "\xE5\x9C\xA8\xE5\x90\xAC"         // 在听
        "\xE8\xAE\xA9\xE6\x83\xB3"         // 让想
        "\xE5\x87\xBA\xE9\x94\x99\xE4\xBA\x86" // 出错了
        "\xE9\x95\xBF\xE9\x87\x8D\xE8\xAF\x95" // 长重试
        "\xEF\xBC\x9A\xE2\x80\xA6\xEF\xBC\x8C" // :…,
        // 配网门户文案(原始 UTF-8 字面量):
        "配网模式等待配置指南手机连接热点浏览器打开选择填密码保存后我会自动重启已清除进入";

    int missing = 0;
    for (const unsigned char *u = (const unsigned char *)TEXT; *u;) {
        uint32_t cp;
        if (*u < 0x80) {
            cp = *u++;
        } else if ((*u & 0xE0) == 0xC0) {
            cp = ((uint32_t)(u[0] & 0x1F) << 6) | (u[1] & 0x3F);
            u += 2;
        } else if ((*u & 0xF0) == 0xE0) {
            cp = ((uint32_t)(u[0] & 0x0F) << 12) | ((uint32_t)(u[1] & 0x3F) << 6) | (u[2] & 0x3F);
            u += 3;
        } else {
            cp = ((uint32_t)(u[0] & 0x07) << 18) | ((uint32_t)(u[1] & 0x3F) << 12) |
                 ((uint32_t)(u[2] & 0x3F) << 6) | (u[3] & 0x3F);
            u += 4;
        }
        lv_font_glyph_dsc_t dsc;
        if (!lv_font_get_glyph_dsc(&app_font_sc_16, &dsc, cp, 0) || dsc.is_placeholder) {
            ESP_LOGW(TAG, "固定文案缺字: U+%04lX", (unsigned long)cp);
            missing++;
        }
    }
    if (missing == 0) {
        ESP_LOGI(TAG, "固定文案字形覆盖自检通过(CJK 子集 + Montserrat 兜底)");
    } else {
        ESP_LOGW(TAG, "固定文案共缺 %d 个字形,显示将出占位框", missing);
    }
}

// ---------------------------------------------------------------------------
// 构建
// ---------------------------------------------------------------------------

static lv_obj_t *make_box(lv_obj_t *parent, int32_t x, int32_t y, int32_t w, int32_t h,
                          uint32_t color, int32_t radius)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_style_shadow_width(o, 0, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *make_label(lv_obj_t *parent, const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, &app_font_sc_16, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(COL_TEXT), 0);
    lv_label_set_text(l, text);
    return l;
}

esp_err_t companion_ui_init(void)
{
    // 字体:app_font_sc_16(Noto Sans SC 子集)为主,Montserrat 14 兜底已在生成时内置。

    s_screen = lv_obj_create(NULL);
    if (!s_screen) return ESP_ERR_NO_MEM;
    lv_obj_set_style_bg_color(s_screen, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(s_screen, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_screen, LV_OBJ_FLAG_SCROLLABLE);

    // ---- 顶部状态栏 ----
    lv_obj_t *bar = make_box(s_screen, 0, 0, SCREEN_W, BAR_H, COL_BG, 0);
    s_dot = make_box(bar, 8, 9, 12, 12, COL_DOT_OFF, LV_RADIUS_CIRCLE);
    s_conn_label = make_label(bar, "\xE8\xBF\x9E\xE6\x8E\xA5\xE4\xB8\xAD"); // "连接中"
    lv_obj_set_pos(s_conn_label, 26, 7);
    s_vol_label = make_label(bar, "");
    lv_obj_set_width(s_vol_label, 76);
    lv_obj_set_style_text_align(s_vol_label, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_pos(s_vol_label, SCREEN_W - 76 - 44, 7);
    s_batt_label = make_label(bar, "");
    lv_obj_set_width(s_batt_label, 40);
    lv_obj_set_style_text_align(s_batt_label, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_pos(s_batt_label, SCREEN_W - 40 - 6, 7);
    if (!s_dot || !s_conn_label || !s_vol_label || !s_batt_label) return ESP_ERR_NO_MEM;

    // ---- 中部小脸(圆/弧等基础图形;限高 ≤45% 屏高,给文本区留 ≥4 行)----
    s_face_wrap = make_box(s_screen, 20, 34, 200, 134, COL_BG, 0);
    lv_obj_set_style_bg_opa(s_face_wrap, LV_OPA_TRANSP, 0);
    s_face = make_box(s_face_wrap, 45, 12, 110, 110, COL_FACE, LV_RADIUS_CIRCLE);

    s_eye_l = make_box(s_face, EYE_L_X, EYE_L_Y, EYE_W, EYE_H, COL_EYE, LV_RADIUS_CIRCLE);
    s_eye_r = make_box(s_face, EYE_R_X, EYE_R_Y, EYE_W, EYE_H, COL_EYE, LV_RADIUS_CIRCLE);
    // LVGL 9 默认把子部件裁剪在父边界内,眨眼压扁眼睛时瞳孔不会越界,无需额外设置。
    s_pupil_l = make_box(s_eye_l, PUPIL_X, PUPIL_Y, PUPIL_W, PUPIL_H, COL_PUPIL, LV_RADIUS_CIRCLE);
    s_pupil_r = make_box(s_eye_r, PUPIL_X, PUPIL_Y, PUPIL_W, PUPIL_H, COL_PUPIL, LV_RADIUS_CIRCLE);
    s_cheek_l = make_box(s_face, 20, 67, 15, 10, COL_CHEEK, LV_RADIUS_CIRCLE);
    s_cheek_r = make_box(s_face, 75, 67, 15, 10, COL_CHEEK, LV_RADIUS_CIRCLE);

    // 微笑:一段圆弧(0°=三点钟方向,顺时针;25°..155° 即下半弧)
    s_mouth_smile = lv_arc_create(s_face);
    lv_obj_set_pos(s_mouth_smile, 35, 68);
    lv_obj_set_size(s_mouth_smile, 40, 27);
    lv_obj_set_style_pad_all(s_mouth_smile, 0, LV_PART_MAIN);
    lv_arc_set_bg_angles(s_mouth_smile, 25, 155);
    lv_obj_set_style_arc_color(s_mouth_smile, lv_color_hex(COL_MOUTH), LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_mouth_smile, 4, LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(s_mouth_smile, true, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(s_mouth_smile, LV_OPA_TRANSP, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_mouth_smile, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_set_style_pad_all(s_mouth_smile, 0, LV_PART_KNOB);
    lv_obj_remove_flag(s_mouth_smile, LV_OBJ_FLAG_CLICKABLE);

    // 说话时的张开嘴(椭圆,高度动画开合)
    s_mouth_open = make_box(s_face, MOUTH_X, MOUTH_Y, MOUTH_W, MOUTH_H, COL_MOUTH, LV_RADIUS_CIRCLE);

    if (!s_face_wrap || !s_face || !s_eye_l || !s_eye_r || !s_pupil_l || !s_pupil_r ||
        !s_cheek_l || !s_cheek_r || !s_mouth_smile || !s_mouth_open) {
        return ESP_ERR_NO_MEM;
    }

    // ---- 状态提示语 ----
    s_hint = make_label(s_screen, "");
    lv_obj_set_width(s_hint, SCREEN_W - 16);
    lv_obj_set_style_text_align(s_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_hint, 8, 172);
    if (!s_hint) return ESP_ERR_NO_MEM;

    // ---- 底部滚动文本区(120px,16px 字体 20 行高 → 6 行可见)----
    s_log_panel = make_box(s_screen, 8, 192, SCREEN_W - 16, SCREEN_H - 192 - 8, COL_PANEL, 12);
    lv_obj_set_style_pad_all(s_log_panel, 8, 0);
    lv_obj_add_flag(s_log_panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(s_log_panel, LV_SCROLLBAR_MODE_OFF);
    s_log = make_label(s_log_panel, "");
    lv_obj_set_width(s_log, SCREEN_W - 16 - 16);
    lv_label_set_long_mode(s_log, LV_LABEL_LONG_WRAP);
    if (!s_log_panel || !s_log) return ESP_ERR_NO_MEM;

    s_blink_timer = lv_timer_create(blink_timer_cb, 2800, NULL);
    if (!s_blink_timer) return ESP_ERR_NO_MEM;

    s_log_buf[0] = '\0';
    companion_ui_set_face(COMPANION_ST_CONNECTING);
    lv_screen_load(s_screen);

    glyph_self_check();
    ESP_LOGI(TAG, "UI 就绪(240x320,全新小脸界面)");
    return ESP_OK;
}
