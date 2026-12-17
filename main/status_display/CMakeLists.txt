idf_component_register(SRCS "status_display.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES borealis nanoleaf scene_engine esp_driver_ledc esp_timer)
