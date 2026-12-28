#include "wifi_setup.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

#include "board.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "mdns.h"
#include "nvs.h"
#ifndef BOARD_TAB5
#include "qrcode.h"
#else
#include "video.h"
#endif

namespace {
constexpr char kTag[] = "PanPilotWiFi";
constexpr char kNvsNamespace[] = "panpilot";
constexpr size_t kSsidMaxLength = 32;
constexpr size_t kPasswordMaxLength = 64;

constexpr char kSetupUrl[] = "http://192.168.4.1/wifi";
extern const char kWifiPage[] asm("_binary_wifi_html_start");

struct Credentials {
    char ssid[kSsidMaxLength + 1];
    char password[kPasswordMaxLength + 1];
};

enum class WifiState { Connected, Ready, Joining, Failed, StorageError };
enum class Event { Retry, PhoneJoined, PhoneLeft, Submit, Disconnected, GotIp };
struct Message {
    Event event;
    Credentials credentials{};
    esp_ip4_addr_t ip{};
};

// The Wi-Fi task owns credentials, retries and the display. The HTTP task
// reserves a single submission until the Wi-Fi task finishes the attempt.
QueueHandle_t s_queue;
Credentials s_saved{};
std::atomic<WifiState> s_state{WifiState::Joining};
bool s_ap_active = false;
char s_setup_ssid[32]{};
char s_setup_password[16]{};
bool s_phone_joined = false;
httpd_handle_t s_http_server = nullptr;
bool s_mdns_started = false;

bool valid_text(std::string_view value, size_t max_length)
{
    if (value.empty() || value.size() > max_length) {
        return false;
    }
    for (unsigned char ch : value) {
        if (ch < 0x20 || ch == 0x7f) {
            return false;
        }
    }
    return true;
}

int hex_digit(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

bool valid_password(std::string_view password)
{
    if (password.empty()) return true;
    if (password.size() < 8 || password.size() > kPasswordMaxLength) return false;
    if (password.size() < kPasswordMaxLength) return true;
    for (char ch : password) {
        if (hex_digit(ch) < 0) return false;
    }
    return true;
}

bool decode_form_component(std::string_view encoded, std::string& decoded)
{
    decoded.clear();
    decoded.reserve(encoded.size());
    for (size_t i = 0; i < encoded.size(); ++i) {
        if (encoded[i] == '+') {
            decoded.push_back(' ');
        } else if (encoded[i] == '%') {
            if (i + 2 >= encoded.size()) return false;
            const int high = hex_digit(encoded[i + 1]);
            const int low = hex_digit(encoded[i + 2]);
            if (high < 0 || low < 0) return false;
            decoded.push_back(static_cast<char>((high << 4) | low));
            i += 2;
        } else {
            decoded.push_back(encoded[i]);
        }
    }
    return decoded.find('\0') == std::string::npos;
}

bool form_value(std::string_view body, std::string_view key, std::string& value)
{
    size_t start = 0;
    while (start <= body.size()) {
        const size_t end = body.find('&', start);
        const std::string_view field = body.substr(
            start, end == std::string_view::npos ? body.size() - start : end - start);
        const size_t equals = field.find('=');
        if (equals != std::string_view::npos && field.substr(0, equals) == key) {
            return decode_form_component(field.substr(equals + 1), value);
        }
        if (end == std::string_view::npos) break;
        start = end + 1;
    }
    return false;
}

esp_err_t load_credentials()
{
    nvs_handle_t handle;
    esp_err_t result = nvs_open(kNvsNamespace, NVS_READONLY, &handle);
    if (result == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (result != ESP_OK) return result;

    size_t ssid_length = sizeof(s_saved.ssid);
    result = nvs_get_str(handle, "ssid", s_saved.ssid, &ssid_length);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        result = ESP_OK;
    } else if (result == ESP_OK) {
        size_t password_length = sizeof(s_saved.password);
        const esp_err_t password_result = nvs_get_str(handle, "password", s_saved.password, &password_length);
        if (password_result != ESP_OK && password_result != ESP_ERR_NVS_NOT_FOUND) {
            result = password_result;
        }
    }
    nvs_close(handle);
    if (result == ESP_OK && s_saved.ssid[0] != '\0') {
        ESP_LOGI(kTag, "Found saved Wi-Fi network");
    }
    return result;
}

esp_err_t save_credentials(const char* ssid, const char* password)
{
    nvs_handle_t handle;
    esp_err_t result = nvs_open(kNvsNamespace, NVS_READWRITE, &handle);
    if (result != ESP_OK) return result;
    result = nvs_set_str(handle, "ssid", ssid);
    if (result == ESP_OK) result = nvs_set_str(handle, "password", password);
    if (result == ESP_OK) result = nvs_commit(handle);
    nvs_close(handle);
    return result;
}

esp_err_t configure_station(const Credentials& network)
{
    wifi_config_t config{};
    const size_t ssid_length = std::min(std::strlen(network.ssid), sizeof(config.sta.ssid));
    const size_t password_length = std::min(
        std::strlen(network.password), sizeof(config.sta.password));
    std::memcpy(config.sta.ssid, network.ssid, ssid_length);
    std::memcpy(config.sta.password, network.password, password_length);
    config.sta.threshold.authmode = WIFI_AUTH_OPEN;
    return esp_wifi_set_config(WIFI_IF_STA, &config);
}

void show_wifi(const char* step, const char* title, const char* instructions,
               const char* detail, const char* qr = nullptr, bool can_retry = false)
{
    ESP_LOGI(kTag, "%s", title);
#ifdef BOARD_TAB5
    board_show_wifi(step, title, instructions, detail, qr, can_retry);
#else
    if (qr) {
        esp_qrcode_config_t config{};
        config.display_func = esp_qrcode_print_console;
        config.max_qrcode_version = 10;
        config.qrcode_ecc_level = ESP_QRCODE_ECC_MED;
        if (esp_qrcode_generate(&config, qr) != ESP_OK) {
            ESP_LOGE(kTag, "Could not generate setup QR code");
        }
    }
#endif
}

void show_portal()
{
    const auto state = s_state.load();
    if (state == WifiState::Connected || state == WifiState::Joining) return;
    const bool can_retry = s_saved.ssid[0] != '\0';
    if (s_phone_joined) {
        const char* help = "Scan again to open the setup page.\nChoose a hotspot and enter its password.";
        if (state == WifiState::Failed) help = "Could not join the hotspot.\nCheck the name and password on your phone, then try again.";
        if (state == WifiState::StorageError) help = "Could not save Wi-Fi details.\nPlease retry on your phone.";
        show_wifi("WI-FI SETUP   /   2 OF 2", "Open setup", help, kSetupUrl, kSetupUrl, can_retry);
    } else {
        char payload[96], detail[80];
        std::snprintf(payload, sizeof(payload), "WIFI:T:WPA;S:%s;P:%s;;", s_setup_ssid, s_setup_password);
        std::snprintf(detail, sizeof(detail), "Network:  %s\nPassword:  %s", s_setup_ssid, s_setup_password);
        const char* help = "Scan with your phone camera.\nStay connected even if your phone says there is no internet.";
        if (state == WifiState::Failed) help = "Wi-Fi connection failed.\nScan to join PanPilot and choose a network.";
        if (state == WifiState::StorageError) help = "Could not save Wi-Fi details.\nScan to join PanPilot and try again.";
        show_wifi("WI-FI SETUP   /   1 OF 2", "Join PanPilot", help, detail, payload, can_retry);
    }
}

esp_err_t start_setup_ap(WifiState reason = WifiState::Ready)
{
    if (s_ap_active) {
        s_state.store(reason);
        show_portal();
        return ESP_OK;
    }
    s_phone_joined = false;

    uint8_t random_bytes[12]{};
    esp_fill_random(random_bytes, sizeof(random_bytes));
    constexpr char kAlphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    std::snprintf(s_setup_ssid, sizeof(s_setup_ssid), "PanPilot-%02X%02X",
                  random_bytes[0], random_bytes[1]);
    // Keep the public SSID suffix independent of the password.
    std::memcpy(s_setup_password, "PP", 2);
    for (size_t i = 2; i < sizeof(random_bytes); ++i) {
        s_setup_password[i] = kAlphabet[random_bytes[i] % (sizeof(kAlphabet) - 1)];
    }
    s_setup_password[sizeof(random_bytes)] = '\0';

    wifi_config_t access_point{};
    std::snprintf(reinterpret_cast<char*>(access_point.ap.ssid),
                  sizeof(access_point.ap.ssid), "%s", s_setup_ssid);
    std::snprintf(reinterpret_cast<char*>(access_point.ap.password),
                  sizeof(access_point.ap.password), "%s", s_setup_password);
    access_point.ap.ssid_len = std::strlen(s_setup_ssid);
    access_point.ap.channel = 1;
    access_point.ap.max_connection = 1;
    access_point.ap.authmode = WIFI_AUTH_WPA2_PSK;

    esp_err_t result = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (result == ESP_OK) result = esp_wifi_set_config(WIFI_IF_AP, &access_point);
    if (result != ESP_OK) return result;

    s_ap_active = true;
    s_state.store(reason);
    ESP_LOGI(kTag, "Join %s and open %s", s_setup_ssid, kSetupUrl);
    show_portal();
    return ESP_OK;
}

esp_err_t scan_networks(httpd_req_t* request)
{
    if (s_state.load() == WifiState::Joining) {
        return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Scan unavailable during connection");
    }
    // Only scan on demand. The C6 shares its radio with the setup AP.
    wifi_scan_config_t scan{};
    esp_err_t result = esp_wifi_scan_start(&scan, true);
    // HTTP handlers are serialized. Keep the large result buffer off the HTTP task stack.
    static wifi_ap_record_t records[24];
    uint16_t count = 24;
    if (result == ESP_OK) {
        result = esp_wifi_scan_get_ap_records(&count, records);
        if (result != ESP_OK) esp_wifi_clear_ap_list();
    }
    if (result != ESP_OK) {
        ESP_LOGW(kTag, "Wi-Fi scan failed: %s", esp_err_to_name(result));
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Scan failed");
    }

    std::string json = "[";
    for (uint16_t i = 0; i < count; ++i) {
        const auto* name = reinterpret_cast<const char*>(records[i].ssid);
        const std::string_view ssid(name, strnlen(name, sizeof(records[i].ssid)));
        if (!valid_text(ssid, kSsidMaxLength)) continue;
        bool duplicate = false;
        for (uint16_t j = 0; j < i; ++j) {
            if (std::strncmp(name, reinterpret_cast<const char*>(records[j].ssid),
                             sizeof(records[j].ssid)) == 0) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) continue;
        if (json.size() > 1) json += ',';
        json += "{\"ssid\":\"";
        for (char ch : ssid) {
            if (ch == '"' || ch == '\\') json += '\\';
            json += ch;
        }
        json += "\",\"open\":";
        json += records[i].authmode == WIFI_AUTH_OPEN ? "true}" : "false}";
    }
    json += ']';
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_send(request, json.data(), json.size());
}

esp_err_t connection_status(httpd_req_t* request)
{
    const auto state = s_state.load();
    httpd_resp_set_type(request, "text/plain");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_sendstr(request, state == WifiState::Connected ? "connected" :
                             state == WifiState::Joining ? "joining" :
                             state == WifiState::Failed ? "failed" :
                             state == WifiState::StorageError ? "storage" : "ready");
}

void register_handler(const char* uri, httpd_method_t method, esp_err_t (*handler)(httpd_req_t*))
{
    httpd_uri_t route{};
    route.uri = uri;
    route.method = method;
    route.handler = handler;
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &route));
}

esp_err_t wifi_page(httpd_req_t* request)
{
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_send(request, kWifiPage, HTTPD_RESP_USE_STRLEN);
}

esp_err_t save_wifi_form(httpd_req_t* request)
{
    // A cross-origin HTML form cannot supply this header. The server does not enable CORS.
    if (!httpd_req_get_hdr_value_len(request, "X-PanPilot-Setup")) {
        return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Submit from the PanPilot Wi-Fi page");
    }
    constexpr size_t kFormMaxLength = 512;
    if (request->content_len <= 0 ||
        static_cast<size_t>(request->content_len) > kFormMaxLength) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid form length");
    }

    std::string body(static_cast<size_t>(request->content_len), '\0');
    size_t received = 0;
    while (received < body.size()) {
        const int count = httpd_req_recv(
            request, body.data() + received, body.size() - received);
        if (count <= 0) {
            return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Incomplete form");
        }
        received += static_cast<size_t>(count);
    }

    std::string ssid;
    std::string password;
    if (!form_value(body, "ssid", ssid) || !form_value(body, "password", password) ||
        !valid_text(ssid, kSsidMaxLength) ||
        (!password.empty() && !valid_text(password, kPasswordMaxLength)) ||
        !valid_password(password)) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid Wi-Fi credentials");
    }

    Message message{Event::Submit};
    std::memcpy(message.credentials.ssid, ssid.c_str(), ssid.size() + 1);
    std::memcpy(message.credentials.password, password.c_str(), password.size() + 1);
    auto state = s_state.load();
    if (state == WifiState::Joining ||
        !s_state.compare_exchange_strong(state, WifiState::Joining)) {
        return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Connection already in progress");
    }
    // Send the acknowledgement over the current connection before switching networks.
    httpd_resp_set_type(request, "text/plain");
    const auto response = httpd_resp_sendstr(request, "Connecting. Check PanPilot for the result.");
    if (xQueueSend(s_queue, &message, pdMS_TO_TICKS(200)) != pdTRUE) {
        ESP_LOGE(kTag, "Wi-Fi submission queue full");
        s_state.store(state);
    }
    return response;
}

#ifdef BOARD_TAB5
esp_err_t video_info(httpd_req_t* request)
{
    char status[80];
    video_status(status, sizeof(status));
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_type(request, "text/plain");
    return httpd_resp_sendstr(request, status);
}

esp_err_t video_command(httpd_req_t* request)
{
    if (!httpd_req_get_hdr_value_len(request, "X-PanPilot-Setup")) {
        return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Use the PanPilot video tab");
    }
    if (request->content_len == 0) {
        video_stop();
        return video_info(request);
    }
    if (request->content_len > 4096 || s_state.load() == WifiState::Joining) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Check the URL and Wi-Fi connection.");
    }
    std::string body(request->content_len, '\0');
    size_t offset = 0;
    while (offset < body.size()) {
        int n = httpd_req_recv(request, body.data() + offset, body.size() - offset);
        if (n <= 0) return ESP_FAIL;
        offset += n;
    }
    std::string url, user, password;
    if (!form_value(body, "url", url) || !form_value(body, "user", user) ||
        !form_value(body, "password", password) ||
        (!user.empty() && !valid_text(user, 128)) ||
        (!password.empty() && !valid_text(password, 128)) ||
        !video_start(url.c_str(), user.c_str(), password.c_str())) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Check the RTSP URL and camera account.");
    }
    return video_info(request);
}
#endif

esp_err_t start_http_server()
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.lru_purge_enable = true;
    config.max_uri_handlers = 7;
    config.stack_size = 8192;
    esp_err_t result = httpd_start(&s_http_server, &config);
    if (result != ESP_OK) return result;

    register_handler("/", HTTP_GET, wifi_page);
    register_handler("/wifi", HTTP_GET, wifi_page);
    register_handler("/wifi", HTTP_POST, save_wifi_form);
    register_handler("/api/scan", HTTP_GET, scan_networks);
    register_handler("/api/status", HTTP_GET, connection_status);
#ifdef BOARD_TAB5
    result = video_init();
    if (result != ESP_OK) return result;
    register_handler("/api/video", HTTP_GET, video_info);
    register_handler("/api/video", HTTP_POST, video_command);
#endif
    return ESP_OK;
}

void start_mdns()
{
    if (s_mdns_started) return;
    esp_err_t result = mdns_init();
    if (result == ESP_OK) result = mdns_hostname_set("panpilot");
    if (result == ESP_OK) {
        result = mdns_service_add("PanPilot", "_http", "_tcp", 80, nullptr, 0);
    }
    if (result != ESP_OK) {
        ESP_LOGE(kTag, "Could not start mDNS: %s", esp_err_to_name(result));
        return;
    }
    s_mdns_started = true;
}

void wifi_event_handler(void*, esp_event_base_t base, int32_t id, void* data)
{
    Message message{};
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        message.event = Event::GotIp;
        message.ip = static_cast<ip_event_got_ip_t*>(data)->ip_info.ip;
    } else if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_DISCONNECTED: message.event = Event::Disconnected; break;
        case WIFI_EVENT_AP_STACONNECTED: message.event = Event::PhoneJoined; break;
        case WIFI_EVENT_AP_STADISCONNECTED: message.event = Event::PhoneLeft; break;
        default: return;
        }
    } else {
        return;
    }
    if (xQueueSend(s_queue, &message, 0) != pdTRUE) ESP_LOGW(kTag, "Wi-Fi event queue full");
}

void wifi_task(void*)
{
    constexpr int64_t kJoinTimeoutUs = 30'000'000;
    constexpr int64_t kRetryDelayUs = 1'000'000;
    enum class Link { Idle, Leaving, Joining, Online };
    Link link = Link::Idle;
    Credentials candidate{};
    bool submitted = false;
    int64_t deadline = 0;
    int64_t next_attempt = 0;

    auto fallback = [&](WifiState reason) {
        link = Link::Idle;
        deadline = next_attempt = 0;
        esp_wifi_disconnect();
        if (start_setup_ap(reason) != ESP_OK) {
            ESP_LOGE(kTag, "Could not start setup AP");
            s_state.store(WifiState::Failed);
            show_wifi("WI-FI", "Setup unavailable", "Restart PanPilot to try again.", "",
                      nullptr, s_saved.ssid[0] != '\0');
        }
    };

    auto begin_join = [&](const Credentials& network, bool save_on_success) {
#ifdef BOARD_TAB5
        video_stop();
#endif
        const bool switching = link == Link::Online;
        candidate = network;
        submitted = save_on_success;
        deadline = esp_timer_get_time() + kJoinTimeoutUs;
        show_wifi("WI-FI", "Connecting...", "Trying this network for up to 30 seconds.", candidate.ssid);
        // A LAN submission must leave the old station before changing its config.
        // Its disconnect event belongs to the old network, not the new attempt.
        if (switching) {
            const auto result = esp_wifi_disconnect();
            if (result == ESP_OK) {
                link = Link::Leaving;
                next_attempt = 0;
                return;
            }
            if (result != ESP_ERR_WIFI_NOT_CONNECT) {
                ESP_LOGW(kTag, "Could not leave old network: %s", esp_err_to_name(result));
                fallback(WifiState::Failed);
                return;
            }
        }
        link = Link::Joining;
        next_attempt = esp_timer_get_time();
    };

    if (s_saved.ssid[0]) begin_join(s_saved, false);
    for (;;) {
        TickType_t wait = portMAX_DELAY;
        if (deadline) {
            const int64_t now = esp_timer_get_time();
            if (now >= deadline) {
                ESP_LOGW(kTag, "No IP address after 30 seconds; opening setup");
                fallback(WifiState::Failed);
                continue;
            }
            if (next_attempt && now >= next_attempt) {
                next_attempt = 0;
                auto result = configure_station(candidate);
                if (result == ESP_OK) result = esp_wifi_connect();
                if (result != ESP_OK) {
                    ESP_LOGW(kTag, "Wi-Fi join request failed: %s", esp_err_to_name(result));
                    next_attempt = esp_timer_get_time() + kRetryDelayUs;
                }
                continue;
            }
            const auto wake = next_attempt ? std::min(deadline, next_attempt) : deadline;
            wait = pdMS_TO_TICKS((wake - now) / 1000) + 1;
        }

        Message message{};
        if (xQueueReceive(s_queue, &message, wait) != pdTRUE) continue;
        switch (message.event) {
        case Event::PhoneJoined:
        case Event::PhoneLeft:
            s_phone_joined = message.event == Event::PhoneJoined;
            show_portal();
            break;
        case Event::Retry:
            begin_join(s_saved, false);
            break;
        case Event::Submit:
            begin_join(message.credentials, true);
            break;
        case Event::Disconnected:
            if (link == Link::Leaving) {
                link = Link::Joining;
                next_attempt = esp_timer_get_time();
            } else if (link == Link::Joining) {
                next_attempt = esp_timer_get_time() + kRetryDelayUs;
            } else if (link == Link::Online) {
                link = Link::Idle;
                auto expected = WifiState::Connected;
                // A web submission already queued takes precedence over reconnecting.
                if (s_state.compare_exchange_strong(expected, WifiState::Joining)) {
                    begin_join(s_saved, false);
                }
            }
            break;
        case Event::GotIp: {
            if (link != Link::Joining && link != Link::Online) break;
            if (link == Link::Joining && submitted) {
                const auto result = save_credentials(candidate.ssid, candidate.password);
                if (result != ESP_OK) {
                    ESP_LOGE(kTag, "NVS save failed: %s", esp_err_to_name(result));
                    fallback(WifiState::StorageError);
                    break;
                }
                s_saved = candidate;
            }
            if (s_ap_active) {
                const auto stop = esp_wifi_set_mode(WIFI_MODE_STA);
                if (stop == ESP_OK) s_ap_active = false;
                else ESP_LOGE(kTag, "Could not stop setup AP: %s", esp_err_to_name(stop));
            }
            deadline = next_attempt = 0;
            if (link == Link::Joining) s_state.store(WifiState::Connected);
            link = Link::Online;
            start_mdns();
            char url[40];
            std::snprintf(url, sizeof(url), "http://" IPSTR "/", IP2STR(&message.ip));
            ESP_LOGI(kTag, "Connected; open http://panpilot.local/ or %s", url);
            char detail[80];
            std::snprintf(detail, sizeof(detail), "%s\n%s", s_saved.ssid, url);
            show_wifi("WI-FI", "Connected", "Scan from the same network to change Wi-Fi settings.", detail, url);
            break;
        }
        }
    }
}
} // namespace

void wifi_setup_retry(void)
{
    // Called from the LVGL task. Leave the radio and display updates to wifi_task.
    auto state = s_state.load();
    if (state == WifiState::Connected || state == WifiState::Joining ||
        !s_state.compare_exchange_strong(state, WifiState::Joining)) return;
    const Message message{Event::Retry};
    if (xQueueSend(s_queue, &message, 0) != pdTRUE) s_state.store(state);
}

esp_err_t wifi_setup_start(void)
{
#if BOARD_WIFI_HOSTED
    const esp_err_t hosted_result = board_start_hosted_wifi();
    if (hosted_result != ESP_OK) return hosted_result;
#endif

    esp_err_t result = esp_netif_init();
    if (result != ESP_OK && result != ESP_ERR_INVALID_STATE) return result;
    result = esp_event_loop_create_default();
    if (result != ESP_OK && result != ESP_ERR_INVALID_STATE) return result;

    if (esp_netif_create_default_wifi_sta() == nullptr) return ESP_ERR_NO_MEM;
    if (esp_netif_create_default_wifi_ap() == nullptr) return ESP_ERR_NO_MEM;

    result = load_credentials();
    if (result != ESP_OK) return result;

    wifi_init_config_t wifi_config = WIFI_INIT_CONFIG_DEFAULT();
    result = esp_wifi_init(&wifi_config);
    if (result != ESP_OK) return result;
    s_queue = xQueueCreate(12, sizeof(Message));
    if (!s_queue) return ESP_ERR_NO_MEM;
    result = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, nullptr);
    if (result == ESP_OK) {
        result = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                            wifi_event_handler, nullptr);
    }
    if (result == ESP_OK) result = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (result != ESP_OK) return result;

    if (s_saved.ssid[0] != '\0') {
        result = esp_wifi_set_mode(WIFI_MODE_STA);
    } else {
        result = start_setup_ap();
    }
    if (result == ESP_OK) result = start_http_server();
    if (result == ESP_OK) result = esp_wifi_start();
    if (result == ESP_OK && xTaskCreate(wifi_task, "wifi_setup", 8192, nullptr, 4, nullptr) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return result;
}
