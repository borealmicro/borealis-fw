if(CONFIG_BOREALIS_BOARD_S1)
    set(mic_src "audio_engine_hw_pdm.c")
else()
    set(mic_src "audio_engine_hw.c")
endif()

idf_component_register(SRCS "audio_engine_fw.c" ${mic_src}
                       INCLUDE_DIRS "."
                       REQUIRES driver borealis freertos audio_analysis
                       PRIV_REQUIRES esp_timer)
