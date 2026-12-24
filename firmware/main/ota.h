#ifndef _OTA_H
#define _OTA_H

#include <cstddef>
#include <expected>
#include <functional>
#include <string>
#include <cJSON.h>
#include <string_view>
#include <vector>

#include <esp_err.h>
#include <sys/time.h>
#include <sdkconfig.h>
#include "board.h"
#include "network_error.h"

class Ota {
public:
    // The maximum URL length in bytes, shared with the config portal.
    static constexpr std::size_t kMaxUrlLength = 255;

    // Accept an absolute HTTP(S) URL, or an empty value to use the default.
    // URLs must be ASCII; non-ASCII characters must be percent-encoded.
    static bool IsValidUrl(std::string_view url);

    Ota();
    ~Ota();

    NetworkResult<> CheckVersion();
    // CaccaGotchi: ask the server again, only for its time (nothing else in the answer is
    // used). Sets the clock as CheckVersion() does; false when there was no time.
    bool SyncClock();
    // CaccaGotchi: how the clock is set to the server's time; settimeofday if null.
    static void (*set_clock)(const struct timeval& tv);
    esp_err_t Activate();
    bool HasActivationChallenge() { return has_activation_challenge_; }
    bool HasNewVersion() { return has_new_version_; }
#if CONFIG_CACCAGOTCHI_OWN_UPDATES
    // New speech models / assets were queued for download at the next boot.
    bool HasAssetsUpdate() const { return has_assets_update_; }
    // True when the battery is too low to start an update safely (below
    // CONFIG_CACCAGOTCHI_UPDATE_MIN_BATTERY and not charging). Logs why.
    static bool BatteryTooLowToUpdate();
    // Later checks while running (the AI server is not asked): reads only our
    // manifest, then HasNewVersion() / HasAssetsUpdate() as after CheckVersion().
    // False when the manifest could not be read.
    bool CheckOwnUpdates();
#endif
    bool HasMqttConfig() { return has_mqtt_config_; }
    bool HasWebsocketConfig() { return has_websocket_config_; }
    bool HasActivationCode() { return has_activation_code_; }
    bool HasServerTime() { return has_server_time_; }
    bool StartUpgrade(std::function<void(int progress, size_t speed)> callback);
    static bool Upgrade(const std::string& firmware_url, std::function<void(int progress, size_t speed)> callback);
    void MarkCurrentVersionValid();

    const std::string& GetFirmwareVersion() const { return firmware_version_; }
    const std::string& GetCurrentVersion() const { return current_version_; }
    const std::string& GetFirmwareUrl() const { return firmware_url_; }
    const std::string& GetActivationMessage() const { return activation_message_; }
    const std::string& GetActivationCode() const { return activation_code_; }
    std::string GetCheckVersionUrl();
#if CONFIG_CACCAGOTCHI_LOCAL_SERVER
    // CaccaGotchi: Settings > Server. 0 = XiaoZhi (xiaozhi.me, or the setup portal's
    // custom OTA URL), 1 = the local server (CONFIG_CACCAGOTCHI_LOCAL_SERVER_URL).
    static int ServerChoice();
    static void SetServerChoice(int choice);
    // What this boot uses: -1 not known yet, 0 XiaoZhi, 1 local, 2 local chosen but not found.
    static int ServerInUse();
#endif

private:
#if CONFIG_CACCAGOTCHI_LOCAL_SERVER
    NetworkResult<> CheckVersionAt(const std::string& url);
    std::string CloudUrl();
    std::string used_url_;  // the server that answered (Activate() asks the same one)
#endif
    std::string activation_message_;
    std::string activation_code_;
    bool has_new_version_ = false;
#if CONFIG_CACCAGOTCHI_OWN_UPDATES
    bool has_assets_update_ = false;
#endif
    bool has_mqtt_config_ = false;
    bool has_websocket_config_ = false;
    bool has_server_time_ = false;
    bool has_activation_code_ = false;
    bool has_serial_number_ = false;
    bool has_activation_challenge_ = false;
    std::string current_version_;
    std::string firmware_version_;
    std::string firmware_url_;
    std::string activation_challenge_;
    std::string serial_number_;
    int activation_timeout_ms_ = 30000;

    std::function<void(int progress, size_t speed)> upgrade_callback_;
    std::expected<std::vector<int>, std::string> ParseVersion(const std::string& version);
    bool IsNewVersionAvailable(const std::string& currentVersion, const std::string& newVersion);
#if CONFIG_CACCAGOTCHI_OWN_UPDATES
    bool CheckOwnFirmwareManifest();
    void CheckOwnAssets(cJSON* assets);
#endif
    std::string GetActivationPayload();
    std::unique_ptr<Http> SetupHttp();
    NetworkResult<std::string> RequestConfig(const std::string& url = "");
    bool ApplyServerTime(cJSON* root);
};

#endif // _OTA_H
