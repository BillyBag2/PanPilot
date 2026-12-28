#include "board.h"

#include "esp_log.h"

#ifndef BOARD_WAVESHARE185C
#error "Incorrect board configuration for Waveshare 1.85C"
#endif
#ifndef CONFIG_IDF_TARGET_ESP32S3
#error "Waveshare 1.85C requires ESP32-S3"
#endif

esp_err_t board_init(void)
{
    ESP_LOGI("BOARD", "Initialising Waveshare ESP32-S3-Touch-LCD-1.85C V2");
    return ESP_OK;
}
