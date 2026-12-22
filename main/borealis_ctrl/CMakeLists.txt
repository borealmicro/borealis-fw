idf_component_register(
    SRCS "borealis_ctrl.c" "ddp.c" "ddp_packet.c" "http_api.c" "device_name.c" "firmware_update.c" "wled_compat.c" "wled_ws.c"
    INCLUDE_DIRS "."
    REQUIRES nanoleaf mdns esp_wifi esp_timer freertos lwip scene_engine auto_brightness lux_sensor audio_engine esp_http_server json nvs_flash esp_hw_support esp_app_format
    PRIV_REQUIRES app_update borealis
)

# The control page, compressed. No timestamp, so builds stay reproducible.
idf_build_get_property(python PYTHON)
set(page_gz "${CMAKE_CURRENT_BINARY_DIR}/index.html.gz")
add_custom_command(
    OUTPUT "${page_gz}"
    COMMAND "${python}" -c "import gzip,sys; open(sys.argv[2],'wb').write(gzip.compress(open(sys.argv[1],'rb').read(), 9, mtime=0))"
            "${CMAKE_CURRENT_SOURCE_DIR}/index.html" "${page_gz}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/index.html"
    VERBATIM
)
target_add_binary_data(${COMPONENT_LIB} "${page_gz}" BINARY DEPENDS "${page_gz}")
