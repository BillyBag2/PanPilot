#include "video.h"
#include "rtsp.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

#include "bsp/m5stack_tab5.h"
#include "codec_api.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

namespace {
TaskHandle_t player;
portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
Camera pending;
std::atomic<unsigned> generation{0};
char status[80] = "Stopped";

uint16_t rgb565(int y, int u, int v)
{
    const int luma = 298 * (y - 16) + 128;
    const auto r = std::clamp((luma + 409*v) >> 8, 0, 255);
    const auto g = std::clamp((luma - 100*u - 208*v) >> 8, 0, 255);
    const auto b = std::clamp((luma + 516*u) >> 8, 0, 255);
    return ((r & 248) << 8) | ((g & 252) << 3) | (b >> 3);
}

// LVGL reads one frame while the worker converts the other outside the UI lock.
struct Frame {
    lv_image_dsc_t image{};
    uint16_t* pixels = nullptr;
    ~Frame() { free(pixels); }

    bool convert(uint8_t* planes[], const SSysMEMBuffer& info)
    {
        const int w = info.iWidth, h = info.iHeight;
        if (w != image.header.w || h != image.header.h) {
            free(pixels);
            pixels = static_cast<uint16_t*>(heap_caps_malloc(w*h*2, MALLOC_CAP_SPIRAM));
            if (!pixels) return false;
            image.header.magic = LV_IMAGE_HEADER_MAGIC;
            image.header.cf = LV_COLOR_FORMAT_RGB565;
            image.header.w = w;
            image.header.h = h;
            image.header.stride = w * 2;
            image.data_size = w*h*2;
            image.data = reinterpret_cast<uint8_t*>(pixels);
        }
        for (int row = 0; row < h; ++row) {
            const auto* y = planes[0] + row * info.iStride[0];
            const auto* u = planes[1] + (row / 2) * info.iStride[1];
            const auto* v = planes[2] + (row / 2) * info.iStride[1];
            auto* dest = pixels + row*w;
            for (int x = 0; x < w; ++x) {
                dest[x] = rgb565(y[x], u[x/2] - 128, v[x/2] - 128);
            }
        }
        return true;
    }
};

struct Player final : VideoSink {
    unsigned id;
    ISVCDecoder* decoder = nullptr;
    Frame frames[2];
    int back = 0;
    int64_t last_frame = 0;
    lv_obj_t* image = nullptr;

    explicit Player(unsigned version) : id(version) {}
    ~Player()
    {
        if (image) {
            bsp_display_lock(0);
            lv_obj_delete(image);
            for (auto& f : frames) lv_image_cache_drop(&f.image);
            bsp_display_unlock();
        }
        if (decoder) {
            decoder->Uninitialize();
            WelsDestroyDecoder(decoder);
        }
    }

    bool cancelled() const override { return generation.load() != id; }
    void report(const char* message, int width = 0, int height = 0)
    {
        portENTER_CRITICAL(&lock);
        if (!cancelled()) {
            if (width > 0 && height > 0) std::snprintf(status, sizeof(status), "%s · %dx%d", message, width, height);
            else std::snprintf(status, sizeof(status), "%s", message);
        }
        portEXIT_CRITICAL(&lock);
    }

    void waiting() override
    {
        last_frame = esp_timer_get_time();
        report("Waiting for a keyframe");
    }

    bool stalled() const override { return esp_timer_get_time() - last_frame > 15000000; }

    const char* frame(const uint8_t* data, size_t size) override
    {
        if (!decoder) {
            if (WelsCreateDecoder(&decoder) || !decoder) return "Could not create the H.264 decoder.";
            SDecodingParam options{};
            options.uiTargetDqLayer = 255;
            options.eEcActiveIdc = ERROR_CON_SLICE_MV_COPY_CROSS_IDR_FREEZE_RES_CHANGE;
            options.sVideoProperty.size = sizeof(options.sVideoProperty);
            options.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_AVC;
            if (decoder->Initialize(&options)) return "Could not initialise the H.264 decoder.";
        }
        uint8_t* planes[3]{};
        SBufferInfo info{};
        const auto result = decoder->DecodeFrameNoDelay(data, size, planes, &info);
        if (result & dsOutOfMemory) return "Insufficient memory. Try the camera's lower resolution stream.";
        if (!info.iBufferStatus || cancelled()) return nullptr;
        const auto& fmt = info.UsrData.sSystemBuffer;
        if (fmt.iWidth < 1 || fmt.iHeight < 1 || fmt.iWidth > 1920 || fmt.iHeight > 1088 ||
            fmt.iStride[0] < fmt.iWidth || fmt.iStride[1] < (fmt.iWidth+1)/2 ||
            !planes[0] || !planes[1] || !planes[2]) return "Unsupported frame size. Try /stream2.";
        if (!frames[back].convert(planes, fmt)) return "Could not allocate video frames.";
        if (!bsp_display_lock(0)) return "Display unavailable.";
        if (!image) {
            image = lv_image_create(lv_screen_active());
            lv_obj_set_size(image, lv_pct(100), lv_pct(100));
            lv_obj_center(image);
            lv_obj_set_style_bg_color(image, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(image, LV_OPA_COVER, 0);
            lv_image_set_inner_align(image, LV_IMAGE_ALIGN_CONTAIN);
            lv_image_set_antialias(image, false);
            lv_obj_set_clickable(image, true);
            lv_obj_add_event_cb(image, [](lv_event_t*) { video_stop(); }, LV_EVENT_CLICKED, nullptr);
        }
        lv_image_cache_drop(&frames[back].image);
        lv_image_set_src(image, &frames[back].image);
        back ^= 1;
        bsp_display_unlock();
        last_frame = esp_timer_get_time();
        report("Playing", fmt.iWidth, fmt.iHeight);
        vTaskDelay(1);
        return nullptr;
    }
};

void run(void*)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        Camera camera;
        portENTER_CRITICAL(&lock);
        const auto id = generation.load();
        camera = pending;
        pending = {};
        portEXIT_CRITICAL(&lock);
        if (!camera.url[0]) continue;
        Player session(id);
        auto error = play_rtsp(camera, session);
        session.report(error ? error : "Stopped");
        camera = {};
    }
}

void command(const Camera* camera)
{
    portENTER_CRITICAL(&lock);
    if (camera) pending = *camera;
    else pending = {};
    ++generation;
    std::snprintf(status, sizeof(status), "%s", camera ? "Connecting" : "Stopped");
    portEXIT_CRITICAL(&lock);
    xTaskNotifyGive(player);
}
} // namespace

esp_err_t video_init()
{
    return xTaskCreatePinnedToCoreWithCaps(run, "rtsp", 64*1024, nullptr, 3, &player, 1,
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS
        ? ESP_OK : ESP_ERR_NO_MEM;
}

void video_status(char* output, size_t output_size)
{
    if (!output || !output_size) return;
    portENTER_CRITICAL(&lock);
    std::snprintf(output, output_size, "%s", status);
    portEXIT_CRITICAL(&lock);
}

bool video_start(const char* url, const char* user, const char* password)
{
    Camera camera;
    if (!valid_rtsp_url(url) || strlen(user) >= sizeof(camera.user) ||
        strlen(password) >= sizeof(camera.password)) return false;
    strcpy(camera.url, url);
    strcpy(camera.user, user);
    strcpy(camera.password, password);
    command(&camera);
    return true;
}

void video_stop()
{
    if (player) command(nullptr);
}
