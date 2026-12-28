#include "board.h"

#include "bsp/esp32_p4_wifi6_touch_lcd_4b.h"
#include "driver/gpio.h"
#include "esp_log.h"

#ifndef BOARD_WAVESHARE86
#error "Incorrect board configuration for Waveshare 86"
#endif
#ifndef CONFIG_IDF_TARGET_ESP32P4
#error "Waveshare 86 requires ESP32-P4"
#endif

esp_err_t board_init(void)
{
    ESP_LOGI("BOARD", "Initialising Waveshare ESP32-P4-86-Panel-ETH-2RO");
    return gpio_hold_dis(BSP_LCD_BACKLIGHT);
}
