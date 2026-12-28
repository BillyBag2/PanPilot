cmake_minimum_required(VERSION 3.22)

include(${CMAKE_CURRENT_LIST_DIR}/cmake/boards.cmake)

get_filename_component(board_build_dir "${CMAKE_SOURCE_DIR}/build/${MY_BOARD}" ABSOLUTE)
if(NOT CMAKE_BINARY_DIR STREQUAL board_build_dir)
    message(FATAL_ERROR
        "Board '${MY_BOARD}' requires build directory '${board_build_dir}'. "
        "Select its ESP-IDF project configuration.")
endif()

set(board_sdkconfig "${board_build_dir}/sdkconfig")
if(DEFINED SDKCONFIG)
    get_filename_component(requested_sdkconfig "${SDKCONFIG}" ABSOLUTE)
    if(NOT requested_sdkconfig STREQUAL board_sdkconfig)
        message(FATAL_ERROR "Board '${MY_BOARD}' requires SDKCONFIG='${board_sdkconfig}'.")
    endif()
endif()

set(SDKCONFIG "${board_sdkconfig}" CACHE FILEPATH "Board SDK configuration" FORCE)
set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.${MY_BOARD}" CACHE STRING
    "Board SDK defaults" FORCE)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
pnp_validate_board_target()
set(PANPILOT_CONFIGURED_BOARD "${MY_BOARD}" CACHE INTERNAL
    "Board owning this build directory")
project(PanPilot)

if(MY_BOARD STREQUAL "tab5")
    # Keep the software decoder fast even in the default debug build.
    idf_component_get_property(decoder_lib openh264_decoder COMPONENT_LIB)
    target_compile_options(${decoder_lib} PRIVATE -O2)
endif()
