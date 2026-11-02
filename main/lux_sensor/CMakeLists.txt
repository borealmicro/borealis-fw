idf_component_register(SRCS "lux_sensor_hw.c"
                              "lux_sensor_fw.c"
                       INCLUDE_DIRS "."
                       REQUIRES driver borealis freertos
                       PRIV_REQUIRES esp_timer)
