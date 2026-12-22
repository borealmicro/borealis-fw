if(CONFIG_BOREALIS_BOARD_S1)
    set(srcs "nanoleaf_shapes.c" "shapes_bus.c" "shapes_layout.c")
else()
    set(srcs "nanoleaf_fw.c" "nanoleaf_hw.c" "nanoleaf_protocol.c")
endif()

idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS "."
                       REQUIRES driver borealis freertos
                       PRIV_REQUIRES esp_timer)

if(BOREALIS_MOCK_PANELS)
    target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_SOURCE_DIR}/test_apps/mock_panels")
endif()
