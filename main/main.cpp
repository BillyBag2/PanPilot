#include "board.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "wifi_setup.h"

namespace {
constexpr char kTag[] = "PanPilot";

void initialize_nvs()
{
    esp_err_t result = nvs_flash_init();
    if (result == ESP_ERR_NVS_NO_FREE_PAGES || result == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        result = nvs_flash_init();
    }
    ESP_ERROR_CHECK(result);
}
} // namespace

extern "C" void app_main(void)
{
    ESP_LOGI(kTag, "Hello from PanPilot!");
    initialize_nvs();
    ESP_ERROR_CHECK(board_init());
    ESP_ERROR_CHECK(wifi_setup_start());
    ESP_LOGI(kTag, "Hello World application ready");
}
