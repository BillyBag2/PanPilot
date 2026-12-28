#pragma once

#include "esp_err.h"

esp_err_t board_init(void);

#ifdef BOARD_TAB5
void board_show_wifi(const char* step, const char* title, const char* instructions,
                     const char* detail, const char* qr, bool can_retry);
#endif

#if BOARD_WIFI_HOSTED
esp_err_t board_start_hosted_wifi(void);
#endif
