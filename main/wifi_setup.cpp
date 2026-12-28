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
#include "lwip/sockets.h"
#include "mdns.h"
#include "nvs.h"
#ifndef BOARD_TAB5
#include "qrcode.h"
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

enum class Portal { Closed, Ready, Joining, Failed, StorageError };
enum class Event { Started, PhoneJoined, PhoneLeft, Submit, Disconnected, GotIp };
struct Message {
    Event event;
    Credentials credentials{};
    esp_ip4_addr_t ip{};
};

// The Wi-Fi task owns credentials, retries and the display. The HTTP task
// reserves a single submission until the Wi-Fi task finishes the attempt.
QueueHandle_t s_queue;
Credentials s_network{};
std::atomic<Portal> s_portal{Portal::Closed};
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

    size_t ssid_length = sizeof(s_network.ssid);
    result = nvs_get_str(handle, "ssid", s_network.ssid, &ssid_length);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        result = ESP_OK;
    } else if (result == ESP_OK) {
        size_t password_length = sizeof(s_network.password);
        const esp_err_t password_result = nvs_get_str(handle, "password", s_network.password, &password_length);
        if (password_result != ESP_OK && password_result != ESP_ERR_NVS_NOT_FOUND) {
            result = password_result;
        }
    }
    nvs_close(handle);
    if (result == ESP_OK && s_network.ssid[0] != '\0') {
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

void configure_station(wifi_config_t& config)
{
    const size_t ssid_length = std::min(std::strlen(s_network.ssid), sizeof(config.sta.ssid));
    const size_t password_length = std::min(
        std::strlen(s_network.password), sizeof(config.sta.password));
    std::memcpy(config.sta.ssid, s_network.ssid, ssid_length);
    std::memcpy(config.sta.password, s_network.password, password_length);
    config.sta.threshold.authmode = WIFI_AUTH_OPEN;
}

void show_wifi(const char* step, const char* title, const char* instructions,
               const char* detail, const char* qr = nullptr)
{
    ESP_LOGI(kTag, "%s", title);
#ifdef BOARD_TAB5
    board_show_wifi(step, title, instructions, detail, qr);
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
    const auto state = s_portal.load();
    if (state == Portal::Closed || state == Portal::Joining) return;
    if (s_phone_joined) {
        const char* help = "Scan again to open the setup page.\nChoose a hotspot and enter its password.";
        if (state == Portal::Failed) help = "Could not join the hotspot.\nCheck the name and password on your phone, then try again.";
        if (state == Portal::StorageError) help = "Could not save Wi-Fi details.\nPlease retry on your phone.";
        show_wifi("WI-FI SETUP   /   2 OF 2", "Open setup", help, kSetupUrl, kSetupUrl);
    } else {
        char payload[96], detail[80];
        std::snprintf(payload, sizeof(payload), "WIFI:T:WPA;S:%s;P:%s;;", s_setup_ssid, s_setup_password);
        std::snprintf(detail, sizeof(detail), "Network:  %s\nPassword:  %s", s_setup_ssid, s_setup_password);
        show_wifi("WI-FI SETUP   /   1 OF 2", "Join PanPilot",
                  "Scan with your phone camera.\nStay connected even if your phone says there is no internet.",
                  detail, payload);
    }
}

esp_err_t start_setup_ap()
{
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

    s_portal.store(Portal::Ready);
    ESP_LOGI(kTag, "Join %s and open %s", s_setup_ssid, kSetupUrl);
    show_portal();
    return ESP_OK;
}

bool setup_request(httpd_req_t* request)
{
    if (s_portal.load() == Portal::Closed) return false;
    sockaddr_storage local{};
    socklen_t length = sizeof(local);
    if (getsockname(httpd_req_to_sockfd(request), reinterpret_cast<sockaddr*>(&local), &length) != 0) {
        return false;
    }
    const auto ap = inet_addr("192.168.4.1");
    if (local.ss_family == AF_INET) {
        return reinterpret_cast<sockaddr_in*>(&local)->sin_addr.s_addr == ap;
    }
#if CONFIG_LWIP_IPV6
    if (local.ss_family == AF_INET6) {
        const auto& addr = reinterpret_cast<sockaddr_in6*>(&local)->sin6_addr;
        return IN6_IS_ADDR_V4MAPPED(&addr) && std::memcmp(&addr.s6_addr[12], &ap, 4) == 0;
    }
#endif
    return false;
}

esp_err_t scan_networks(httpd_req_t* request)
{
    if (!setup_request(request) || s_portal.load() == Portal::Joining) {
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
    if (!setup_request(request)) {
        return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Setup is closed");
    }
    const auto state = s_portal.load();
    httpd_resp_set_type(request, "text/plain");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_sendstr(request, state == Portal::Joining ? "joining" :
                             state == Portal::StorageError ? "storage" : "ready");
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
    if (!setup_request(request)) {
        static constexpr char kHomePage[] =
            "<!doctype html><html><meta name=\"viewport\" content=\"width=device-width\">"
            "<title>PanPilot</title><body><h1>Hello from PanPilot</h1>"
            "<p>PanPilot is connected to Wi-Fi.</p></body></html>";
        httpd_resp_set_type(request, "text/html; charset=utf-8");
        return httpd_resp_send(request, kHomePage, HTTPD_RESP_USE_STRLEN);
    }
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_send(request, kWifiPage, HTTPD_RESP_USE_STRLEN);
}

esp_err_t save_wifi_form(httpd_req_t* request)
{
    if (!setup_request(request)) {
        return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN,
                                   "Wi-Fi setup is only available on the setup network");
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
    auto state = s_portal.load();
    if (state == Portal::Closed || state == Portal::Joining ||
        !s_portal.compare_exchange_strong(state, Portal::Joining)) {
        return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Connection already in progress");
    }
    if (xQueueSend(s_queue, &message, 0) != pdTRUE) {
        s_portal.store(state);
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Please try again");
    }
    httpd_resp_set_type(request, "text/plain");
    return httpd_resp_sendstr(request, "Connecting. Check PanPilot for the result.");
}

esp_err_t start_http_server()
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.lru_purge_enable = true;
    config.max_uri_handlers = 5;
    config.stack_size = 8192;
    esp_err_t result = httpd_start(&s_http_server, &config);
    if (result != ESP_OK) return result;

    register_handler("/", HTTP_GET, wifi_page);
    register_handler("/wifi", HTTP_GET, wifi_page);
    register_handler("/wifi", HTTP_POST, save_wifi_form);
    register_handler("/api/scan", HTTP_GET, scan_networks);
    register_handler("/api/status", HTTP_GET, connection_status);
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
        case WIFI_EVENT_STA_START: message.event = Event::Started; break;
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
    // A deadline also covers an unresponsive hotspot or a missing DHCP lease.
    constexpr int64_t kJoinTimeoutUs = 25'000'000;
    int64_t deadline = 0;
    unsigned retries = 0;
    bool online = false;
    bool submitted = false;

    auto fallback = [&](Portal reason) {
        deadline = 0;
        online = false;
        esp_wifi_disconnect();
        if (submitted) {
            submitted = false;
            s_portal.store(reason);
            show_portal();
        } else if (start_setup_ap() != ESP_OK) {
            show_wifi("WI-FI", "Setup unavailable", "Restart PanPilot to try again.", "");
        }
    };

    auto connect = [&]() {
        if (!deadline) {
            retries = 0;
            deadline = esp_timer_get_time() + kJoinTimeoutUs;
            show_wifi("WI-FI", "Connecting...", "Waiting for the hotspot to assign an IP address.", s_network.ssid);
        }
        const auto result = esp_wifi_connect();
        if (result != ESP_OK) {
            ESP_LOGW(kTag, "Wi-Fi connect failed: %s", esp_err_to_name(result));
            fallback(Portal::Failed);
        }
    };

    for (;;) {
        TickType_t wait = portMAX_DELAY;
        if (deadline) {
            const auto remaining = deadline - esp_timer_get_time();
            if (remaining <= 0) {
                ESP_LOGW(kTag, "Wi-Fi connection timed out");
                fallback(Portal::Failed);
                continue;
            }
            wait = pdMS_TO_TICKS(remaining / 1000) + 1;
        }
        Message message{};
        if (xQueueReceive(s_queue, &message, wait) != pdTRUE) continue;
        switch (message.event) {
        case Event::Started:
            if (s_portal.load() == Portal::Closed && s_network.ssid[0] && !deadline) connect();
            break;
        case Event::PhoneJoined:
        case Event::PhoneLeft:
            s_phone_joined = message.event == Event::PhoneJoined;
            show_portal();
            break;
        case Event::Submit: {
            submitted = true;
            s_network = message.credentials;
            wifi_config_t station{};
            configure_station(station);
            const auto result = esp_wifi_set_config(WIFI_IF_STA, &station);
            if (result == ESP_OK) {
                connect();
            } else {
                ESP_LOGW(kTag, "Station configuration failed: %s", esp_err_to_name(result));
                fallback(Portal::Failed);
            }
            break;
        }
        case Event::Disconnected:
            if (!online && !deadline) break;
            online = false;
            if (deadline && ++retries > (submitted ? 2u : 5u)) {
                fallback(Portal::Failed);
            } else {
                connect();
            }
            break;
        case Event::GotIp: {
            if (!deadline && !online) break;
            deadline = 0;
            if (submitted) {
                const auto result = save_credentials(s_network.ssid, s_network.password);
                if (result != ESP_OK) {
                    ESP_LOGE(kTag, "NVS save failed: %s", esp_err_to_name(result));
                    fallback(Portal::StorageError);
                    break;
                }
                submitted = false;
                s_portal.store(Portal::Closed);
                const auto stop = esp_wifi_set_mode(WIFI_MODE_STA);
                if (stop != ESP_OK) ESP_LOGE(kTag, "Could not stop setup AP: %s", esp_err_to_name(stop));
            }
            online = true;
            start_mdns();
            char url[40];
            std::snprintf(url, sizeof(url), "http://" IPSTR "/", IP2STR(&message.ip));
            ESP_LOGI(kTag, "Connected; open http://panpilot.local/ or %s", url);
            show_wifi("WI-FI", "Connected", "Join the same Wi-Fi on your phone.\nScan to open PanPilot.", url, url);
            break;
        }
        }
    }
}
} // namespace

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

    if (s_network.ssid[0] != '\0') {
        wifi_config_t station{};
        configure_station(station);
        result = esp_wifi_set_mode(WIFI_MODE_STA);
        if (result == ESP_OK) result = esp_wifi_set_config(WIFI_IF_STA, &station);
    } else {
        result = start_setup_ap();
    }
    if (result == ESP_OK) result = start_http_server();
    if (result == ESP_OK && xTaskCreate(wifi_task, "wifi_setup", 8192, nullptr, 4, nullptr) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    if (result == ESP_OK) result = esp_wifi_start();
    return result;
}
