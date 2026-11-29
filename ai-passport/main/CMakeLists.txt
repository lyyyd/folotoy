idf_component_register(
    SRCS "main.c"
         "companion.c"
         "companion_state.c"
         "companion_proto.c"
         "companion_ui.c"
         "companion_net.c"
         "companion_audio.c"
         "companion_config.c"
         "companion_provision.c"
         "companion_portal.c"
    INCLUDE_DIRS "."
    REQUIRES bsp lvgl esp_event heap esp_netif esp_timer esp_wifi nvs_flash
             esp_websocket_client esp_audio_codec esp_http_server lwip
)

# 应用中文字体(Option B,lv_font_conv 生成;字符集与命令见 assets/README.md)
target_sources(${COMPONENT_LIB} PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/../assets/fonts/app_font_sc_16.c"
)
