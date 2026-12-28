#include "board.h"

#include "esp_log.h"

#ifndef BOARD_ESP32_S31_CB_V1_1
#error "Incorrect board configuration for ESP32-S31 CB V1.1"
#endif
#ifndef CONFIG_IDF_TARGET_ESP32S31
#error "ESP32-S31 CB V1.1 requires ESP32-S31"
#endif

esp_err_t board_init(void)
{
    ESP_LOGI("BOARD", "Initialising Waiken-Smart ESP32-S31 CB V1.1");
    return ESP_OK;
}
