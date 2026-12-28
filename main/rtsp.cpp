#include "rtsp.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <fcntl.h>
#include <unistd.h>
#include <string>
#include <string_view>

#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_rom_md5.h"
#include "esp_timer.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "mbedtls/base64.h"

namespace {
using std::string;
using View = std::string_view;
constexpr size_t kMaxFrame = 768 * 1024;
constexpr auto kIoError = "Camera timed out or closed the connection.";
constexpr auto kBadStream = "Invalid RTSP stream. Check the camera URL.";
constexpr auto kAuthError = "Camera rejected the login. Check the camera account and password.";

View trim(View v)
{
    const auto first = v.find_first_not_of(" \t\r\n");
    if (first == View::npos) return {};
    return v.substr(first, v.find_last_not_of(" \t\r\n") - first + 1);
}

View take(View& v, char delimiter)
{
    const auto end = v.find(delimiter);
    View item = v.substr(0, end);
    v.remove_prefix(end == View::npos ? v.size() : end + 1);
    return item;
}

bool equal(View a, View b)
{
    return a.size() == b.size() && strncasecmp(a.data(), b.data(), a.size()) == 0;
}

int number(View s, int fallback = -1)
{
    int result = 0;
    if (s.empty()) return fallback;
    for (char c : s) {
        if (c < '0' || c > '9' || result > 1000000) return fallback;
        result = 10 * result + (c - '0');
    }
    return result;
}

string header(View headers, View key)
{
    while (!headers.empty()) {
        auto line = take(headers, '\n');
        if (equal(take(line, ':'), key)) return string(trim(line));
    }
    return {};
}

struct Address {
    string host, port = "554", origin;
    bool parse(View url)
    {
        if (!url.starts_with("rtsp://") || url.size() > 1024) return false;
        for (unsigned char c : url) if (c <= 32 || c >= 127 || c == '#' || c == '"') return false;
        url.remove_prefix(7);
        View authority = url.substr(0, url.find_first_of("/?"));
        if (authority.empty() || authority.find('@') != View::npos) return false;
        origin = "rtsp://" + string(authority);
        host = take(authority, ':');
        if (host.empty() || host.size() > 253 ||
            host.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.-_") != string::npos)
            return false;
        if (!authority.empty()) port = authority;
        return origin.back() != ':' && number(port) > 0 && number(port) <= 65535;
    }
};

// RFC 2617 Digest is still used by RTSP 1.0 cameras, with or without qop.
string md5(const string& input)
{
    md5_context_t ctx;
    uint8_t digest[16];
    esp_rom_md5_init(&ctx);
    esp_rom_md5_update(&ctx, reinterpret_cast<const uint8_t*>(input.data()), input.size());
    esp_rom_md5_final(digest, &ctx);
    char hex[33];
    for (size_t i = 0; i < sizeof(digest); ++i) std::snprintf(hex + 2*i, 3, "%02x", digest[i]);
    return hex;
}

string field(View input, View name)
{
    while (!input.empty()) {
        const auto key = trim(take(input, '='));
        input = trim(input);
        View value;
        if (input.starts_with('"')) {
            input.remove_prefix(1);
            value = take(input, '"');
            take(input, ',');
        } else {
            value = trim(take(input, ','));
        }
        if (equal(key, name)) return string(value);
    }
    return {};
}

string quote(View text)
{
    string result = "\"";
    for (char c : text) {
        if (c == '"' || c == '\\') result += '\\';
        result += c;
    }
    return result + '"';
}

struct Login {
    string user, password, challenge;
    unsigned count = 0;

    string authorization(const string& method, const string& uri)
    {
        View params = challenge;
        auto scheme = take(params, ' ');
        if (equal(scheme, "Basic")) {
            const auto plain = user + ":" + password;
            string encoded(4 * ((plain.size()+2)/3) + 1, '\0');
            size_t len = 0;
            if (mbedtls_base64_encode(reinterpret_cast<uint8_t*>(encoded.data()), encoded.size(),
                &len, reinterpret_cast<const uint8_t*>(plain.data()), plain.size())) return {};
            encoded.resize(len);
            return "Basic " + encoded;
        }
        if (!equal(scheme, "Digest")) return {};
        auto realm = field(params, "realm"), nonce = field(params, "nonce");
        auto qop = field(params, "qop"), opaque = field(params, "opaque"), algo = field(params, "algorithm");
        if (nonce.empty() || (!algo.empty() && !equal(algo, "MD5"))) return {};
        string prefix = md5(user + ":" + realm + ":" + password) + ":" + nonce + ":";
        string extra;
        if (!qop.empty()) {
            View choices = qop;
            bool auth = false;
            while (!choices.empty()) if (equal(trim(take(choices, ',')), "auth")) auth = true;
            if (!auth) return {};
            char nc[9], cnonce[17];
            std::snprintf(nc, sizeof(nc), "%08x", ++count);
            std::snprintf(cnonce, sizeof(cnonce), "%08x%08x", unsigned(esp_random()), unsigned(esp_random()));
            prefix += string(nc) + ":" + cnonce + ":auth:";
            extra = string(", qop=auth, nc=") + nc + ", cnonce=" + quote(cnonce);
        }
        if (!opaque.empty()) extra += ", opaque=" + quote(opaque);
        return "Digest username=" + quote(user) + ", realm=" + quote(realm) + ", nonce=" +
               quote(nonce) + ", uri=" + quote(uri) + ", response=" +
               quote(md5(prefix + md5(method + ":" + uri))) + ", algorithm=MD5" + extra;
    }
};

struct Track {
    int payload = -1;
    string control, sets;
    bool parse(View sdp)
    {
        bool video = false;
        while (!sdp.empty()) {
            auto line = trim(take(sdp, '\n'));
            if (line.starts_with("m=")) {
                if (payload >= 0) break;
                video = line.starts_with("m=video ");
                control.clear();
                sets.clear();
            } else if (video && line.starts_with("a=control:")) {
                control = trim(line.substr(10));
            } else if (video && line.starts_with("a=rtpmap:")) {
                line.remove_prefix(9);
                int id = number(take(line, ' '));
                if (equal(trim(line).substr(0,5), "H264/")) payload = id;
            } else if (video && line.starts_with("a=fmtp:")) {
                constexpr View key = "sprop-parameter-sets=";
                auto pos = line.find(key);
                if (pos != View::npos) {
                    line.remove_prefix(pos + key.size());
                    sets = trim(take(line, ';'));
                }
            }
        }
        return payload >= 0 && payload <= 127 && control.find_first_of(" \r\n") == string::npos;
    }
};

uint16_t be16(const uint8_t* p) { return (p[0] << 8) | p[1]; }

// Reassemble complete Annex B access units from RFC 6184 packets.
struct Assembler {
    uint8_t* bytes = static_cast<uint8_t*>(heap_caps_malloc(kMaxFrame + 64, MALLOC_CAP_SPIRAM));
    size_t used = 0;
    size_t config_size = 0;
    bool fragment = false, have_sequence = false, waiting_idr = true, picture = false, idr = false;
    uint16_t expected = 0;
    uint32_t timestamp = 0, clock_start = 0;
    int64_t local_start = 0;
    ~Assembler() { free(bytes); }

    bool append(const uint8_t* data, size_t length)
    {
        if (length > kMaxFrame - used) return false;
        memcpy(bytes + used, data, length);
        used += length;
        return true;
    }

    bool nal(const uint8_t* data, size_t length)
    {
        static constexpr uint8_t start[] = {0,0,0,1};
        if (!length) return false;
        const unsigned type = data[0] & 31;
        if (type == 5) idr = true;
        if (type == 5 || type == 1) picture = true;
        return append(start, 4) && append(data, length);
    }

    bool parameters(View sets)
    {
        while (!sets.empty()) {
            auto item = trim(take(sets, ','));
            uint8_t data[1024];
            size_t length = 0;
            if (mbedtls_base64_decode(data, sizeof(data), &length,
                 reinterpret_cast<const uint8_t*>(item.data()), item.size()) || !nal(data, length)) return false;
        }
        config_size = used;
        return true;
    }

    const char* push(const uint8_t* packet, size_t len, int payload, VideoSink& sink)
    {
        if (len < 12 || (packet[0] >> 6) != 2 || (packet[1] & 127) != payload) return nullptr;
        size_t offset = 12 + 4 * (packet[0] & 15);
        if (packet[0] & 16) {
            if (offset + 4 > len) return kBadStream;
            offset += 4 + 4 * be16(packet + offset + 2);
        }
        if (packet[0] & 32) {
            if (packet[len-1] > len) return kBadStream;
            len -= packet[len-1];
        }
        if (offset >= len) return kBadStream;
        const uint16_t seq = be16(packet + 2);
        const uint32_t time = (uint32_t(be16(packet + 4)) << 16) | be16(packet + 6);
        if (have_sequence && (seq != expected || ((fragment || picture) && time != timestamp))) {
            used = config_size;
            fragment = picture = idr = false;
            waiting_idr = true;
        }
        have_sequence = true;
        expected = seq + 1;
        timestamp = time;
        auto* p = packet + offset;
        size_t size = len - offset;
        const int type = p[0] & 31;
        constexpr auto large = "Video frame too large. Try the camera's lower resolution stream.";
        if (type > 0 && type <= 23) {
            if (!nal(p, size)) return large;
        } else if (type == 24) { // STAP-A
            ++p;
            --size;
            while (size) {
                if (size < 2) return kBadStream;
                const size_t n = be16(p);
                if (!n || n + 2 > size) return kBadStream;
                if (!nal(p + 2, n)) return large;
                p += n + 2;
                size -= n + 2;
            }
        } else if (type == 28) { // FU-A
            if (size < 3) return kBadStream;
            if (p[1] & 128) {
                const uint8_t first = (p[0] & 0xe0) | (p[1] & 31);
                if (!nal(&first, 1)) return large;
                fragment = true;
            }
            if (!fragment) return nullptr;
            if (!append(p + 2, size - 2)) return large;
            if (p[1] & 64) fragment = false;
        } else {
            return "Unsupported H.264 packet format.";
        }
        if (!(packet[1] & 128) || fragment || !picture) return nullptr;
        // TCP preserves every frame. When the decoder falls behind the 90 kHz
        // RTP clock, catch up at a keyframe instead of accumulating live delay.
        const auto now = esp_timer_get_time();
        const auto elapsed = int64_t(int32_t(time - clock_start)) * 1000000 / 90000;
        if (!waiting_idr && now - local_start > elapsed + 800000) waiting_idr = true;
        if (idr) {
            if (waiting_idr || elapsed > 60000000) {
                clock_start = time;
                local_start = now;
            }
            waiting_idr = false;
        }
        const char* error = nullptr;
        if (!waiting_idr) {
            memset(bytes + used, 0, 64);
            error = sink.frame(bytes, used);
            config_size = 0;
        }
        picture = idr = false;
        used = config_size;
        return error;
    }
};

struct Session {
    VideoSink& sink;
    Login login;
    int fd = -1;
    unsigned sequence = 0;
    string session, headers, body;
    uint8_t buffer[4096];
    size_t pos = 0, end = 0;

    Session(VideoSink& sink, const Camera& camera) : sink(sink), login{camera.user, camera.password, {}} {}
    ~Session() { if (fd >= 0) close(fd); }

    bool ready(bool write, int64_t deadline)
    {
        while (!sink.cancelled() && esp_timer_get_time() < deadline) {
            fd_set set;
            FD_ZERO(&set);
            FD_SET(fd, &set);
            timeval tv{0, 200000};
            int n = select(fd+1, write ? nullptr : &set, write ? &set : nullptr, nullptr, &tv);
            if (n) return n > 0;
        }
        return false;
    }

    bool open(const Address& address)
    {
        addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo(address.host.c_str(), address.port.c_str(), &hints, &res)) return false;
        fd = socket(AF_INET, SOCK_STREAM, 0);
        bool ok = false;
        if (fd >= 0 && fcntl(fd, F_SETFL, O_NONBLOCK) == 0) {
            ok = connect(fd, res->ai_addr, res->ai_addrlen) == 0;
            if (!ok && errno == EINPROGRESS && ready(true, esp_timer_get_time()+6000000)) {
                int error = 0;
                socklen_t size = sizeof(error);
                ok = getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) == 0 && !error;
            }
        }
        freeaddrinfo(res);
        return ok;
    }

    bool read(void* dest, size_t size, int64_t deadline)
    {
        auto* out = static_cast<uint8_t*>(dest);
        while (size) {
            if (pos == end) {
                if (!ready(false, deadline)) return false;
                int n = recv(fd, buffer, sizeof(buffer), 0);
                if (n < 0 && errno == EWOULDBLOCK) continue;
                if (n <= 0) return false;
                pos = 0;
                end = n;
            }
            size_t n = std::min(size, end-pos);
            memcpy(out, buffer + pos, n);
            out += n;
            pos += n;
            size -= n;
        }
        return true;
    }

    bool send_request(const string& method, const string& url, const string& extra = {})
    {
        string msg = method + " " + url + " RTSP/1.0\r\nCSeq: " + std::to_string(++sequence)
                     + "\r\nUser-Agent: PanPilot\r\n" + extra;
        if (!session.empty()) msg += "Session: " + session + "\r\n";
        if (!login.challenge.empty()) {
            auto auth = login.authorization(method, url);
            if (auth.empty()) return false;
            msg += "Authorization: " + auth + "\r\n";
        }
        msg += "\r\n";
        size_t sent = 0;
        const auto deadline = esp_timer_get_time()+3000000;
        while (sent < msg.size()) {
            const int n = send(fd, msg.data()+sent, msg.size()-sent, 0);
            if (n < 0 && errno == EWOULDBLOCK && ready(true, deadline)) continue;
            if (n <= 0) return false;
            sent += n;
        }
        return true;
    }

    int response(char first, int64_t deadline)
    {
        headers.assign(1, first);
        while (!headers.ends_with("\r\n\r\n")) {
            char c;
            if (headers.size() >= 8192 || !read(&c, 1, deadline)) return -1;
            headers += c;
        }
        if (!headers.starts_with("RTSP/1.0 ") || headers.size() < 12) return -1;
        const auto length = header(headers, "Content-Length");
        int size = length.empty() ? 0 : number(length);
        if (size < 0 || size > 16384) return -1;
        body.resize(size);
        if (!read(body.data(), size, deadline)) return -1;
        return number(View(headers).substr(9, 3));
    }

    const char* request(const string& method, const string& url, const string& extra)
    {
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!send_request(method, url, extra)) return kIoError;
            const auto deadline = esp_timer_get_time()+6000000;
            char first;
            if (!read(&first, 1, deadline)) return kIoError;
            const int code = response(first, deadline);
            if (code == 200) return nullptr;
            if (code == 404) return "Camera stream not found. Check the path, for example /stream2.";
            if (code == 461) return "Camera does not accept RTSP over TCP.";
            if (code == 403 || (code == 401 && (attempt || login.user.empty()))) return kAuthError;
            if (code != 401) return kBadStream;
            login.challenge = header(headers, "WWW-Authenticate");
            login.count = 0;
            if (login.challenge.empty()) return kAuthError;
        }
        return kAuthError;
    }

    const char* stream(const string& url, int channel, const Track& track, int interval)
    {
        auto* packet = static_cast<uint8_t*>(heap_caps_malloc(65536, MALLOC_CAP_SPIRAM));
        std::unique_ptr<uint8_t, decltype(&free)> owner(packet, free);
        Assembler frame;
        if (!packet || !frame.bytes) return "Insufficient video memory.";
        if (!frame.parameters(track.sets)) return kBadStream;
        int64_t keepalive = esp_timer_get_time() + interval;
        while (!sink.cancelled()) {
            const auto now = esp_timer_get_time();
            if (sink.stalled()) return "No decodable video. Try a lower resolution H.264 stream.";
            if (now >= keepalive) {
                if (!send_request("OPTIONS", url)) return kIoError;
                keepalive = now + interval;
            }
            const auto deadline = now + 8000000;
            char first;
            if (!read(&first, 1, deadline)) return kIoError;
            if (first != '$') {
                if (response(first, deadline) < 0) return kIoError;
                continue;
            }
            uint8_t prefix[3];
            if (!read(prefix, sizeof(prefix), deadline)) return kIoError;
            size_t length = be16(prefix + 1);
            if (!read(packet, length, deadline)) return kIoError;
            if (prefix[0] == channel) {
                if (auto error = frame.push(packet, length, track.payload, sink)) return error;
            }
        }
        return nullptr;
    }
};
} // namespace

bool valid_rtsp_url(const char* url)
{
    return Address{}.parse(url);
}

const char* play_rtsp(const Camera& camera, VideoSink& sink)
{
    Address address;
    if (!address.parse(camera.url)) return kBadStream;
    Session client(sink, camera);
    if (!client.open(address)) return "Cannot reach the camera. Check the address, port and Wi-Fi.";
    const string url = camera.url;
    if (auto e = client.request("DESCRIBE", url, "Accept: application/sdp\r\n")) return e;
    Track track;
    if (!track.parse(client.body)) return "No H.264 video track. Select H.264 on the camera.";
    string base = header(client.headers, "Content-Base");
    if (!base.starts_with("rtsp://")) base = url;
    if (!base.ends_with('/')) base += '/';
    string target = track.control;
    if (target.empty() || target == "*") target = url;
    else if (target.starts_with('/')) target = address.origin + target;
    else if (!target.starts_with("rtsp://")) target = base + target;
    if (auto e = client.request("SETUP", target,
        "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n")) return e;
    const auto session = header(client.headers, "Session");
    View params = session;
    client.session = trim(take(params, ';'));
    if (client.session.empty()) return kBadStream;
    int timeout = 60;
    while (!params.empty()) {
        auto item = trim(take(params, ';'));
        if (item.starts_with("timeout=")) timeout = number(item.substr(8), 60);
    }
    const auto transport = header(client.headers, "Transport");
    auto pos = transport.find("interleaved=");
    if (pos == string::npos) return "Camera did not negotiate interleaved TCP video.";
    View channels = View(transport).substr(pos + 12);
    const int channel = number(take(channels, '-'));
    if (channel < 0 || channel > 255) return kBadStream;
    if (auto e = client.request("PLAY", url, "Range: npt=0.000-\r\n")) return e;
    sink.waiting();
    const char* result = client.stream(url, channel, track, std::clamp(timeout/2, 2, 20) * 1000000);
    client.send_request("TEARDOWN", url);
    return result;
}
