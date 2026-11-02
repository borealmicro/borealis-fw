# The following lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.5)

# The firmware version, as the app, Home Assistant and Matter see it. Bump
# it for every release: the app offers an update when a GitHub release's tag
# (v<version>) is newer.
set(PROJECT_VER "1.0.0")
set(PROJECT_VER_NUMBER 1)

# Which controller this is. The model picks its firmware in a release's
# manifest.json; the project name (borealis-<model>) is checked before an
# update is accepted, so a controller never takes another variant's firmware.
set(BOREALIS_MODEL "aurora")
set(BOREALIS_MODEL_NAME "Borealis for Nanoleaf Aurora")

set(EXTRA_COMPONENT_DIRS
    "${CMAKE_SOURCE_DIR}/boards"
    "${CMAKE_SOURCE_DIR}/main/nanoleaf"
    "${CMAKE_SOURCE_DIR}/main/borealis_ctrl"
    "${CMAKE_SOURCE_DIR}/main/scene_engine"
    "${CMAKE_SOURCE_DIR}/main/lux_sensor"
    "${CMAKE_SOURCE_DIR}/main/auto_brightness"
    "${CMAKE_SOURCE_DIR}/main/audio_analysis"
    "${CMAKE_SOURCE_DIR}/main/audio_engine"
    "${CMAKE_SOURCE_DIR}/main/wifi_setup"
    "${CMAKE_SOURCE_DIR}/main/status_display")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

project(borealis-${BOREALIS_MODEL})

idf_build_set_property(COMPILE_DEFINITIONS
    "BOREALIS_MODEL=\"${BOREALIS_MODEL}\";BOREALIS_MODEL_NAME=\"${BOREALIS_MODEL_NAME}\"" APPEND)

idf_build_set_property(CXX_COMPILE_OPTIONS "-std=gnu++17;-Os;-DCHIP_HAVE_CONFIG_H" APPEND)
idf_build_set_property(C_COMPILE_OPTIONS "-Os" APPEND)
# For RISCV chips, project_include.cmake sets -Wno-format, but does not clear various
# flags that depend on -Wformat
idf_build_set_property(COMPILE_OPTIONS "-Wno-format-nonliteral;-Wno-format-security" APPEND)
