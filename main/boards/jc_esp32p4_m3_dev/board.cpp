#include "board.h"

#include "esp_log.h"

#ifndef BOARD_JC_ESP32P4_M3_DEV
#error "Incorrect board configuration for JC-ESP32P4-M3-DEV"
#endif
#ifndef CONFIG_IDF_TARGET_ESP32P4
#error "JC-ESP32P4-M3-DEV requires ESP32-P4"
#endif
#if !CONFIG_ESP_HOSTED_HOST_TRANSPORT_BUS_SDIO
#error "JC-ESP32P4-M3-DEV Wi-Fi requires ESP-Hosted over SDIO"
#endif

esp_err_t board_init(void)
{
    ESP_LOGI("BOARD", "Initialising GUITION JC-ESP32P4-M3-DEV");
    return ESP_OK;
}
