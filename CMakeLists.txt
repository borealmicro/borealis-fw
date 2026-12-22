# The following lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.5)

# The firmware version, as the app, Home Assistant and Matter see it. Bump
# it for every release: the app offers an update when a GitHub release's tag
# (v<version>) is newer.
set(PROJECT_VER "1.4.0")
set(PROJECT_VER_NUMBER 6)

# Which board to build for, as named in borealis-hw (borealis-<board>). A1 is
# the default; build for another with its argument file, e.g.
#   idf.py @boards/S1.args build
if(NOT BOREALIS_BOARD)
    set(BOREALIS_BOARD "A1")
endif()

# The model picks its firmware in a release's manifest.json; the project name
# (borealis-<model>) is checked before an update is accepted, so a controller
# never takes another variant's firmware.
if(BOREALIS_BOARD STREQUAL "A1")
    set(BOREALIS_MODEL "aurora")
    set(BOREALIS_MODEL_NAME "Borealis for Nanoleaf Aurora")
    set(BOREALIS_LOCK_FILE "dependencies.lock")
elseif(BOREALIS_BOARD STREQUAL "S1")
    set(BOREALIS_MODEL "shapes")
    set(BOREALIS_MODEL_NAME "Borealis for Nanoleaf Shapes")
    set(BOREALIS_LOCK_FILE "dependencies.lock.esp32s3")
else()
    message(FATAL_ERROR "Unknown BOREALIS_BOARD '${BOREALIS_BOARD}' (A1 or S1)")
endif()

# Settings every board shares, then the board's own.
set(SDKCONFIG_DEFAULTS
    "${CMAKE_SOURCE_DIR}/sdkconfig.defaults"
    "${CMAKE_SOURCE_DIR}/boards/${BOREALIS_BOARD}.defaults")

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

# Simulated Shapes panels, for tests: see test_apps/mock_panels.
if(BOREALIS_MOCK_PANELS)
    list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_SOURCE_DIR}/test_apps/mock_panels")
    list(APPEND SDKCONFIG_DEFAULTS "${CMAKE_SOURCE_DIR}/test_apps/mock_panels/mock.defaults")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# The lock file records the chip, so each chip has its own.
idf_build_set_property(DEPENDENCIES_LOCK "${BOREALIS_LOCK_FILE}")

project(borealis-${BOREALIS_MODEL})

idf_build_set_property(COMPILE_DEFINITIONS
    "BOREALIS_MODEL=\"${BOREALIS_MODEL}\";BOREALIS_MODEL_NAME=\"${BOREALIS_MODEL_NAME}\";BOREALIS_BOARD=\"${BOREALIS_BOARD}\"" APPEND)

if(BOREALIS_MOCK_PANELS)
    idf_build_set_property(COMPILE_DEFINITIONS "BOREALIS_MOCK_PANELS=1" APPEND)
endif()

idf_build_set_property(CXX_COMPILE_OPTIONS "-std=gnu++17;-Os;-DCHIP_HAVE_CONFIG_H" APPEND)
idf_build_set_property(C_COMPILE_OPTIONS "-Os" APPEND)
# For RISCV chips, project_include.cmake sets -Wno-format, but does not clear various
# flags that depend on -Wformat
idf_build_set_property(COMPILE_OPTIONS "-Wno-format-nonliteral;-Wno-format-security" APPEND)
