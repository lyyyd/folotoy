// main/main.c —— 儿童语音陪伴固件启动骨架。
//
// 启动顺序:i2c → 显示/LVGL(必需,失败则无法呈现界面)→ 音频/电量(单项失败
// 不阻塞,由 companion 应用降级处理)→ companion_app_start() 装配应用。
// 原 BSP 参考 demo 文件保留在磁盘但已移出构建(见 main/CMakeLists.txt)。
#include "bsp_i2c.h"
#include "bsp_display.h"
#include "bsp_audio.h"
#include "bsp_battery.h"
#include "bsp_pins.h" // 错误日志里要打印 BSP_LCD_* 引脚号
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "companion.h"

static const char *TAG = "main";

void app_main(void)
{
    ESP_LOGI(TAG, "FoloToy AI Passport 儿童语音陪伴固件启动");

    bsp_i2c_init();
    bsp_i2c_scan();

    // 屏幕是应用唯一载体:显示/LVGL 失败没有降级界面,打清日志后退出。
    if (bsp_display_init() != ESP_OK || !bsp_lvgl_init()) {
        ESP_LOGE(TAG, "显示/LVGL 初始化失败,无法继续。"
                      "检查 SPI 接线(MOSI=%d SCLK=%d CS=%d DC=%d BL=%d)",
                 BSP_LCD_MOSI, BSP_LCD_SCLK, BSP_LCD_CS, BSP_LCD_DC, BSP_LCD_BL);
        return;
    }
    bsp_display_backlight(100);

    // 音频/电量单项失败不阻塞:audio_ok=false → 应用进 ERROR 态可重试;
    // battery_ok=false → 电量区不显示数字。
    bool audio_ok = (bsp_audio_init() == ESP_OK);
    bool battery_ok = (bsp_battery_init() == ESP_OK);

    // 内存红线监测(无 PSRAM):启动后打印一次,应用稳态由 companion 再打印。
    ESP_LOGI(TAG, "启动后 free heap: %lu 字节(最大块 %lu)",
             (unsigned long)esp_get_free_heap_size(),
             (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));

    esp_err_t err = companion_app_start(audio_ok, battery_ok);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "应用装配失败: %s", esp_err_to_name(err));
    }
}
