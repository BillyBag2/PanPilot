#pragma once

#include "esp_err.h"

esp_err_t video_init();
bool video_start(const char* url, const char* user, const char* password);
const char* video_status();
void video_stop();
