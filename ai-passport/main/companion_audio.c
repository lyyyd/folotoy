// main/companion_audio.c —— 见头文件注释。
#include "companion_audio.h"

#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_opus_enc.h"
#include "esp_opus_dec.h"

#include "bsp_audio.h"
#include "companion_net.h" // companion_net_send_audio()

static const char *TAG = "companion_audio";

// 上行编码栈:参考 ble-voice-uplink-and-pairing.md 实测(约 24KB,静态栈防碎片)。
#define UPLINK_STACK_BYTES 24576
#define PLAYER_STACK_BYTES 12288
#define UPLINK_PRIO        10
#define PLAYER_PRIO        9
// 连续读/编码失败超过该次数判定本地故障,上报主循环(进入 ERROR)。
#define FAULT_THRESHOLD    5

typedef struct {
    uint16_t len;
    uint8_t data[COMPANION_AUDIO_OPUS_CAP];
} rx_slot_t;

static rx_slot_t s_ring[COMPANION_AUDIO_RX_FRAMES]; // ~20.6KB BSS
static int s_ring_rd;
static int s_ring_wr;
static int s_ring_count;
static SemaphoreHandle_t s_ring_mutex; // 保护 rd/wr/count
static SemaphoreHandle_t s_ring_sem;   // 计数信号量:可消费的帧数

static void *s_enc; // esp_opus_enc 句柄
static void *s_dec; // esp_opus_dec 句柄
static int s_enc_in_bytes;   // 编码器单帧输入字节数(应=1920)
static int s_enc_out_bytes;  // 编码器建议输出缓冲

static volatile bool s_uplink_active;
static volatile bool s_player_active;
static TaskHandle_t s_uplink_task;
static TaskHandle_t s_player_task;
static StaticTask_t s_uplink_tcb;
static StaticTask_t s_player_tcb;
static StackType_t s_uplink_stack[UPLINK_STACK_BYTES / sizeof(StackType_t)];
static StackType_t s_player_stack[PLAYER_STACK_BYTES / sizeof(StackType_t)];

static uint8_t s_pcm_tx[COMPANION_AUDIO_PCM_BYTES]; // 上行 PCM 帧
static uint8_t s_pcm_rx[COMPANION_AUDIO_PCM_BYTES]; // 下行 PCM 帧
static uint8_t s_opus_tx[COMPANION_AUDIO_OPUS_CAP];

static companion_audio_fault_cb_t s_fault_cb;
static void *s_fault_user;
static uint8_t s_volume = 70;

static uint32_t s_rx_dropped; // 诊断计数:丢弃的下行帧

// ---------------------------------------------------------------------------
// 上行:PCM → Opus → WS
// ---------------------------------------------------------------------------

static void uplink_task(void *arg)
{
    (void)arg;
    int fault_streak = 0;

    for (;;) {
        if (!s_uplink_active) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            fault_streak = 0;
            continue;
        }

        esp_err_t err = bsp_audio_read(s_pcm_tx, sizeof(s_pcm_tx));
        if (!s_uplink_active) continue; // 读期间被停:丢弃这帧,不发

        if (err != ESP_OK) {
            ESP_LOGW(TAG, "bsp_audio_read 失败: %s", esp_err_to_name(err));
            if (++fault_streak >= FAULT_THRESHOLD && s_fault_cb) {
                s_fault_cb(s_fault_user);
                fault_streak = 0;
            }
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        esp_audio_enc_in_frame_t in = {
            .buffer = s_pcm_tx,
            .len = sizeof(s_pcm_tx),
        };
        esp_audio_enc_out_frame_t out = {
            .buffer = s_opus_tx,
            .len = sizeof(s_opus_tx),
            .encoded_bytes = 0,
            .pts = 0,
        };
        esp_audio_err_t ret = esp_opus_enc_process(s_enc, &in, &out);
        if (ret != ESP_AUDIO_ERR_OK || out.encoded_bytes == 0) {
            ESP_LOGW(TAG, "Opus 编码失败: %d", (int)ret);
            if (++fault_streak >= FAULT_THRESHOLD && s_fault_cb) {
                s_fault_cb(s_fault_user);
                fault_streak = 0;
            }
            continue;
        }
        fault_streak = 0;

        // 发送失败(断线等)只丢帧;状态机会经 DISCONNECTED 停掉上行。
        if (companion_net_send_audio(s_opus_tx, out.encoded_bytes) != 0) {
            ESP_LOGD(TAG, "音频帧发送失败(未连接?),丢弃");
        }
    }
}

// ---------------------------------------------------------------------------
// 下行:WS 二进制帧 → 环形队列 → Opus → PCM
// ---------------------------------------------------------------------------

void companion_audio_rx_push(const uint8_t *data, size_t len)
{
    if (!data || len == 0 || len > COMPANION_AUDIO_OPUS_CAP || !s_player_active) {
        s_rx_dropped++;
        return;
    }
    bool pushed = false;
    if (xSemaphoreTake(s_ring_mutex, 0) == pdTRUE) {
        if (s_ring_count < COMPANION_AUDIO_RX_FRAMES) {
            rx_slot_t *slot = &s_ring[s_ring_wr];
            slot->len = (uint16_t)len;
            memcpy(slot->data, data, len);
            s_ring_wr = (s_ring_wr + 1) % COMPANION_AUDIO_RX_FRAMES;
            s_ring_count++;
            pushed = true;
        }
        xSemaphoreGive(s_ring_mutex);
    }
    if (pushed) {
        xSemaphoreGive(s_ring_sem);
    } else {
        s_rx_dropped++; // 队列满:丢弃新帧(保头部,尾部抖动时服务端内容会少尾巴)
        if ((s_rx_dropped % 50) == 1) {
            ESP_LOGW(TAG, "下行队列满/未激活,累计丢帧 %lu", (unsigned long)s_rx_dropped);
        }
    }
}

static void player_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (!s_player_active) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }

        if (xSemaphoreTake(s_ring_sem, pdMS_TO_TICKS(40)) == pdTRUE) {
            rx_slot_t frame;
            if (xSemaphoreTake(s_ring_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                frame = s_ring[s_ring_rd]; // 整槽拷贝出临界区
                s_ring_rd = (s_ring_rd + 1) % COMPANION_AUDIO_RX_FRAMES;
                s_ring_count--;
                xSemaphoreGive(s_ring_mutex);
            } else {
                xSemaphoreGive(s_ring_sem); // 信号量与队列计数保持一致
                continue;
            }

            esp_audio_dec_in_raw_t raw = {
                .buffer = frame.data,
                .len = frame.len,
                .consumed = 0,
                .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE,
            };
            esp_audio_dec_out_frame_t out = {
                .buffer = s_pcm_rx,
                .len = sizeof(s_pcm_rx),
                .decoded_size = 0,
                .needed_size = 0,
            };
            esp_audio_dec_info_t info = { 0 };
            esp_audio_err_t ret = esp_opus_dec_decode(s_dec, &raw, &out, &info);
            if (ret != ESP_AUDIO_ERR_OK || out.decoded_size == 0) {
                ESP_LOGW(TAG, "Opus 解码失败: %d(帧 %u 字节)", (int)ret, frame.len);
                continue; // 坏帧跳过,不补静音:保持与后续帧的节奏
            }
            esp_err_t err = bsp_audio_write(s_pcm_rx, out.decoded_size);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "bsp_audio_write 失败: %s", esp_err_to_name(err));
            }
        } else if (s_player_active) {
            // 欠载:补一帧静音,避免 I2S 断流爆音
            memset(s_pcm_rx, 0, sizeof(s_pcm_rx));
            bsp_audio_write(s_pcm_rx, sizeof(s_pcm_rx));
        }
    }
}

// ---------------------------------------------------------------------------
// 对外开关
// ---------------------------------------------------------------------------

void companion_audio_uplink_start(void)
{
    if (s_uplink_active || !s_uplink_task) return;
    s_uplink_active = true;
    xTaskNotifyGive(s_uplink_task);
}

void companion_audio_uplink_stop(void)
{
    s_uplink_active = false;
}

bool companion_audio_uplink_active(void)
{
    return s_uplink_active;
}

void companion_audio_player_start(void)
{
    if (!s_player_task) return;
    if (xSemaphoreTake(s_ring_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        s_ring_rd = s_ring_wr = s_ring_count = 0;
        xSemaphoreGive(s_ring_mutex);
    }
    xQueueReset(s_ring_sem);
    esp_opus_dec_reset(s_dec);
    if (!s_player_active) {
        s_player_active = true;
        xTaskNotifyGive(s_player_task);
    }
}

void companion_audio_player_stop(void)
{
    s_player_active = false;
}

void companion_audio_set_volume(uint8_t percent)
{
    s_volume = percent > 100 ? 100 : percent;
    bsp_audio_set_volume(s_volume);
}

uint8_t companion_audio_volume(void)
{
    return s_volume;
}

// ---------------------------------------------------------------------------
// 初始化
// ---------------------------------------------------------------------------

static esp_err_t opus_open(void)
{
    esp_opus_enc_config_t enc_cfg = {
        .sample_rate = COMPANION_AUDIO_SAMPLE_RATE,
        .channel = COMPANION_AUDIO_CHANNELS,
        .bits_per_sample = COMPANION_AUDIO_BITS,
        .bitrate = 32000, // 任务书:上行约 32kbps
        .frame_duration = ESP_OPUS_ENC_FRAME_DURATION_60_MS,
        .application_mode = ESP_OPUS_ENC_APPLICATION_VOIP,
        .complexity = 0,  // C3 无 PSRAM:complexity 0 是刻意选择
        .enable_fec = false,
        .enable_dtx = false, // Wi-Fi 带宽充足,保持恒定帧率(契约只约束帧边界)
        .enable_vbr = false,
    };
    esp_audio_err_t ret = esp_opus_enc_open(&enc_cfg, sizeof(enc_cfg), &s_enc);
    if (ret != ESP_AUDIO_ERR_OK || !s_enc) {
        ESP_LOGE(TAG, "Opus 编码器创建失败: %d", (int)ret);
        return ESP_FAIL;
    }
    ret = esp_opus_enc_get_frame_size(s_enc, &s_enc_in_bytes, &s_enc_out_bytes);
    if (ret != ESP_AUDIO_ERR_OK || s_enc_in_bytes != COMPANION_AUDIO_PCM_BYTES ||
        s_enc_out_bytes > COMPANION_AUDIO_OPUS_CAP) {
        ESP_LOGE(TAG, "Opus 编码帧尺寸异常: in=%d out=%d", s_enc_in_bytes, s_enc_out_bytes);
        return ESP_FAIL;
    }

    esp_opus_dec_cfg_t dec_cfg = {
        .sample_rate = COMPANION_AUDIO_SAMPLE_RATE,
        .channel = COMPANION_AUDIO_CHANNELS,
        .frame_duration = ESP_OPUS_DEC_FRAME_DURATION_60_MS,
        .self_delimited = false, // 裸 Opus 包,无自定界(契约 §1:二进制帧无额外头)
    };
    ret = esp_opus_dec_open(&dec_cfg, sizeof(dec_cfg), &s_dec);
    if (ret != ESP_AUDIO_ERR_OK || !s_dec) {
        ESP_LOGE(TAG, "Opus 解码器创建失败: %d", (int)ret);
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t companion_audio_init(companion_audio_fault_cb_t fault_cb, void *user)
{
    // 幂等:ERROR 状态重试会重复调用;已建好的资源直接复用。
    if (s_uplink_task && s_player_task && s_enc && s_dec) return ESP_OK;

    s_fault_cb = fault_cb;
    s_fault_user = user;

    // 同一格式常驻(16k/16/1),之后不再切换 —— 满足 BSP
    // "set_format 切换前必须停所有 PCM 读写"的约束(永不切换)。
    esp_err_t err = bsp_audio_set_format(COMPANION_AUDIO_SAMPLE_RATE, COMPANION_AUDIO_BITS,
                                         COMPANION_AUDIO_CHANNELS);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "音频格式设置失败: %s", esp_err_to_name(err));
        return err;
    }
    bsp_audio_set_volume(s_volume);

    if ((!s_enc || !s_dec) && opus_open() != ESP_OK) return ESP_FAIL;

    if (!s_ring_mutex) s_ring_mutex = xSemaphoreCreateMutex();
    if (!s_ring_sem) s_ring_sem = xSemaphoreCreateCounting(COMPANION_AUDIO_RX_FRAMES, 0);
    if (!s_ring_mutex || !s_ring_sem) return ESP_ERR_NO_MEM;

    if (!s_player_task) {
        s_player_task = xTaskCreateStatic(player_task, "comp_player",
                                          PLAYER_STACK_BYTES / sizeof(StackType_t), NULL,
                                          PLAYER_PRIO, s_player_stack, &s_player_tcb);
    }
    if (!s_player_task) return ESP_ERR_NO_MEM;
    if (!s_uplink_task) {
        s_uplink_task = xTaskCreateStatic(uplink_task, "comp_uplink",
                                          UPLINK_STACK_BYTES / sizeof(StackType_t), NULL,
                                          UPLINK_PRIO, s_uplink_stack, &s_uplink_tcb);
    }
    if (!s_uplink_task) return ESP_ERR_NO_MEM;

    ESP_LOGI(TAG, "音频就绪:Opus 16kHz 单声道 60ms,上行 32kbps c0,环形队列 %d 帧",
             COMPANION_AUDIO_RX_FRAMES);
    return ESP_OK;
}
