idf_component_register(SRC_DIRS          "."
                       INCLUDE_DIRS      "."
                       PRIV_INCLUDE_DIRS "${CMAKE_SOURCE_DIR}/common/utils"
                       REQUIRES nanoleaf borealis_ctrl scene_engine lux_sensor auto_brightness audio_engine wifi_setup status_display)

target_compile_options(${COMPONENT_LIB} PRIVATE "-DCHIP_HAVE_CONFIG_H")
