#pragma once

#include <stddef.h>
#include "esp_err.h"

esp_err_t video_init();
bool video_start(const char* url, const char* user, const char* password);
void video_status(char* output, size_t output_size);
void video_stop();
