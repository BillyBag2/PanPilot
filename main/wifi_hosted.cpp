#include "board.h"

#if BOARD_WIFI_HOSTED
#include "esp_hosted.h"
#include "esp_log.h"

esp_err_t board_start_hosted_wifi(void)
{
    const int init_result = esp_hosted_init();
    if (init_result != 0) {
        ESP_LOGE("PanPilotWiFi", "ESP-Hosted initialization failed: %d", init_result);
        return ESP_FAIL;
    }

    const int link_result = esp_hosted_connect_to_slave();
    if (link_result != 0) {
        ESP_LOGE("PanPilotWiFi", "ESP-Hosted radio link failed: %d", link_result);
        return ESP_FAIL;
    }
    return ESP_OK;
}
#endif
