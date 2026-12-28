#include "board.h"

#include "esp_log.h"

#ifndef BOARD_ESP32_4848S040
#error "Incorrect board configuration for ESP32-4848S040"
#endif
#ifndef CONFIG_IDF_TARGET_ESP32S3
#error "ESP32-4848S040 requires ESP32-S3"
#endif

esp_err_t board_init(void)
{
    ESP_LOGI("BOARD", "Initialising GUITION ESP32-4848S040");
    return ESP_OK;
}
