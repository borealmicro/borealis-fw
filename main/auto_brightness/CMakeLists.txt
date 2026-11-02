idf_component_register(SRCS "auto_brightness.c"
                       INCLUDE_DIRS "."
                       REQUIRES freertos
                       PRIV_REQUIRES scene_engine lux_sensor nvs_flash esp_timer)
