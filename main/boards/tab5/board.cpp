#include "board.h"
#include "wifi_setup.h"

#include <cstring>

#include "bsp/m5stack_tab5.h"
#include "esp_log.h"
#include "esp_io_expander.h"

#ifndef BOARD_TAB5
#error "Incorrect board configuration for M5Stack TAB5"
#endif
#ifndef CONFIG_IDF_TARGET_ESP32P4
#error "M5Stack TAB5 requires ESP32-P4"
#endif
#if !CONFIG_ESP_HOSTED_HOST_TRANSPORT_BUS_SDIO
#error "TAB5 Wi-Fi requires ESP-Hosted over SDIO"
#endif

namespace {
constexpr uint32_t kMint = 0x6CE4BB;
lv_obj_t *step_label, *title_label, *instructions_label, *detail_label, *code, *retry_button;

lv_obj_t* label(lv_obj_t* screen, int y, const lv_font_t* font, uint32_t color)
{
    auto* obj = lv_label_create(screen);
    lv_obj_set_width(obj, 555);
    lv_obj_set_pos(obj, 76, y);
    lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_text_font(obj, font, 0);
    lv_obj_set_style_text_line_space(obj, 8, 0);
    lv_label_set_text(obj, "");
    return obj;
}

esp_err_t start_display()
{
    auto* display = bsp_display_start();
    if (!display || !bsp_display_lock(0)) return ESP_FAIL;
    bsp_display_rotate(display, LV_DISPLAY_ROTATION_90);
    auto* screen = lv_display_get_screen_active(display);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x101827), 0);
    auto* brand = label(screen, 70, &lv_font_montserrat_40, kMint);
    lv_label_set_text(brand, "PanPilot");
    step_label = label(screen, 200, &lv_font_montserrat_24, kMint);
    title_label = label(screen, 251, &lv_font_montserrat_40, 0xffffff);
    instructions_label = label(screen, 340, &lv_font_montserrat_24, 0xc7d4e4);
    detail_label = label(screen, 490, &lv_font_montserrat_24, 0xffffff);
    retry_button = lv_button_create(screen);
    lv_obj_set_pos(retry_button, 76, 600);
    lv_obj_set_size(retry_button, 330, 74);
    lv_obj_set_style_radius(retry_button, 16, 0);
    lv_obj_set_style_bg_color(retry_button, lv_color_hex(kMint), 0);
    auto* caption = lv_label_create(retry_button);
    lv_obj_set_style_text_font(caption, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(caption, lv_color_hex(0x08251f), 0);
    lv_label_set_text(caption, "Retry saved Wi-Fi");
    lv_obj_center(caption);
    lv_obj_add_event_cb(retry_button, [](lv_event_t*) { wifi_setup_retry(); },
                        LV_EVENT_CLICKED, nullptr);
    lv_obj_add_flag(retry_button, LV_OBJ_FLAG_HIDDEN);
    code = lv_qrcode_create(screen);
    lv_qrcode_set_size(code, 384);
    lv_qrcode_set_dark_color(code, lv_color_black());
    lv_qrcode_set_light_color(code, lv_color_white());
    lv_obj_set_style_pad_all(code, 64, 0);
    lv_obj_set_style_bg_color(code, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(code, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(code, 22, 0);
    lv_obj_align(code, LV_ALIGN_RIGHT_MID, -76, 0);
    lv_obj_add_flag(code, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(title_label, "Starting Wi-Fi...");
    bsp_display_unlock();
    return bsp_display_backlight_on();
}
} // namespace

void board_show_wifi(const char* step, const char* title, const char* instructions,
                     const char* detail, const char* qr, bool can_retry)
{
    if (!code || !bsp_display_lock(0)) return;
    lv_label_set_text(step_label, step);
    lv_label_set_text(title_label, title);
    lv_label_set_text(instructions_label, instructions);
    lv_label_set_text(detail_label, detail);
    if (can_retry) lv_obj_remove_flag(retry_button, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(retry_button, LV_OBJ_FLAG_HIDDEN);
    if (qr && lv_qrcode_update(code, qr, std::strlen(qr)) == LV_RESULT_OK) {
        lv_obj_remove_flag(code, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(code, LV_OBJ_FLAG_HIDDEN);
        if (qr) ESP_LOGE("BOARD", "Unable to draw Wi-Fi QR code");
    }
    bsp_display_unlock();
}

esp_err_t board_init(void)
{
    ESP_LOGI("BOARD", "Initialising M5Stack TAB5");
    esp_io_expander_handle_t expander = bsp_io_expander_init();
    if (expander == nullptr) return ESP_FAIL;

    esp_err_t result = esp_io_expander_set_level(expander, IO_EXPANDER_PIN_NUM_0, 0);
    if (result == ESP_OK) {
        result = esp_io_expander_set_output_mode(
            expander, IO_EXPANDER_PIN_NUM_0, IO_EXPANDER_OUTPUT_MODE_PUSH_PULL);
    }
    if (result == ESP_OK) {
        result = esp_io_expander_set_dir(
            expander, IO_EXPANDER_PIN_NUM_0, IO_EXPANDER_OUTPUT);
    }
    if (result == ESP_OK) result = bsp_feature_enable(BSP_FEATURE_WIFI, true);
    if (result == ESP_OK) result = start_display();
    return result;
}
