set(SUPPORTED_BOARDS
    waveshare86
    tab5
    jc_esp32p4_m3_dev
    esp32_s31_cb_v1_1
    waveshare185c
    esp32_4848s040
)

set(BOARD_TARGET_waveshare86 esp32p4)
set(BOARD_TARGET_tab5 esp32p4)
set(BOARD_TARGET_jc_esp32p4_m3_dev esp32p4)
set(BOARD_TARGET_esp32_s31_cb_v1_1 esp32s31)
set(BOARD_TARGET_waveshare185c esp32s3)
set(BOARD_TARGET_esp32_4848s040 esp32s3)

set(BOARD_WIFI_HOSTED_waveshare86 1)
set(BOARD_WIFI_HOSTED_tab5 1)
set(BOARD_WIFI_HOSTED_jc_esp32p4_m3_dev 1)
set(BOARD_WIFI_HOSTED_esp32_s31_cb_v1_1 0)
set(BOARD_WIFI_HOSTED_waveshare185c 0)
set(BOARD_WIFI_HOSTED_esp32_4848s040 0)

set(MY_BOARD "$ENV{MY_BOARD}")
if(MY_BOARD STREQUAL "" AND DEFINED PANPILOT_CONFIGURED_BOARD)
    set(MY_BOARD "${PANPILOT_CONFIGURED_BOARD}")
endif()
if(MY_BOARD STREQUAL "" AND DEFINED BUILD_DIR AND NOT BUILD_DIR STREQUAL "")
    # ESP-IDF loads component CMakeLists.txt in a separate configure pass. The
    # preset environment is not guaranteed to be forwarded there, but BUILD_DIR
    # is included in ESP-IDF's generated component properties.
    get_filename_component(MY_BOARD "${BUILD_DIR}" NAME)
endif()
if(MY_BOARD STREQUAL "")
    message(FATAL_ERROR "MY_BOARD is not set. Select an ESP-IDF project configuration.")
endif()

if(NOT MY_BOARD IN_LIST SUPPORTED_BOARDS)
    message(FATAL_ERROR "Unsupported board '${MY_BOARD}'. Supported boards: ${SUPPORTED_BOARDS}")
endif()

set(ENV{MY_BOARD} "${MY_BOARD}")
set(BOARD_WIFI_HOSTED "${BOARD_WIFI_HOSTED_${MY_BOARD}}")
string(TOUPPER "${MY_BOARD}" MY_BOARD_UPPER)
string(REGEX REPLACE "[^A-Z0-9_]" "_" MY_BOARD_UPPER "${MY_BOARD_UPPER}")
set(MY_BOARD_DEFINE "BOARD_${MY_BOARD_UPPER}")

function(pnp_validate_board_target)
    set(expected_target "${BOARD_TARGET_${MY_BOARD}}")
    if(NOT IDF_TARGET STREQUAL expected_target)
        message(FATAL_ERROR
            "Board '${MY_BOARD}' requires '${expected_target}', but IDF_TARGET is "
            "'${IDF_TARGET}'. Select the matching project configuration.")
    endif()
    message(STATUS "PanPilot board: ${MY_BOARD}; chip: ${IDF_TARGET}")
endfunction()
