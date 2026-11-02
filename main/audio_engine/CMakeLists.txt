idf_component_register(SRCS "audio_engine_hw.c"
                              "audio_engine_fw.c"
                       INCLUDE_DIRS "."
                       REQUIRES driver borealis freertos audio_analysis
                       PRIV_REQUIRES esp_timer)
