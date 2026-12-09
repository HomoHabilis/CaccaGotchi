// CaccaGotchi: battery test, see caccagotchi_dev.h and tools/battery/README.md.
//
// "battest arm <profile> <cutoff_mv> <max_minutes> <period_s> <run_id> <ip> <port>"
// (sent by tools/battery/battery_test.py over USB while the board charges)
// arms the test. The board notes when its battery is full (the top bar icon
// shows it too). Once the computer is unplugged it runs: the board counts as
// on battery, the listening mode is set by the profile, a fixed scenario of
// button presses and spoken exchanges plays, and a 16-byte record (battery
// mV, what the device was doing) is appended every minute for the first
// kFineMinutes, then every period, to the last
// 64 KB of the OTA slot that is not running (the app is ~2.6 MB of 3 MB, so
// that space is unused, and flashing with tools/dev/flash_app.py never
// touches it). The test state is in NVS ("battest"), so a crash reboot carries
// on. It ends when USB comes back ("battest end" from battery_test.py
// collect, or seen at a sample), at the cutoff voltage, after max_minutes if
// set, or on "battest stop". Off USB, the whole log then goes over Wi-Fi (UDP)
// to the computer that armed it, and at the cutoff the board powers itself
// off (protects the cell). "battest dump" prints it over USB.
#include "caccagotchi_dev.h"

#if CONFIG_CACCAGOTCHI_DEV_BATTERY_TEST

#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#include <driver/usb_serial_jtag.h>
#include <esp_app_desc.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/inet.h>
#include <lwip/sockets.h>
#include <nvs.h>

#include "application.h"

#define TAG "battest"

namespace caccagotchi_dev {

BatteryHooks battery_hooks;

namespace {

enum State : uint8_t { kNone = 0, kArmed = 1, kRunning = 2, kDone = 3 };
enum Profile : uint8_t { kRest = 0, kDaily = 1, kListen = 2, kTalk = 3 };
enum End : uint8_t { kEndNone = 0, kEndCutoff = 1, kEndTime = 2, kEndUsb = 3, kEndStopped = 4 };
const char* const kProfiles[] = {"rest", "daily", "listen", "talk"};
const char* const kStates[] = {"none", "armed", "running", "done"};
const char* const kEnds[] = {"none", "cutoff", "time", "usb", "stopped"};

constexpr uint32_t kMagic = 0x42543033;  // "BT03"
struct Config {
    uint32_t magic;
    uint32_t run_id;
    uint8_t state, profile, end_reason, doze_min;
    uint8_t full;  // the battery was seen full while armed
    uint8_t pad[3];
    uint16_t cutoff_mv, max_minutes;  // 0: no time limit
    uint16_t period_s, host_port;
    uint32_t host_ip;  // network order
};

// Record flags (state at the moment of the sample)
enum : uint8_t {
    kFWake = 1,    // wake word running
    kFWifi = 2,    // Wi-Fi connected
    kFUsb = 4,     // a computer on USB
    kFBoot = 8,    // first record after a reboot (crash) during the run
    kFNight = 16,  // 22-7 local time
    kFStart = 32,
    kFEnd = 64,
};

struct Record {
    uint32_t run_id;
    uint32_t t_s;      // since the test started
    uint16_t mv;
    uint8_t flags;
    uint8_t events;    // since the last record: buttons (low nibble), talks (high)
    uint8_t busy_pct;  // share of the period busy (talking, connecting...)
    uint8_t listen_pct;  // idle with the wake word on (the rest: idle, wake word off)
    uint8_t rssi_neg;  // -dBm, 0 = not connected
    uint8_t sum;
};
static_assert(sizeof(Record) == 16, "record size");
constexpr size_t kLogBytes = 64 * 1024;
// A record a minute at first, where battery_test.py measures the drain rate
// (fine samples), then every period_s: 4096 records last ~13 days at 300 s.
constexpr int kFineMinutes = 360;
constexpr int kFinePeriodS = 60;
constexpr int kMaxRecords = kLogBytes / sizeof(Record);

Config cfg_ = {};
const esp_partition_t* part_ = nullptr;
size_t log_offset_ = 0;
int n_records_ = 0;
int sent_upto_ = 0;          // records already sent live over Wi-Fi
int64_t start_us_ = 0;       // esp_timer time when t_s was 0 (this boot's view)
int64_t next_sample_us_ = 0;
int64_t next_event_us_ = 0;
int event_count_ = 0;
int64_t last_mode_us_[3] = {};
bool booted_mid_run_ = false;
std::atomic<int> buttons_{0}, talks_{0};
std::atomic<bool> wants_wifi_{false};
TaskHandle_t task_ = nullptr;

uint8_t Sum(const Record& r) {
    const uint8_t* p = (const uint8_t*)&r;
    uint8_t s = 0x5a;
    for (size_t i = 0; i + 1 < sizeof(r); i++) s += p[i];
    return s;
}

void SaveConfig() {
    nvs_handle_t h;
    if (nvs_open("battest", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "cfg", &cfg_, sizeof(cfg_));
    nvs_commit(h);
    nvs_close(h);
}

void LoadConfig() {
    nvs_handle_t h;
    size_t len = sizeof(cfg_);
    if (nvs_open("battest", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, "cfg", &cfg_, &len) != ESP_OK || len != sizeof(cfg_) || cfg_.magic != kMagic)
            cfg_ = {};
        nvs_close(h);
    }
}

bool OpenLog() {
    if (part_) return true;
    part_ = esp_ota_get_next_update_partition(nullptr);
    if (!part_ || part_->size < kLogBytes) {
        part_ = nullptr;
        ESP_LOGE(TAG, "no spare OTA slot for the log");
        return false;
    }
    log_offset_ = part_->size - kLogBytes;
    return true;
}

bool ReadRecord(int i, Record* r) {
    return esp_partition_read(part_, log_offset_ + i * sizeof(Record), r, sizeof(*r)) == ESP_OK &&
           r->run_id == cfg_.run_id && r->sum == Sum(*r);
}

// Records of this run already in flash (after a reboot).
void CountRecords() {
    n_records_ = 0;
    Record r;
    while (n_records_ < kMaxRecords && ReadRecord(n_records_, &r)) n_records_++;
}

bool IsNight() {
    time_t t = time(nullptr);
    struct tm tm_now;
    localtime_r(&t, &tm_now);
    return tm_now.tm_year + 1900 >= 2020 && (tm_now.tm_hour >= 22 || tm_now.tm_hour < 7);
}

bool UsbHost() { return usb_serial_jtag_is_connected(); }

int Rssi() {
    wifi_ap_record_t ap = {};
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
}

void FormatRecord(int i, const Record& r, char* out, size_t len) {
    snprintf(out, len, "BT run=%lu i=%d t=%lu mv=%u fl=%u ev=%u busy=%u listen=%u rssi=%d",
             (unsigned long)r.run_id, i, (unsigned long)r.t_s, r.mv, r.flags, r.events, r.busy_pct,
             r.listen_pct, -(int)r.rssi_neg);
}

void FormatHeader(char* out, size_t len) {
    char elf[10] = {};
    esp_app_get_elf_sha256(elf, sizeof(elf));
    int mv = battery_hooks.battery_mv ? battery_hooks.battery_mv() : 0;
    snprintf(out, len,
             "BTH run=%lu state=%s profile=%s cutoff=%u mins=%u period=%u doze=%u end=%s full=%u n=%d mv=%d "
             "usb=%d fw=%s elf=%s",
             (unsigned long)cfg_.run_id, kStates[cfg_.state & 3], kProfiles[cfg_.profile & 3], cfg_.cutoff_mv,
             cfg_.max_minutes, cfg_.period_s, cfg_.doze_min, kEnds[cfg_.end_reason % 5], cfg_.full, n_records_, mv,
             (int)UsbHost(), esp_app_get_description()->version, elf);
}

// Sends records [from, to) and the header to the computer that armed the test.
void Upload(int from, int to) {
    if (!cfg_.host_ip || !cfg_.host_port) return;
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0) return;
    sockaddr_in dest = {};
    dest.sin_family = AF_INET;
    dest.sin_port = htons(cfg_.host_port);
    dest.sin_addr.s_addr = cfg_.host_ip;
    char line[200];
    FormatHeader(line, sizeof(line));
    sendto(s, line, strlen(line), 0, (sockaddr*)&dest, sizeof(dest));
    Record r;
    for (int i = from; i < to; i++) {
        if (!ReadRecord(i, &r)) continue;
        FormatRecord(i, r, line, sizeof(line));
        sendto(s, line, strlen(line), 0, (sockaddr*)&dest, sizeof(dest));
        if (i % 8 == 7) vTaskDelay(pdMS_TO_TICKS(20));  // don't overrun the Wi-Fi queue
    }
    FormatHeader(line, sizeof(line));
    sendto(s, line, strlen(line), 0, (sockaddr*)&dest, sizeof(dest));
    close(s);
}

void UploadRecent() {
    if (!battery_hooks.wifi_connected || !battery_hooks.wifi_connected()) return;
    int from = sent_upto_ - 6;  // resend a few: UDP may lose some
    if (from < 0) from = 0;
    Upload(from, n_records_);
    sent_upto_ = n_records_;
}

void ApplyOverrides() {
    SetUsbPowerOverride(0);  // on battery, even while a just-unplugged full cell reads like a charger
    // listen, talk: wake word always on; rest, daily: as the "auto" setting (2)
    SetWakeOverride(cfg_.profile == kListen || cfg_.profile == kTalk ? 1 : 2);
}

void AddRecord(uint8_t extra_flags) {
    if (n_records_ >= kMaxRecords) return;
    int64_t now = esp_timer_get_time();
    Record r = {};
    r.run_id = cfg_.run_id;
    r.t_s = (uint32_t)((now - start_us_) / 1000000);
    r.mv = (uint16_t)(battery_hooks.battery_mv ? battery_hooks.battery_mv() : 0);
    auto& app = Application::GetInstance();
    bool connected = battery_hooks.wifi_connected && battery_hooks.wifi_connected();
    r.flags = extra_flags | (app.GetAudioService().IsWakeWordRunning() ? kFWake : 0) | (connected ? kFWifi : 0) |
              (UsbHost() ? kFUsb : 0) | (IsNight() ? kFNight : 0);
    if (booted_mid_run_) {
        r.flags |= kFBoot;
        booted_mid_run_ = false;
    }
    int b = buttons_.exchange(0), t = talks_.exchange(0);
    r.events = (uint8_t)((b > 15 ? 15 : b) | ((t > 15 ? 15 : t) << 4));
    int64_t m[3] = {};
    if (battery_hooks.mode_us) battery_hooks.mode_us(m);
    int64_t d[3], total = 0;
    for (int i = 0; i < 3; i++) {
        d[i] = m[i] - last_mode_us_[i];
        if (d[i] < 0) d[i] = 0;
        total += d[i];
        last_mode_us_[i] = m[i];
    }
    if (total > 0) {
        r.busy_pct = (uint8_t)(d[0] * 100 / total);
        r.listen_pct = (uint8_t)(d[1] * 100 / total);
    }
    int rssi = connected ? Rssi() : 0;
    r.rssi_neg = (uint8_t)(rssi < 0 ? -rssi : 0);
    r.sum = Sum(r);
    if (esp_partition_write(part_, log_offset_ + n_records_ * sizeof(Record), &r, sizeof(r)) == ESP_OK) {
        n_records_++;
        char line[200];
        FormatRecord(n_records_ - 1, r, line, sizeof(line));
        ESP_LOGI(TAG, "%s", line);
    }
}

bool WaitWifi(int seconds) {
    for (int i = 0; i < seconds; i++) {
        if (battery_hooks.wifi_connected && battery_hooks.wifi_connected()) return true;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    return false;
}

void Finish(End reason) {
    AddRecord(kFEnd);
    cfg_.state = kDone;
    cfg_.end_reason = reason;
    SaveConfig();
    ESP_LOGW(TAG, "battery test over (%s) after %d records", kEnds[reason], n_records_);
    // Back to the saved settings, and the whole log to the computer (it may
    // have missed live updates): the power policy keeps Wi-Fi on for it.
    // Plugged in: battery_test.py collect reads it over USB. No address (armed
    // without --watch): nobody listens, don't turn Wi-Fi on for it.
    wants_wifi_ = !UsbHost() && cfg_.host_ip && cfg_.host_port;
    SetUsbPowerOverride(-1);
    SetWakeOverride(-1);
    if (!wants_wifi_) {
        // nothing to send
    } else if (WaitWifi(90)) {
        vTaskDelay(pdMS_TO_TICKS(2000));
        for (int pass = 0; pass < 2; pass++) {
            Upload(0, n_records_);
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        ESP_LOGI(TAG, "log sent");
    } else {
        ESP_LOGW(TAG, "no Wi-Fi for the final upload: read it over USB (battest dump)");
    }
    wants_wifi_ = false;
    SetWakeOverride(-1);
    if (reason == kEndCutoff && !UsbHost() && battery_hooks.power_off) {
        ESP_LOGW(TAG, "cutoff reached: powering off to protect the cell");
        vTaskDelay(pdMS_TO_TICKS(1000));
        battery_hooks.power_off();
    }
}

// The scenario: what an owner might do. "daily": by day, a button press
// every hour (wakes Wi-Fi and the wake word for the doze time), every third
// hour a spoken exchange instead. "rest" and "listen": nothing.
// How often ScenarioEvent runs: hourly; talk, every kTalkEveryS: a new
// request as soon as the last conversation is over (it only asks while idle),
// so the device is in conversation most of the time even with short answers.
constexpr int kTalkEveryS = 10;
int64_t EventEveryUs() { return (cfg_.profile == kTalk ? kTalkEveryS : 3600) * 1000000LL; }

void ScenarioEvent() {
    event_count_++;
    if (cfg_.profile == kTalk) {
        // Keep the device in conversation: ask for a story (as the dev "say"),
        // unless one is still going on. The text goes to xiaozhi.me as the
        // wake word, which must stay short: a longer one is refused ("Detect is
        // only for wake words, do not send long texts"). This one is known to
        // work (tools/dev voice-cut runs).
        auto& app = Application::GetInstance();
        if (app.GetDeviceState() == kDeviceStateIdle &&
            battery_hooks.wifi_connected && battery_hooks.wifi_connected()) {
            app.TextInvoke("Raccontami una storia");
            talks_++;
        }
        return;
    }
    if (cfg_.profile != kDaily || IsNight() || !on_button) return;
    bool talk = event_count_ % 3 == 0;
    ESP_LOGI(TAG, "scenario %d: button%s", event_count_, talk ? " + talk" : "");
    on_button(0);  // BOOT click: next screen, wakes from a doze
    buttons_++;
    if (WaitWifi(40)) {
        if (talk) {
            vTaskDelay(pdMS_TO_TICKS(3000));  // wake word back on, as a person would wait
            Application::GetInstance().TextInvoke("Ciao! Come stai oggi?");
            talks_++;
            vTaskDelay(pdMS_TO_TICKS(60000));  // the answer
        }
        UploadRecent();
    }
}

// Time to the next record: a minute during the first kFineMinutes.
int64_t PeriodUs() {
    int64_t t_min = (esp_timer_get_time() - start_us_) / 60000000LL;
    return (t_min < kFineMinutes ? kFinePeriodS : cfg_.period_s) * 1000000LL;
}

void StartRun() {
    int64_t now = esp_timer_get_time();
    start_us_ = now;
    cfg_.state = kRunning;
    // read now, not at "arm": right after flashing the pet settings may not be loaded yet
    if (battery_hooks.doze_minutes) cfg_.doze_min = battery_hooks.doze_minutes();
    SaveConfig();
    if (battery_hooks.mode_us) battery_hooks.mode_us(last_mode_us_);
    ApplyOverrides();
    ESP_LOGW(TAG, "unplugged: battery test running (%s)", kProfiles[cfg_.profile & 3]);
    AddRecord(kFStart);
    next_sample_us_ = now + PeriodUs();
    next_event_us_ = now + (cfg_.profile == kTalk ? 30 * 1000000LL : EventEveryUs());
}

void Task(void*) {
    while (!battery_hooks.battery_mv) vTaskDelay(pdMS_TO_TICKS(500));
    if (cfg_.state == kRunning) {
        // A reboot during the run (crash): carry on, time continues from the
        // last record (plus about half a period).
        CountRecords();
        Record last;
        uint32_t t = n_records_ > 0 && ReadRecord(n_records_ - 1, &last) ? last.t_s + cfg_.period_s / 2 : 0;
        int64_t now = esp_timer_get_time();
        start_us_ = now - (int64_t)t * 1000000LL;
        booted_mid_run_ = true;
        sent_upto_ = n_records_;
        vTaskDelay(pdMS_TO_TICKS(5000));  // let the board's power policy start
        ApplyOverrides();
        if (battery_hooks.mode_us) battery_hooks.mode_us(last_mode_us_);
        next_sample_us_ = now + PeriodUs();
        next_event_us_ = start_us_ + (int64_t)(t * 1000000LL / EventEveryUs() + 1) * EventEveryUs();
        event_count_ = t / 3600;
        ESP_LOGW(TAG, "rebooted during the battery test: resuming at %lu s, %d records", (unsigned long)t,
                 n_records_);
    } else if (cfg_.state == kDone || cfg_.state == kArmed) {
        CountRecords();
    }
    for (;;) {
        int64_t now = esp_timer_get_time();
        TickType_t wait = portMAX_DELAY;
        if (cfg_.state == kArmed) {
            if (!cfg_.full && battery_hooks.charge_state && battery_hooks.charge_state() == 2) {
                cfg_.full = 1;  // PET_BATT_FULL
                SaveConfig();
                ESP_LOGW(TAG, "battery full: unplug to start the test");
            }
            if (!UsbHost()) StartRun();
            else wait = pdMS_TO_TICKS(2000);  // plugged into the computer: awake anyway
        }
        if (cfg_.state == kRunning) {
            if (now >= next_sample_us_) {
                next_sample_us_ += PeriodUs();
                if (next_sample_us_ < now) next_sample_us_ = now + PeriodUs();
                int prev_mv = 0;
                Record last;
                if (n_records_ > 0 && ReadRecord(n_records_ - 1, &last)) prev_mv = last.mv;
                AddRecord(0);
                Record cur;
                ReadRecord(n_records_ - 1, &cur);
                uint32_t minutes = cur.t_s / 60;
                // a sample taken during a sound or a Wi-Fi burst reads low:
                // the cutoff needs 3 in a row
                static int below = 0;
                below = cur.mv && cur.mv < cfg_.cutoff_mv ? below + 1 : 0;
                if (UsbHost() || (prev_mv && cur.mv > prev_mv + 60)) Finish(kEndUsb);  // plugged back
                else if (below >= 3) Finish(kEndCutoff);
                else if (cfg_.max_minutes && minutes >= cfg_.max_minutes) Finish(kEndTime);
                else if (n_records_ >= kMaxRecords) Finish(kEndStopped);
                else UploadRecent();  // only if Wi-Fi happens to be on
            }
            if (cfg_.state == kRunning && esp_timer_get_time() >= next_event_us_) {
                next_event_us_ += EventEveryUs();
                ScenarioEvent();
            }
            if (cfg_.state == kRunning) {
                int64_t next = next_sample_us_ < next_event_us_ ? next_sample_us_ : next_event_us_;
                int64_t ms = (next - esp_timer_get_time()) / 1000;
                wait = pdMS_TO_TICKS(ms > 0 ? ms : 1) + 1;
            }
        }
        ulTaskNotifyTake(pdTRUE, wait);
    }
}

void Poke() {
    if (task_) xTaskNotifyGive(task_);
}

}  // namespace

bool BatteryTestWantsWifi() { return wants_wifi_.load(); }

void BatteryTestStart() {
    LoadConfig();
    if (!OpenLog()) return;
    xTaskCreate(Task, "battest", 4096, nullptr, 2, &task_);
}

void BatteryTestCommand(const std::string& args) {
    char line[220];
    if (args.rfind("arm ", 0) == 0) {
        char profile[12] = {}, ip[40] = {};
        unsigned cutoff = 0, minutes = 0, period = 0, port = 0;
        unsigned long run = 0;
        if (sscanf(args.c_str() + 4, "%11s %u %u %u %lu %39s %u", profile, &cutoff, &minutes, &period, &run, ip,
                   &port) != 7 ||
            cutoff < 3000 || cutoff > 4100 || period < 30 || period > 3600 || !part_) {
            ESP_LOGW(TAG, "usage: battest arm rest|daily|listen|talk <cutoff_mv> <max_minutes> <period_s> <run_id> <ip> <port>");
            return;
        }
        Config c = {};
        c.magic = kMagic;
        c.run_id = (uint32_t)run;
        c.profile = strcmp(profile, "rest") == 0     ? kRest
                    : strcmp(profile, "listen") == 0 ? kListen
                    : strcmp(profile, "talk") == 0   ? kTalk
                                                     : kDaily;
        c.cutoff_mv = cutoff;
        c.max_minutes = minutes;
        c.period_s = period;
        c.host_port = port;
        inet_pton(AF_INET, ip, &c.host_ip);
        c.doze_min = battery_hooks.doze_minutes ? battery_hooks.doze_minutes() : 0;
        c.state = kArmed;
        ESP_LOGI(TAG, "erasing the log...");
        esp_partition_erase_range(part_, log_offset_, kLogBytes);
        cfg_ = c;
        n_records_ = sent_upto_ = 0;
        SaveConfig();
        ESP_LOGW(TAG, "armed: charge until the top bar battery icon is full, then unplug");
        Poke();
    } else if (args == "end") {
        // battery_test.py collect, board plugged back in
        if (cfg_.state == kRunning) Finish(UsbHost() ? kEndUsb : kEndStopped);
        else ESP_LOGI(TAG, "battery test over (not running: %s)", kStates[cfg_.state & 3]);
    } else if (args == "stop") {
        if (cfg_.state == kRunning) Finish(kEndStopped);
        else if (cfg_.state == kArmed) {
            cfg_.state = kNone;
            SaveConfig();
        }
    } else if (args == "clear") {
        cfg_.state = kNone;
        SaveConfig();
        SetWakeOverride(-1);
        SetUsbPowerOverride(-1);
    } else if (args == "dump") {
        CountRecords();
        FormatHeader(line, sizeof(line));
        ESP_LOGI(TAG, "%s", line);
        Record r;
        for (int i = 0; i < n_records_; i++) {
            if (!ReadRecord(i, &r)) break;
            FormatRecord(i, r, line, sizeof(line));
            ESP_LOGI(TAG, "%s", line);
            if (i % 16 == 15) vTaskDelay(pdMS_TO_TICKS(10));
        }
        ESP_LOGI(TAG, "BTEND n=%d", n_records_);
    } else {
        FormatHeader(line, sizeof(line));
        ESP_LOGI(TAG, "%s", line);
    }
}

}  // namespace caccagotchi_dev

#endif  // CONFIG_CACCAGOTCHI_DEV_BATTERY_TEST
