include(${CMAKE_CURRENT_LIST_DIR}/../cmake/boards.cmake)

set(BOARD_SOURCE "boards/${MY_BOARD}/board.cpp")
if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/${BOARD_SOURCE}")
    message(FATAL_ERROR "Missing board implementation for '${MY_BOARD}'")
endif()

set(PRIVATE_REQUIRES)
set(BOARD_SOURCES)
if(BOARD_WIFI_HOSTED)
    list(APPEND PRIVATE_REQUIRES esp_hosted esp_wifi_remote)
    list(APPEND BOARD_SOURCES "wifi_hosted.cpp")
endif()
if(MY_BOARD STREQUAL "tab5")
    list(APPEND PRIVATE_REQUIRES m5stack_tab5 esp_io_expander lvgl)
elseif(MY_BOARD STREQUAL "waveshare86")
    list(APPEND PRIVATE_REQUIRES esp32_p4_wifi6_touch_lcd_4b esp_driver_gpio)
endif()

idf_component_register(
    SRCS
        "main.cpp"
        "wifi_setup.cpp"
        ${BOARD_SOURCES}
        "${BOARD_SOURCE}"
    INCLUDE_DIRS
        "."
    REQUIRES
        esp_event
        esp_hw_support
        esp_http_server
        esp_netif
        esp_timer
        esp_wifi
        lwip
        mdns
        nvs_flash
        qrcode
    PRIV_REQUIRES
        ${PRIVATE_REQUIRES}
    EMBED_TXTFILES
        "wifi.html"
)

target_compile_definitions(
    ${COMPONENT_LIB}
    PRIVATE
        ${MY_BOARD_DEFINE}=1
        BOARD_WIFI_HOSTED=${BOARD_WIFI_HOSTED}
)
