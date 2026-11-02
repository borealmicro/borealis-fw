idf_component_register(SRCS "nanoleaf_fw.c" "nanoleaf_hw.c"
                              "nanoleaf_protocol.c"
                       INCLUDE_DIRS "."
                       REQUIRES driver borealis freertos
                       PRIV_REQUIRES esp_timer)

