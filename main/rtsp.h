#pragma once

#include <cstddef>
#include <cstdint>

struct Camera {
    char url[1025]{};
    char user[129]{};
    char password[129]{};
};

struct VideoSink {
    virtual bool cancelled() const = 0;
    virtual void waiting() = 0;
    virtual bool stalled() const = 0;
    virtual const char* frame(const uint8_t* data, size_t size) = 0;
};

bool valid_rtsp_url(const char* url);
const char* play_rtsp(const Camera& camera, VideoSink& sink);
