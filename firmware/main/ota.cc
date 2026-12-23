#include "ota.h"
#include "assets.h"
#include "assets/lang_config.h"
#include "cjson_utils.h"
#include "protocols/protocol.h"
#include "settings.h"
#include "system_info.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <cJSON.h>
#include <esp_log.h>
#include <esp_partition.h>
#include <esp_ota_ops.h>
#include <esp_app_format.h>
#include <esp_efuse.h>
#include <esp_efuse_table.h>
#include <esp_heap_caps.h>
#include <http_parser.h>
#include <strings.h>
#ifdef SOC_HMAC_SUPPORTED
#include <esp_hmac.h>
#endif

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstring>
#include <expected>
#include <system_error>
#include <vector>

#define TAG "Ota"

bool Ota::IsValidUrl(std::string_view url) {
    if (url.empty()) {
        return true;
    }
    if (url.size() > kMaxUrlLength ||
        !((url.size() >= 7 && strncasecmp(url.data(), "http://", 7) == 0) ||
          (url.size() >= 8 && strncasecmp(url.data(), "https://", 8) == 0))) {
        return false;
    }

    for (std::size_t i = 0; i < url.size(); ++i) {
        const auto c = static_cast<unsigned char>(url[i]);
        if (c <= ' ' || c >= 0x7f || c == '\\') {
            return false;
        }
        if (c == '%' &&
            (i + 2 >= url.size() || !std::isxdigit(static_cast<unsigned char>(url[i + 1])) ||
             !std::isxdigit(static_cast<unsigned char>(url[i + 2])))) {
            return false;
        }
    }

    http_parser_url parsed{};
    return http_parser_parse_url(url.data(), url.size(), 0, &parsed) == 0 &&
           (parsed.field_set & (1 << UF_SCHEMA)) && (parsed.field_set & (1 << UF_HOST)) &&
           parsed.field_data[UF_HOST].len > 0 &&
           (!(parsed.field_set & (1 << UF_PORT)) || parsed.port > 0);
}

Ota::Ota() {
#ifdef ESP_EFUSE_BLOCK_USR_DATA
    // USER_DATA may contain board metadata instead of a textual serial number.
    uint8_t serial_number[32] = {0};
    if (esp_efuse_read_field_blob(ESP_EFUSE_USER_DATA, serial_number, 32 * 8) == ESP_OK) {
        const auto data_end = serial_number + sizeof(serial_number);
        const auto text_end = std::find(serial_number, data_end, uint8_t{0});
        const bool printable = std::all_of(
            serial_number, text_end, [](uint8_t byte) { return byte >= 0x20 && byte <= 0x7E; });
        const bool non_blank =
            std::any_of(serial_number, text_end, [](uint8_t byte) { return byte != ' '; });
        const bool zero_padding =
            std::all_of(text_end, data_end, [](uint8_t byte) { return byte == 0; });
        if (printable && non_blank && zero_padding) {
            serial_number_.assign(reinterpret_cast<const char*>(serial_number),
                                  text_end - serial_number);
            has_serial_number_ = true;
        } else if (std::any_of(serial_number, data_end, [](uint8_t byte) { return byte != 0; })) {
            ESP_LOGW(TAG, "Ignoring non-textual or blank eFuse serial number; using activation v1");
        }
    }
#endif
}

Ota::~Ota() {
}

#if CONFIG_CACCAGOTCHI_LOCAL_SERVER
// CaccaGotchi: the voice server choice (Settings page), in our NVS namespace.
static int s_server_in_use = -1;

int Ota::ServerChoice() {
    Settings settings("caccagotchi", false);
    return settings.GetInt("server", 0) == 1 ? 1 : 0;
}

void Ota::SetServerChoice(int choice) {
    Settings settings("caccagotchi", true);
    settings.SetInt("server", choice == 1 ? 1 : 0);
}

int Ota::ServerInUse() { return s_server_in_use; }

std::string Ota::GetCheckVersionUrl() {
    if (!used_url_.empty()) return used_url_;
    return ServerChoice() == 1 ? std::string(CONFIG_CACCAGOTCHI_LOCAL_SERVER_URL) : CloudUrl();
}

// Try the local server first when chosen; if it can't be reached, xiaozhi.me in the same
// boot. The firmware update check and MarkCurrentVersionValid() run after a successful
// answer (Application::CheckNewVersion), so a Mac that is off must not hold them back.
NetworkResult<> Ota::CheckVersion() {
    if (used_url_.empty() && ServerChoice() == 1) {
        std::string local = CONFIG_CACCAGOTCHI_LOCAL_SERVER_URL;
        auto r = CheckVersionAt(local);
        if (r) {
            used_url_ = local;
            s_server_in_use = 1;
            return r;
        }
        ESP_LOGW(TAG, "Local voice server not reachable (%s): using XiaoZhi", local.c_str());
        std::string cloud = CloudUrl();
        r = CheckVersionAt(cloud);
        if (r) {
            used_url_ = cloud;
            s_server_in_use = 2;
        }
        return r;
    }
    std::string url = GetCheckVersionUrl();
    auto r = CheckVersionAt(url);
    if (r) {
        used_url_ = url;
        s_server_in_use = url == CONFIG_CACCAGOTCHI_LOCAL_SERVER_URL ? 1 : 0;
    }
    return r;
}

std::string Ota::CloudUrl() {
    Settings settings("wifi", false);
    std::string url = settings.GetString("ota_url");
    if (!IsValidUrl(url)) {
        ESP_LOGW(TAG, "Ignoring invalid saved OTA URL; using the default");
        url.clear();
    }
    if (url.empty()) {
        url = CONFIG_OTA_URL;
    }
    return url;
}
#else
std::string Ota::GetCheckVersionUrl() {
    Settings settings("wifi", false);
    std::string url = settings.GetString("ota_url");
    if (!IsValidUrl(url)) {
        ESP_LOGW(TAG, "Ignoring invalid saved OTA URL; using the default");
        url.clear();
    }
    if (url.empty()) {
        url = CONFIG_OTA_URL;
    }
    return url;
}
#endif

std::unique_ptr<Http> Ota::SetupHttp() {
    auto& board = Board::GetInstance();
    auto network = board.GetNetwork();
    auto http = network->CreateHttp(0);
    auto user_agent = SystemInfo::GetUserAgent();
    http->SetHeader("Activation-Version", has_serial_number_ ? "2" : "1");
    http->SetHeader("Device-Id", SystemInfo::GetMacAddress().c_str());
    http->SetHeader("Client-Id", board.GetUuid());
    if (has_serial_number_) {
        http->SetHeader("Serial-Number", serial_number_.c_str());
        ESP_LOGI(TAG, "Setup HTTP, User-Agent: %s, Serial-Number: %s", user_agent.c_str(), serial_number_.c_str());
    }
    http->SetHeader("User-Agent", user_agent);
    http->SetHeader("Accept-Language", Lang::CODE);
    http->SetHeader("Content-Type", "application/json");

    return http;
}

void (*Ota::set_clock)(const struct timeval& tv) = nullptr;

bool Ota::ApplyServerTime(cJSON* root) {
    cJSON *server_time = cJSON_GetObjectItem(root, "server_time");
    if (cJSON_IsObject(server_time)) {
        cJSON *timestamp = cJSON_GetObjectItem(server_time, "timestamp");
        cJSON *timezone_offset = cJSON_GetObjectItem(server_time, "timezone_offset");
        
        if (cJSON_IsNumber(timestamp)) {
            // 设置系统时间
            struct timeval tv;
            double ts = timestamp->valuedouble;
            
            // 如果有时区偏移，计算本地时间
            if (cJSON_IsNumber(timezone_offset)) {
                ts += (timezone_offset->valueint * 60 * 1000); // 转换分钟为毫秒
            }
            
            tv.tv_sec = (time_t)(ts / 1000);  // 转换毫秒为秒
            tv.tv_usec = (suseconds_t)((long long)ts % 1000) * 1000;  // 剩余的毫秒转换为微秒
            if (set_clock) {
                set_clock(tv);
            } else {
                settimeofday(&tv, NULL);
            }
            return true;
        }
    } else {
        ESP_LOGW(TAG, "No server_time section found!");
    }
    return false;
}

bool Ota::SyncClock() {
    auto response = RequestConfig();
    if (!response) {
        return false;
    }
    cJSON* root = cJSON_Parse(response->c_str());
    if (root == nullptr) {
        return false;
    }
    bool ok = ApplyServerTime(root);
    cJSON_Delete(root);
    return ok;
}

// CaccaGotchi: the request, shared by CheckVersion() and SyncClock(). Returns the JSON text.
// With no URL, the server that answered at boot (GetCheckVersionUrl: the Mac, or XiaoZhi).
NetworkResult<std::string> Ota::RequestConfig(const std::string& to) {
    auto& board = Board::GetInstance();
    std::string url = to.empty() ? GetCheckVersionUrl() : to;
    if (url.empty() || !IsValidUrl(url)) {
        ESP_LOGE(TAG, "Check version URL is not properly set");
        return std::unexpected(NetworkError::InvalidArgument());
    }

    auto http = SetupHttp();

    std::string data = board.GetSystemInfoJson();
    const auto root_start = data.find_first_not_of(" \r\n\t");
    const auto root_end = data.find_last_not_of(" \r\n\t");
    if (root_start != std::string::npos && data[root_start] == '{' && data[root_end] == '}') {
        CJsonUniquePtr protocol(cJSON_CreateObject());
        if (protocol == nullptr) {
            return std::unexpected(NetworkError::ProtocolError());
        }
        Protocol::AddClientCapabilities(protocol.get(), false);
        CJsonStringUniquePtr encoded(cJSON_PrintUnformatted(protocol.get()));
        if (encoded == nullptr) {
            return std::unexpected(NetworkError::ProtocolError());
        }
        // The board returns a root object. Append the serialized property without building
        // a second tree of device/partition information on memory-constrained targets.
        const auto first_property = data.find_first_not_of(" \r\n\t", root_start + 1);
        data.insert(root_end, std::string(first_property == root_end ? "" : ",") +
                                  "\"protocol\":" + encoded.get());
    }
    std::string method = data.length() > 0 ? "POST" : "GET";
    http->SetContent(std::move(data));

    if (auto opened = http->Open(method, url); !opened) {
        ESP_LOGE(TAG, "Failed to open HTTP connection: %s", opened.error().ToString().c_str());
        return std::unexpected(opened.error());
    }

    auto status_code = http->GetStatusCode();
    if (!status_code) {
        ESP_LOGE(TAG, "Failed to read HTTP status: %s", status_code.error().ToString().c_str());
        return std::unexpected(status_code.error());
    }
    if (*status_code != 200) {
        ESP_LOGE(TAG, "Failed to check version, status code: %d", *status_code);
        return std::unexpected(NetworkError::HttpFailed(*status_code));
    }

    data = http->ReadAll();
    http->Close();
    return data;
}

// Device-facing OTA contract: docs/ota.md.
#if CONFIG_CACCAGOTCHI_LOCAL_SERVER
NetworkResult<> Ota::CheckVersionAt(const std::string& url) {
#else
NetworkResult<> Ota::CheckVersion() {
#endif
    auto app_desc = esp_app_get_description();

    // Check if there is a new firmware version available
    current_version_ = app_desc->version;
    ESP_LOGI(TAG, "Current version: %s", current_version_.c_str());

#if CONFIG_CACCAGOTCHI_LOCAL_SERVER
    auto response = RequestConfig(url);
#else
    auto response = RequestConfig();
#endif
    if (!response) {
        return std::unexpected(response.error());
    }
    const std::string& data = *response;

    // Response: { "firmware": { "version": "1.0.0", "url": "http://" } }
    // Parse the JSON response and check if the version is newer
    // If it is, set has_new_version_ to true and store the new version and URL
    
    cJSON *root = cJSON_Parse(data.c_str());
    if (root == NULL) {
        ESP_LOGE(TAG, "Failed to parse JSON response");
        return std::unexpected(NetworkError::ProtocolError());
    }

    has_activation_code_ = false;
    has_activation_challenge_ = false;
    cJSON *activation = cJSON_GetObjectItem(root, "activation");
    if (cJSON_IsObject(activation)) {
        cJSON* message = cJSON_GetObjectItem(activation, "message");
        if (cJSON_IsString(message)) {
            activation_message_ = message->valuestring;
        }
        cJSON* code = cJSON_GetObjectItem(activation, "code");
        if (cJSON_IsString(code)) {
            activation_code_ = code->valuestring;
            has_activation_code_ = true;
        }
        cJSON* challenge = cJSON_GetObjectItem(activation, "challenge");
        if (cJSON_IsString(challenge)) {
            activation_challenge_ = challenge->valuestring;
            has_activation_challenge_ = true;
        }
        cJSON* timeout_ms = cJSON_GetObjectItem(activation, "timeout_ms");
        if (cJSON_IsNumber(timeout_ms)) {
            activation_timeout_ms_ = timeout_ms->valueint;
        }
    }

    has_mqtt_config_ = false;
    cJSON *mqtt = cJSON_GetObjectItem(root, "mqtt");
    if (cJSON_IsObject(mqtt)) {
        Settings settings("mqtt", true);
        cJSON *item = NULL;
        cJSON_ArrayForEach(item, mqtt) {
            if (cJSON_IsString(item)) {
                if (settings.GetString(item->string) != item->valuestring) {
                    settings.SetString(item->string, item->valuestring);
                }
            } else if (cJSON_IsNumber(item)) {
                if (settings.GetInt(item->string) != item->valueint) {
                    settings.SetInt(item->string, item->valueint);
                }
            }
        }
        has_mqtt_config_ = true;
    } else {
        ESP_LOGI(TAG, "No mqtt section found !");
    }

    has_websocket_config_ = false;
    cJSON *websocket = cJSON_GetObjectItem(root, "websocket");
    if (cJSON_IsObject(websocket)) {
        Settings settings("websocket", true);
        cJSON *item = NULL;
        cJSON_ArrayForEach(item, websocket) {
            if (cJSON_IsString(item)) {
                if (settings.GetString(item->string) != item->valuestring) {
                    settings.SetString(item->string, item->valuestring);
                }
            } else if (cJSON_IsNumber(item)) {
                if (settings.GetInt(item->string) != item->valueint) {
                    settings.SetInt(item->string, item->valueint);
                }
            }
        }
        has_websocket_config_ = true;
    } else {
        ESP_LOGI(TAG, "No websocket section found!");
    }

    has_server_time_ = ApplyServerTime(root);

    has_new_version_ = false;
    cJSON *firmware = cJSON_GetObjectItem(root, "firmware");
#if CONFIG_CACCAGOTCHI_OWN_UPDATES
    // CaccaGotchi: this server is only used for the AI connection settings.
    // Firmware offers come from our own manifest (CheckOwnFirmwareManifest),
    // so stock XiaoZhi firmware can never be installed over ours.
    if (cJSON_IsObject(firmware)) {
        ESP_LOGW(TAG, "Ignoring firmware offer from the AI server (CaccaGotchi uses its own updates)");
    }
    firmware = nullptr;
#endif
    if (cJSON_IsObject(firmware)) {
        cJSON *version = cJSON_GetObjectItem(firmware, "version");
        if (cJSON_IsString(version)) {
            firmware_version_ = version->valuestring;
        }
        cJSON *url = cJSON_GetObjectItem(firmware, "url");
        if (cJSON_IsString(url)) {
            firmware_url_ = url->valuestring;
        }

        if (cJSON_IsString(version) && cJSON_IsString(url)) {
            // Check if the version is newer, for example, 0.1.0 is newer than 0.0.1
            has_new_version_ = IsNewVersionAvailable(current_version_, firmware_version_);
            if (has_new_version_) {
                ESP_LOGI(TAG, "New version available: %s", firmware_version_.c_str());
            } else {
                ESP_LOGI(TAG, "Current is the latest version");
            }
            // If the force flag is set to 1, the given version is forced to be installed
            cJSON *force = cJSON_GetObjectItem(firmware, "force");
            if (cJSON_IsNumber(force) && force->valueint == 1) {
                has_new_version_ = true;
            }
        }
    } else {
        ESP_LOGW(TAG, "No firmware section found!");
    }

    cJSON_Delete(root);
#if CONFIG_CACCAGOTCHI_OWN_UPDATES
    CheckOwnFirmwareManifest();
#endif
    return {};
}

#if CONFIG_CACCAGOTCHI_OWN_UPDATES
// CaccaGotchi: firmware updates come from our own manifest, published with each
// GitHub release. Format:
//   {"builds": {"<BOARD_NAME>": {"version": "1.2.3", "url": "https://...",
//       "assets": {"url": "https://...", "checksum": 12345, "length": 67890}}}}
// "assets" is the assets partition image (speech models such as the wake word, sounds,
// fonts). App updates never rewrite that partition, so it is compared on its own.
// A failure here never blocks the AI connection; we just skip the update.
bool Ota::CheckOwnFirmwareManifest() {
    const char* url = CONFIG_CACCAGOTCHI_FIRMWARE_MANIFEST_URL;
    if (!IsValidUrl(url)) {
        ESP_LOGW(TAG, "No valid firmware manifest URL, skipping update check");
        return false;
    }
    auto http = SetupHttp();
    if (auto opened = http->Open("GET", url); !opened) {
        ESP_LOGW(TAG, "Firmware manifest unreachable: %s", opened.error().ToString().c_str());
        return false;
    }
    auto status_code = http->GetStatusCode();
    if (!status_code || *status_code != 200) {
        ESP_LOGW(TAG, "Firmware manifest request failed");
        http->Close();
        return false;
    }
    std::string body = http->ReadAll();
    http->Close();

    CJsonUniquePtr root(cJSON_Parse(body.c_str()));
    cJSON* builds = root ? cJSON_GetObjectItem(root.get(), "builds") : nullptr;
    cJSON* build = cJSON_IsObject(builds) ? cJSON_GetObjectItem(builds, BOARD_NAME) : nullptr;
    cJSON* version = build ? cJSON_GetObjectItem(build, "version") : nullptr;
    cJSON* fw_url = build ? cJSON_GetObjectItem(build, "url") : nullptr;
    if (!cJSON_IsString(version) || !cJSON_IsString(fw_url) || !IsValidUrl(fw_url->valuestring)) {
        ESP_LOGW(TAG, "Firmware manifest has no valid entry for %s", BOARD_NAME);
        return false;
    }
    firmware_version_ = version->valuestring;
    firmware_url_ = fw_url->valuestring;
    has_new_version_ = IsNewVersionAvailable(current_version_, firmware_version_);
    ESP_LOGI(TAG, "Firmware manifest: latest %s for %s (%s)", firmware_version_.c_str(), BOARD_NAME,
             has_new_version_ ? "update available" : "up to date");
    // Neither the firmware nor the assets are written on a nearly empty battery: they are
    // offered again at a later boot. (Both writes survive a power cut, but the assets then
    // have to be downloaded again, and the device is without its wake word meanwhile.)
    if (BatteryTooLowToUpdate()) {
        has_new_version_ = false;
        return true;
    }
    // A newer app first: it brings its own idea of which assets it needs.
#if CONFIG_CACCAGOTCHI_DEV_CONSOLE
    // Development builds (99.0.0, never replaced by a release) bring their own
    // assets (tools/dev/flash_app.py): a release's assets could not match them,
    // and a download would skew a battery test.
    ESP_LOGI(TAG, "Development build: assets updates off");
#else
    if (!has_new_version_) {
        CheckOwnAssets(cJSON_GetObjectItem(build, "assets"));
    }
#endif
    return true;
}

bool Ota::CheckOwnUpdates() {
    current_version_ = esp_app_get_description()->version;
    has_new_version_ = false;
    has_assets_update_ = false;
    return CheckOwnFirmwareManifest();
}

// Compare the assets image in the manifest with the 12-byte header of the assets partition
// (file count, checksum, length) and queue a download when they differ. Each manifest image
// is tried once: a failed or mismatched download must not turn into a reboot loop.
void Ota::CheckOwnAssets(cJSON* assets) {
    cJSON* url = cJSON_IsObject(assets) ? cJSON_GetObjectItem(assets, "url") : nullptr;
    cJSON* checksum = cJSON_IsObject(assets) ? cJSON_GetObjectItem(assets, "checksum") : nullptr;
    cJSON* length = cJSON_IsObject(assets) ? cJSON_GetObjectItem(assets, "length") : nullptr;
    if (!cJSON_IsString(url) || !IsValidUrl(url->valuestring) || !cJSON_IsNumber(checksum) ||
        !cJSON_IsNumber(length)) {
        return;  // older manifest without assets
    }
    auto partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "assets");
    if (partition == nullptr) {
        return;
    }
    uint32_t header[3] = {};
    if (esp_partition_read(partition, 0, header, sizeof(header)) != ESP_OK) {
        return;
    }
    uint32_t want_checksum = (uint32_t)checksum->valuedouble;
    uint32_t want_length = (uint32_t)length->valuedouble;
    // The partition is rewritten in place and its header is written last, so a download cut
    // short (power loss, battery out, network drop) leaves a partition that fails the
    // header/checksum check at boot. The device runs without it (no wake word, built-in
    // font): download it again, a few times at most so a broken image cannot loop forever.
    bool repair = !Assets::GetInstance().partition_valid();
    Settings tried("caccagotchi", true);
    if (!repair && header[1] == want_checksum && header[2] == want_length) {
        ESP_LOGI(TAG, "Assets are up to date");
        if (tried.GetInt("assets_repairs") != 0) {
            tried.EraseKey("assets_repairs");
        }
        return;
    }
    char key[24];
    snprintf(key, sizeof(key), "%08lx%08lx", (unsigned long)want_checksum, (unsigned long)want_length);
    if (repair) {
        constexpr int kMaxRepairs = 3;
        // Counted per image: a new release gets its own attempts.
        int repairs = tried.GetString("assets_tried") == key ? tried.GetInt("assets_repairs") : 0;
        if (repairs >= kMaxRepairs) {
            ESP_LOGE(TAG, "Assets partition is damaged and %d downloads did not fix it, giving up",
                     repairs);
            return;
        }
        tried.SetInt("assets_repairs", repairs + 1);
        ESP_LOGW(TAG, "Assets partition is damaged (interrupted update?), repair %d/%d",
                 repairs + 1, kMaxRepairs);
    } else if (tried.GetString("assets_tried") == key) {
        ESP_LOGW(TAG, "Assets %s were already tried once, not again", key);
        return;
    }
    tried.SetString("assets_tried", key);
    Settings settings("assets", true);
    settings.SetString("download_url", url->valuestring);
    has_assets_update_ = true;
    ESP_LOGI(TAG, "New assets %s (have %08lx%08lx), download queued", key, (unsigned long)header[1],
             (unsigned long)header[2]);
}

bool Ota::BatteryTooLowToUpdate() {
    int level = 0;
    bool charging = false, discharging = false;
    if (CONFIG_CACCAGOTCHI_UPDATE_MIN_BATTERY <= 0 ||
        !Board::GetInstance().GetBatteryLevel(level, charging, discharging)) {
        return false;  // no check, or no battery reading on this board
    }
    if (charging || level >= CONFIG_CACCAGOTCHI_UPDATE_MIN_BATTERY) {
        return false;
    }
    ESP_LOGW(TAG, "Battery at %d%% (below %d%%), update postponed until it is charged", level,
             CONFIG_CACCAGOTCHI_UPDATE_MIN_BATTERY);
    return true;
}
#endif

void Ota::MarkCurrentVersionValid() {
    auto partition = esp_ota_get_running_partition();
    if (strcmp(partition->label, "factory") == 0) {
        ESP_LOGI(TAG, "Running from factory partition, skipping");
        return;
    }

    ESP_LOGI(TAG, "Running partition: %s", partition->label);
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(partition, &state) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get state of partition");
        return;
    }

    if (state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGI(TAG, "Marking firmware as valid");
        esp_ota_mark_app_valid_cancel_rollback();
    }
}

bool Ota::Upgrade(const std::string& firmware_url, std::function<void(int progress, size_t speed)> callback) {
    ESP_LOGI(TAG, "Upgrading firmware from %s", firmware_url.c_str());
    esp_ota_handle_t update_handle = 0;
    auto update_partition = esp_ota_get_next_update_partition(NULL);
    if (update_partition == NULL) {
        ESP_LOGE(TAG, "Failed to get update partition");
        return false;
    }

    ESP_LOGI(TAG, "Writing to partition %s at offset 0x%lx", update_partition->label, update_partition->address);
    bool image_header_checked = false;
    std::string image_header;

    auto network = Board::GetInstance().GetNetwork();
    auto http = network->CreateHttp(0);
    if (auto opened = http->Open("GET", firmware_url); !opened) {
        ESP_LOGE(TAG, "Failed to open HTTP connection: %s", opened.error().ToString().c_str());
        return false;
    }

    auto status_code = http->GetStatusCode();
    if (!status_code) {
        ESP_LOGE(TAG, "Failed to read HTTP status: %s", status_code.error().ToString().c_str());
        return false;
    }
    if (*status_code != 200) {
        ESP_LOGE(TAG, "Failed to get firmware, status code: %d", *status_code);
        return false;
    }

    size_t content_length = http->GetBodyLength();
    if (content_length == 0) {
        ESP_LOGE(TAG, "Failed to get content length");
        return false;
    }

    constexpr size_t PAGE_SIZE = 4096;
    char* buffer = (char*)heap_caps_malloc(PAGE_SIZE, MALLOC_CAP_INTERNAL);
    if (buffer == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate buffer");
        return false;
    }

    size_t buffer_offset = 0;  // Current data size in buffer
    size_t total_read = 0, recent_read = 0;
    auto last_calc_time = esp_timer_get_time();
    while (true) {
        auto ret = http->Read(buffer + buffer_offset, PAGE_SIZE - buffer_offset);
        if (!ret) {
            ESP_LOGE(TAG, "Failed to read HTTP data: %s", ret.error().ToString().c_str());
            heap_caps_free(buffer);
            return false;
        }
        int n = *ret;

        // Calculate speed and progress every second
        recent_read += n;
        total_read += n;
        buffer_offset += n;
        if (esp_timer_get_time() - last_calc_time >= 1000000 || n == 0) {
            size_t progress = total_read * 100 / content_length;
            ESP_LOGI(TAG, "Progress: %u%% (%u/%u), Speed: %uB/s", progress, total_read, content_length, recent_read);
            if (callback) {
                callback(progress, recent_read);
            }
            last_calc_time = esp_timer_get_time();
            recent_read = 0;
        }

        if (!image_header_checked) {
            image_header.append(buffer, buffer_offset);
            if (image_header.size() >= sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t)) {
                esp_app_desc_t new_app_info;
                memcpy(&new_app_info, image_header.data() + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t), sizeof(esp_app_desc_t));

                if (esp_ota_begin(update_partition, OTA_WITH_SEQUENTIAL_WRITES, &update_handle)) {
                    esp_ota_abort(update_handle);
                    ESP_LOGE(TAG, "Failed to begin OTA");
                    heap_caps_free(buffer);
                    return false;
                }

                image_header_checked = true;
                std::string().swap(image_header);
            }
        }

        // Write to flash when buffer is full (4KB) or it's the last chunk
        bool is_last_chunk = (n == 0);
        if (buffer_offset == PAGE_SIZE || (is_last_chunk && buffer_offset > 0)) {
            auto err = esp_ota_write(update_handle, buffer, buffer_offset);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Failed to write OTA data: %s", esp_err_to_name(err));
                esp_ota_abort(update_handle);
                heap_caps_free(buffer);
                return false;
            }

            buffer_offset = 0;
        }

        if (is_last_chunk) {
            break;
        }
    }
    http->Close();
    heap_caps_free(buffer);

    esp_err_t err = esp_ota_end(update_handle);
    if (err != ESP_OK) {
        if (err == ESP_ERR_OTA_VALIDATE_FAILED) {
            ESP_LOGE(TAG, "Image validation failed, image is corrupted");
        } else {
            ESP_LOGE(TAG, "Failed to end OTA: %s", esp_err_to_name(err));
        }
        return false;
    }

    err = esp_ota_set_boot_partition(update_partition);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set boot partition: %s", esp_err_to_name(err));
        return false;
    }

    ESP_LOGI(TAG, "Firmware upgrade successful");
    return true;
}

bool Ota::StartUpgrade(std::function<void(int progress, size_t speed)> callback) {
    return Upgrade(firmware_url_, callback);
}


// Versions are compared as dot-separated decimal numbers. Parsing must never throw: exceptions are
// disabled in this project, so a malformed string from the server would otherwise terminate the
// firmware instead of being reported as an error.
std::expected<std::vector<int>, std::string> Ota::ParseVersion(const std::string& version) {
    std::vector<int> version_numbers;
    // CaccaGotchi: accept a leading "v" ("v0.2.0"), as in our release tags. Release v0.2.0 was
    // built with that string as its version, and must still be able to update itself.
    size_t start = (!version.empty() && (version[0] == 'v' || version[0] == 'V')) ? 1 : 0;

    while (true) {
        size_t end = version.find('.', start);
        std::string segment =
            version.substr(start, end == std::string::npos ? std::string::npos : end - start);

        int value = 0;
        auto [ptr, ec] = std::from_chars(segment.data(), segment.data() + segment.size(), value);
        if (segment.empty() || ec != std::errc() || ptr != segment.data() + segment.size()) {
            return std::unexpected("invalid version segment \"" + segment + "\"");
        }
        version_numbers.push_back(value);

        if (end == std::string::npos) {
            return version_numbers;
        }
        start = end + 1;
    }
}

bool Ota::IsNewVersionAvailable(const std::string& currentVersion, const std::string& newVersion) {
    auto current = ParseVersion(currentVersion);
    if (!current) {
        ESP_LOGW(TAG, "Cannot parse current version \"%s\": %s", currentVersion.c_str(),
                 current.error().c_str());
        return false;
    }

    auto newer = ParseVersion(newVersion);
    if (!newer) {
        // Never report an update we cannot compare, otherwise a malformed version string would
        // trigger a firmware downgrade or an endless upgrade loop.
        ESP_LOGW(TAG, "Ignoring firmware version \"%s\": %s", newVersion.c_str(),
                 newer.error().c_str());
        return false;
    }

    for (size_t i = 0; i < std::min(current->size(), newer->size()); ++i) {
        if ((*newer)[i] > (*current)[i]) {
            return true;
        } else if ((*newer)[i] < (*current)[i]) {
            return false;
        }
    }

    return newer->size() > current->size();
}

std::string Ota::GetActivationPayload() {
    if (!has_serial_number_) {
        return "{}";
    }

    std::string hmac_hex;
#ifdef SOC_HMAC_SUPPORTED
    uint8_t hmac_result[32]; // SHA-256 输出为32字节
    
    // 使用Key0计算HMAC
    esp_err_t ret = esp_hmac_calculate(HMAC_KEY0, (uint8_t*)activation_challenge_.data(), activation_challenge_.size(), hmac_result);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "HMAC calculation failed: %s", esp_err_to_name(ret));
        return "{}";
    }

    for (size_t i = 0; i < sizeof(hmac_result); i++) {
        char buffer[3];
        sprintf(buffer, "%02x", hmac_result[i]);
        hmac_hex += buffer;
    }
#endif

    cJSON *payload = cJSON_CreateObject();
    cJSON_AddStringToObject(payload, "algorithm", "hmac-sha256");
    cJSON_AddStringToObject(payload, "serial_number", serial_number_.c_str());
    cJSON_AddStringToObject(payload, "challenge", activation_challenge_.c_str());
    cJSON_AddStringToObject(payload, "hmac", hmac_hex.c_str());
    auto json_str = cJSON_PrintUnformatted(payload);
    std::string json(json_str);
    cJSON_free(json_str);
    cJSON_Delete(payload);

    ESP_LOGI(TAG, "Activation payload: %s", json.c_str());
    return json;
}

esp_err_t Ota::Activate() {
    if (!has_activation_challenge_) {
        ESP_LOGW(TAG, "No activation challenge found");
        return ESP_FAIL;
    }

    std::string url = GetCheckVersionUrl();
    if (url.empty() || !IsValidUrl(url)) {
        ESP_LOGE(TAG, "Activation URL is not properly set");
        return ESP_ERR_INVALID_ARG;
    }
    if (url.back() != '/') {
        url += "/activate";
    } else {
        url += "activate";
    }

    auto http = SetupHttp();

    std::string data = GetActivationPayload();
    http->SetContent(std::move(data));

    if (auto opened = http->Open("POST", url); !opened) {
        ESP_LOGE(TAG, "Failed to open HTTP connection: %s", opened.error().ToString().c_str());
        return ESP_FAIL;
    }

    auto status_code = http->GetStatusCode();
    if (!status_code) {
        ESP_LOGE(TAG, "Failed to read HTTP status: %s", status_code.error().ToString().c_str());
        return ESP_FAIL;
    }
    if (*status_code == 202) {
        return ESP_ERR_TIMEOUT;
    }
    if (*status_code != 200) {
        ESP_LOGE(TAG, "Failed to activate, code: %d, body: %s", *status_code, http->ReadAll().c_str());
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Activation successful");
    return ESP_OK;
}
