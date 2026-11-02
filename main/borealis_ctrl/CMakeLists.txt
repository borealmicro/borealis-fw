idf_component_register(
    SRCS "protocol.c" "borealis_ctrl.c" "udp.c" "handlers.c" "http_api.c" "device_name.c" "firmware_update.c"
    INCLUDE_DIRS "."
    REQUIRES nanoleaf mdns esp_wifi esp_timer freertos lwip scene_engine auto_brightness lux_sensor audio_engine esp_http_server json nvs_flash esp_hw_support esp_app_format
    PRIV_REQUIRES app_update espressif__cbor
)
