// CaccaGotchi: see pet_display.h.
#include "sdkconfig.h"
#if CONFIG_CACCAGOTCHI_PET
#include "pet_display.h"
#if CONFIG_CACCAGOTCHI_DEV_CONSOLE
#include "dev/caccagotchi_dev.h"
#endif

#include <esp_app_desc.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_random.h>
#include <nvs.h>
#include <sys/time.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include "application.h"
#include "board.h"
#include "settings.h"
#include "audio/codecs/es8311_audio_codec.h"
#include "assets/lang_config.h"
#include "mcp_server.h"
#include "ota.h"
#include "system_strings_it.h"

#define TAG "PetDisplay"
#define NVS_NAMESPACE "caccagotchi"
// Wake word "off at night" hours (local time).
#define CACCAGOTCHI_NIGHT_FROM_H 22
#define CACCAGOTCHI_NIGHT_TO_H 7

namespace {

// XiaoZhi sets the system clock to local time from its server, so the
// UTC offset seen by the pet is 0.
int64_t PlatformNow() { return (int64_t)time(nullptr); }
int PlatformUtcOffset() { return 0; }
uint32_t PlatformRandom() { return esp_random(); }
void PlatformTalk() { Application::GetInstance().ToggleChatState(); }  // only sets an event bit

// One NVS blob per key: "pet2", "diary", "gift" (and "pet", up to 0.8, only read).
size_t PlatformLoad(const char* key, void* buf, size_t len) {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return 0;
    size_t n = len;
    esp_err_t err = nvs_get_blob(h, key, buf, &n);
    nvs_close(h);
    return err == ESP_OK ? n : 0;
}

void PlatformSave(const char* key, const void* buf, size_t len) {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    esp_err_t err = nvs_set_blob(h, key, buf, len);
    if (err == ESP_OK) err = nvs_commit(h);
    if (err != ESP_OK) ESP_LOGE(TAG, "Saving \"%s\" (%u bytes): %s", key, (unsigned)len, esp_err_to_name(err));
    nvs_close(h);
}

// Screen language, kept apart from the pet blob .
int PlatformLoadLang() {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return -1;
    uint8_t v = 0;
    esp_err_t err = nvs_get_u8(h, "lang", &v);
    nvs_close(h);
    return err == ESP_OK ? v : -1;
}

void PlatformSaveLang(int lang) {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_u8(h, "lang", (uint8_t)lang) == ESP_OK) nvs_commit(h);
    nvs_close(h);
}

// Wake word setting (pet_wake_mode_t), read by the board's power policy.
std::atomic<int> g_wake_mode{PET_WAKE_AUTO};

int PlatformLoadWakeMode() {
    nvs_handle_t h;
    int mode = -1;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        uint8_t v = 0;
        if (nvs_get_u8(h, "wake", &v) == ESP_OK && v < PET_WAKE_COUNT) mode = v;
        nvs_close(h);
    }
    // never chosen: auto; "off at night" (no longer offered) becomes auto,
    // off at night
    g_wake_mode = pet_wake_mode_normalize(mode);
    return mode;
}

void PlatformSaveWakeMode(int mode) {
    g_wake_mode = mode;
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_u8(h, "wake", (uint8_t)mode) == ESP_OK) nvs_commit(h);
    nvs_close(h);
    if (PetDisplay::on_wake_mode_changed) PetDisplay::on_wake_mode_changed();
}

// Doze time for the auto listening modes, in minutes (NVS "doze").
std::atomic<int> g_doze_min{CONFIG_CACCAGOTCHI_AUTO_DOZE_MIN};

int PlatformLoadDozeMin() {
    nvs_handle_t h;
    int minutes = -1;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        uint8_t v = 0;
        if (nvs_get_u8(h, "doze", &v) == ESP_OK && v > 0) minutes = v;
        nvs_close(h);
    }
    g_doze_min = minutes > 0 ? minutes : CONFIG_CACCAGOTCHI_AUTO_DOZE_MIN;
    return g_doze_min;
}

void PlatformSaveDozeMin(int minutes) {
    g_doze_min = minutes;
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_u8(h, "doze", (uint8_t)minutes) == ESP_OK) nvs_commit(h);
    nvs_close(h);
    // the board re-arms its doze timer with the new time
    if (PetDisplay::on_wake_mode_changed) PetDisplay::on_wake_mode_changed();
}

// Speaker volume (Stats screen). The codec keeps it in NVS ("audio" /
// "output_volume", the same value the voice tool sets). Read from NVS rather
// than from the codec: the pet UI is created before the codec is started.
int PlatformLoadVolume() {
    Settings settings("audio", false);
    int v = settings.GetInt("output_volume", 70);
    int max = Es8311AudioCodec::MaxVolume();  // the codec caps it too (AEC)
    return v > max ? max : v;
}

int PlatformMaxVolume() { return Es8311AudioCodec::MaxVolume(); }

// Set it and play a short sound, so the owner hears the new level.
void PlatformSaveVolume(int volume) {
    Board::GetInstance().GetAudioCodec()->SetOutputVolume(volume);
    Application::GetInstance().GetAudioService().PlaySound(Lang::Sounds::OGG_POPUP);
}

// Night hours (local time), the same as the wake word's "off at night". Before
// the first clock sync the time is unknown: counted as day.
bool NightNow() {
    time_t now = time(nullptr);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    return tm_now.tm_year + 1900 >= 2020 &&
           (tm_now.tm_hour >= CACCAGOTCHI_NIGHT_FROM_H || tm_now.tm_hour < CACCAGOTCHI_NIGHT_TO_H);
}

// Attention sound: the pet just started needing the owner (hungry, thirsty,
// potty, sick, accident). pet_ui already skips it while the pet sleeps; here
// it also stays quiet in the night hours and never plays over a conversation
// or an update. The low battery sound follows the same rules. Only these:
// button clicks and game sounds stay silent.
void PlatformBeep(pet_beep_t kind) {
    if ((kind != PET_BEEP_ATTENTION && kind != PET_BEEP_LOW_BATTERY) || NightNow()) return;
    auto& app = Application::GetInstance();
    if (app.GetDeviceState() != kDeviceStateIdle) return;
    bool battery = kind == PET_BEEP_LOW_BATTERY;
    ESP_LOGI(TAG, "%s beep", battery ? "Low battery" : "Attention");
    app.GetAudioService().PlaySound(battery ? Lang::Sounds::OGG_LOW_BATTERY : Lang::Sounds::OGG_EXCLAMATION);
}

int PlatformPower(pet_power_t* out) { return PetDisplay::get_power ? PetDisplay::get_power(out) : 0; }
int PlatformOffline() { return PetDisplay::get_offline ? PetDisplay::get_offline() : 0; }
int PlatformSetupPhones() { return PetDisplay::setup_phones; }
int PlatformBattery(int* percent) { return PetDisplay::get_battery ? PetDisplay::get_battery(percent) : PET_BATT_NONE; }

// The owner confirmed "Reset Wi-Fi" (pet_ui saved the pet already). Runs in the
// UI with the LVGL lock held: show what happens, the board does the rest.
void PlatformResetWifi() {
    pet_ui_notice(PET_TR("Wi-Fi dimenticato.\nMi riavvio e apro\nl'hotspot di setup...",
                         "Wi-Fi forgotten.\nRestarting into the\nsetup hotspot..."));
    if (PetDisplay::reset_wifi) PetDisplay::reset_wifi();
}

#if CONFIG_CACCAGOTCHI_LOCAL_SERVER
// Settings > Server: what is chosen, and whether the local one was found at power on.
int PlatformLoadServer() {
    if (Ota::ServerChoice() == 0) return PET_SERVER_XIAOZHI;
    return Ota::ServerInUse() == 2 ? PET_SERVER_LOCAL_MISSING : PET_SERVER_LOCAL;
}

// The local server's voice (Settings, and self.voice.set when the owner asks the pet). Kept on
// the board so the menu shows it; the server reads it from self.pet.get_status every turn.
int VoiceSetting() {
    Settings settings(NVS_NAMESPACE, false);
    int v = settings.GetInt("voice", 0);
    return v >= 0 && v < PET_VOICE_COUNT ? v : 0;
}

void SetVoiceSetting(int voice) {
    Settings settings(NVS_NAMESPACE, true);
    settings.SetInt("voice", voice >= 0 && voice < PET_VOICE_COUNT ? voice : 0);
}

int PlatformLoadVoice() { return VoiceSetting(); }
void PlatformSaveVoice(int voice) { SetVoiceSetting(voice); }

// The owner confirmed a switch (pet_ui saved the pet already; UI task, LVGL lock held). The
// protocol and its server are chosen at power on: save and restart.
void PlatformSaveServer(int server) {
    Ota::SetServerChoice(server == PET_SERVER_LOCAL ? 1 : 0);
    pet_ui_notice(server == PET_SERVER_LOCAL
                      ? PET_TR("Server: Mac locale.\nMi riavvio...", "Server: local Mac.\nRestarting...")
                      : PET_TR("Server: XiaoZhi.\nMi riavvio...", "Server: XiaoZhi.\nRestarting..."));
    xTaskCreate([](void*) {
        vTaskDelay(pdMS_TO_TICKS(2500));  // let the e-paper show the notice
        auto& app = Application::GetInstance();
        app.Schedule([&app]() { app.Reboot(); });
        vTaskDelete(NULL);
    }, "server_switch", 4096, nullptr, 2, nullptr);
}
#endif

// "Updates: check now" (UI task, LVGL lock held): the board does it.
void PlatformCheckUpdate() {
    if (PetDisplay::check_update) PetDisplay::check_update();
    else pet_ui_update_status(PET_UPDATE_FAILED);
}

void PlatformGiftWrapped() {
    if (PetDisplay::gift_wrapped) PetDisplay::gift_wrapped();
}

// Match `text` against an English template whose only placeholders are %s / %d, and on a
// match write the Italian template with the same values into `out`.
bool MatchTemplate(const char* tmpl, const char* it, const std::string& text, std::string& out) {
    std::vector<std::string> parts(1), values;
    for (const char* p = tmpl; *p; p++) {
        if (p[0] == '%' && (p[1] == 's' || p[1] == 'd')) {
            parts.emplace_back();
            p++;
        } else {
            parts.back() += *p;
        }
    }
    if (parts.size() < 2 || text.compare(0, parts[0].size(), parts[0]) != 0) return false;
    size_t pos = parts[0].size();
    for (size_t i = 1; i < parts.size(); i++) {
        size_t next = i + 1 == parts.size()
                          ? (text.size() >= parts[i].size() ? text.size() - parts[i].size() : std::string::npos)
                          : text.find(parts[i], pos);
        if (next == std::string::npos || next < pos || text.compare(next, parts[i].size(), parts[i]) != 0) {
            return false;
        }
        values.push_back(text.substr(pos, next - pos));
        pos = next + parts[i].size();
    }
    out.clear();
    size_t v = 0;
    for (const char* p = it; *p; p++) {
        if (p[0] == '%' && (p[1] == 's' || p[1] == 'd') && v < values.size()) {
            out += values[v++];
            p++;
        } else {
            out += *p;
        }
    }
    return true;
}

// XiaoZhi is built in English; show its system messages in Italian when that is the
// screen language. Whole templated messages first, then every known message inside the text
// (Wi-Fi setup notices are several messages joined together).
// Whole-message system strings with values ("Say "Ciao CaccaGotchi" to wake me."):
// true and the Italian text in out when `text` matches one.
bool LocalizeTemplate(const std::string& text, std::string& out) {
    if (pet_lang != PET_LANG_IT || text.empty()) return false;
    for (const auto& e : kSystemStringsIt) {
        if (strstr(e.en, "%") && MatchTemplate(e.en, e.it, text, out)) return true;
    }
    return false;
}

std::string Localize(const char* text) {
    std::string s(text ? text : "");
    if (pet_lang != PET_LANG_IT || s.empty()) return s;
    std::string out;
    if (LocalizeTemplate(s, out)) return out;
    for (const auto& e : kSystemStringsIt) {
        if (strstr(e.en, "%") || strlen(e.en) < 4) continue;
        for (size_t at = s.find(e.en); at != std::string::npos; at = s.find(e.en, at + strlen(e.it))) {
            s.replace(at, strlen(e.en), e.it);
        }
    }
    return s;
}

// What the owner just did from the menu, for get_status ("just_happened").
std::mutex g_just_mutex;
std::string g_just_happened;
int64_t g_just_at_us = 0;

void SetJustHappened(const std::string& text) {
    std::lock_guard<std::mutex> lock(g_just_mutex);
    g_just_happened = text;
    g_just_at_us = esp_timer_get_time();
}

// The owner did something from the menu: let the pet comment on it out loud,
// when the wake word setting allows talking now and nothing else is going on.
// xiaozhi.me only accepts a wake-word-sized opener ("Detect is only for wake
// words, do not send long texts"), so the device opens with a short cue word
// and leaves the details in get_status.
void PlatformActed(pet_action_t action, int arg, int arg2, const pet_result_t* r) {
    if (!PetDisplay::VoiceAllowedNow()) return;
    auto& app = Application::GetInstance();
    auto state = app.GetDeviceState();
    // From idle, or in the middle of a conversation (TextInvoke restarts it).
    if (state != kDeviceStateIdle && state != kDeviceStateListening && state != kDeviceStateSpeaking) {
        return;
    }
    std::string what;
    // Short opener per action: the server takes it as the owner's first words
    // and answers in character. It must stay wake-word short (~10 chars).
    const char* cue = nullptr;
    switch (action) {
        case PET_ACT_FEED:
            cue = "Pappa!";
            what = arg == PET_FOOD_VEGGIES ? "mi ha dato delle verdure"
                   : arg == PET_FOOD_SNACK ? "mi ha dato uno snack"
                                           : "mi ha dato un pasto";
            break;
        case PET_ACT_DRINK:
            cue = "Acqua!"; what = "mi ha dato da bere"; break;
        case PET_ACT_POTTY:
            cue = "Vasino!"; what = "mi ha portato in bagno"; break;
        case PET_ACT_FLUSH:
            cue = "Pulizie!"; what = "ha pulito le mie cacche"; break;
        case PET_ACT_PLAY:
            cue = "Giochiamo!";
            what = "ha giocato con me (round vinti: " + std::to_string(arg) + " su 5)";
            break;
        case PET_ACT_MEDICINE:
            cue = "Medicina!"; what = "mi ha dato la medicina"; break;
        case PET_ACT_LOG_POOP:
            cue = "Mia cacca!";
            what = "ha registrato la SUA cacca, tipo Bristol " + std::to_string(arg);
            if (arg2 > 0) what += ", " + std::to_string(arg2 * 100) + " g";
            what += ", e io l'ho mangiata";
            break;
        default: return;
    }
    std::string text = "Il padrone " + what + " dal menu. ";
    text += r->status == PET_OK ? "Riuscita." : "Non riuscita.";
    if (r->msg && *r->msg) text += std::string(" Sullo schermo ho detto: ") + r->msg;
    // Goes into a JSON string as is.
    for (auto& c : text) {
        if (c == '"' || c == '\\' || (unsigned char)c < 0x20) c = '\'';
    }
    SetJustHappened(text);
    ESP_LOGI(TAG, "Voice reaction (%s): %s", cue, text.c_str());
    app.TextInvoke(cue);
}

// "% self.pet.get_status...", "% self.get_device_status..." and the like.
bool IsToolNotice(const std::string& text) {
    size_t i = text.find_first_not_of(" \t");
    if (i == std::string::npos) return false;
    if (text[i] == '%') return true;
    return text.compare(i, 5, "self.") == 0 || text.find("self.pet.") != std::string::npos;
}

bool ShowsNotice(DeviceState s) {
    return s == kDeviceStateWifiConfiguring || s == kDeviceStateActivating ||
           s == kDeviceStateUpgrading || s == kDeviceStateFatalError;
}

}  // namespace

void (*PetDisplay::on_wake_mode_changed)() = nullptr;
int (*PetDisplay::get_power)(pet_power_t* out) = nullptr;
int (*PetDisplay::get_battery)(int* percent) = nullptr;
void (*PetDisplay::reset_wifi)() = nullptr;
void (*PetDisplay::check_update)() = nullptr;
void (*PetDisplay::gift_wrapped)() = nullptr;
void (*PetDisplay::on_clock_set)() = nullptr;
bool (*PetDisplay::wifi_setup)(const char* notice) = nullptr;
int (*PetDisplay::get_offline)() = nullptr;
std::atomic<int> PetDisplay::setup_phones{-1};
PetDisplay* PetDisplay::instance_ = nullptr;

void PetDisplay::ReportUpdateStatus(int status) {
    if (instance_ == nullptr) return;
    DisplayLockGuard lock(instance_);
    pet_ui_update_status(status);
}
void (*PetDisplay::on_user_activity)() = nullptr;
std::atomic<bool> PetDisplay::voice_ready{true};
std::atomic<bool> PetDisplay::listen_tonight{false};
std::atomic<bool> PetDisplay::hide_network_notices{false};

int PetDisplay::WakeMode() { return g_wake_mode; }
int PetDisplay::DozeMinutes() { return g_doze_min; }

bool PetDisplay::AutoListening() {
    int mode = WakeMode();
    return mode == PET_WAKE_AUTO || mode == PET_WAKE_AUTO_NIGHT_OFF;
}

bool PetDisplay::VoiceAllowedNow() {
    if (GiftActive()) return false;  // parcels do not listen
#if CONFIG_CACCAGOTCHI_DEV_CONSOLE
    if (caccagotchi_dev::WakeOverride() == 2) return voice_ready;
    if (caccagotchi_dev::WakeOverride() >= 0) return caccagotchi_dev::WakeOverride() == 1;
#endif
    switch (WakeMode()) {
        case PET_WAKE_OFF: return false;
        case PET_WAKE_AUTO: return voice_ready;  // false while dozing / Wi-Fi coming back
        case PET_WAKE_AUTO_NIGHT_OFF:
        case PET_WAKE_NIGHT_OFF: {
            if (WakeMode() == PET_WAKE_AUTO_NIGHT_OFF && !voice_ready) return false;
            // XiaoZhi sets the system clock to local time
            return !NightNow() || listen_tonight;
        }
        default: return true;
    }
}

// CaccaGotchi (battery): the pet ticks every 100 ms, but once a second while
// it is quiet; anything that can change the screen brings 100 ms back first.
static constexpr uint32_t kTickMs = 100, kQuietTickMs = 1000;
static uint32_t g_tick_period = kTickMs;  // LVGL has no getter

void PetDisplay::SetupUI() {
    // Deliberately not LcdDisplay::SetupUI(): the pet owns the whole screen.
    Display::SetupUI();
    instance_ = this;
    DisplayLockGuard lock(this);
    static const pet_platform_t platform = {
        .now = PlatformNow,
        .utc_offset_min = PlatformUtcOffset,
        .load = PlatformLoad,
        .save = PlatformSave,
        .beep = PlatformBeep,
        .random = PlatformRandom,
        // e-paper: a partial refresh every 2 s keeps the pet alive without
        // constant flicker
        .idle_frame_ms = 2000,
#if CONFIG_CACCAGOTCHI_BOOT_HOLD_TALKS
        .talk = PlatformTalk,
#else
        .talk = nullptr,
#endif
        .load_lang = PlatformLoadLang,
        .save_lang = PlatformSaveLang,
        .load_wake_mode = PlatformLoadWakeMode,
        .save_wake_mode = PlatformSaveWakeMode,
        .load_doze_min = PlatformLoadDozeMin,
        .save_doze_min = PlatformSaveDozeMin,
        .load_volume = PlatformLoadVolume,
        .save_volume = PlatformSaveVolume,
        .max_volume = PlatformMaxVolume,
        .power = PlatformPower,
        .acted = PlatformActed,
        .reset_wifi = PlatformResetWifi,
        .check_update = PlatformCheckUpdate,
        .version = esp_app_get_description()->version,
        .battery = PlatformBattery,
        .gift_wrapped = PlatformGiftWrapped,
        .offline = PlatformOffline,
        .setup_phones = PlatformSetupPhones,
#if CONFIG_CACCAGOTCHI_LOCAL_SERVER
        .load_server = PlatformLoadServer,
        .save_server = PlatformSaveServer,
        .load_voice = PlatformLoadVoice,
        .save_voice = PlatformSaveVoice,
#endif
    };
    lv_obj_t* screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_white(), 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    pet_ui_create(screen, &platform);
    Ota::set_clock = SetClock;
    tick_timer_ = lv_timer_create(TickCb, kTickMs, this);
}

void PetDisplay::TickCb(lv_timer_t* timer) {
    // runs in the LVGL task, which already holds the LVGL lock
    pet_ui_tick(lv_tick_get());
    uint32_t want = pet_ui_quiet() ? kQuietTickMs : kTickMs;
    if (g_tick_period != want) {
        g_tick_period = want;
        lv_timer_set_period(timer, want);
    }
}

// Called with the LVGL lock held.
void PetDisplay::TickFast() {
    if (tick_timer_ && g_tick_period != kTickMs) {
        g_tick_period = kTickMs;
        lv_timer_set_period(tick_timer_, kTickMs);
        lv_timer_ready(tick_timer_);
    }
}

void PetDisplay::SetDozing(bool dozing) {
    if (instance_ == nullptr) return;
    DisplayLockGuard lock(instance_);
    if (pet_ui_dozing() == dozing) return;
    ESP_LOGI(TAG, "Pet screen %s", dozing ? "dozing: redraws only on change" : "awake");
    pet_ui_set_dozing(dozing);
    if (!dozing) instance_->TickFast();
}

// LVGL task, lock held (called from the flush).
int PetDisplay::ScreenKind() { return pet_ui_screen_kind(); }

void PetDisplay::Button(pet_button_t button, pet_press_t press) {
    if (on_user_activity) on_user_activity();  // wakes the device from a doze
    DisplayLockGuard lock(this);
    TickFast();
    pet_ui_button(button, press);
}

pet_result_t PetDisplay::Do(pet_action_t action, int arg, int arg2) {
    DisplayLockGuard lock(this);
    TickFast();
    return pet_ui_do(action, arg, arg2);
}

std::string PetDisplay::StatusJson() {
    DisplayLockGuard lock(this);
    char buf[640];
    pet_status_json(pet_ui_pet(), PlatformNow(), buf, sizeof buf);
    std::string json(buf);
    // Add what the owner just did from the menu, once, if it is recent.
    std::lock_guard<std::mutex> just_lock(g_just_mutex);
    if (!g_just_happened.empty() && esp_timer_get_time() - g_just_at_us < 120 * 1000000LL &&
        json.size() > 1 && json.back() == '}') {
        json.pop_back();
        json += ",\"just_happened\":\"" + g_just_happened + "\"}";
    }
    g_just_happened.clear();
#if CONFIG_CACCAGOTCHI_LOCAL_SERVER
    if (json.size() > 1 && json.back() == '}') {
        json.pop_back();
        json += ",\"voice\":" + std::to_string(VoiceSetting()) + "}";
    }
#endif
    return json;
}

void PetDisplay::PowerOff(bool battery) {
    DisplayLockGuard lock(this);
    TickFast();
    pet_ui_power_off(battery);
}

bool PetDisplay::GiftActive() { return instance_ != nullptr && pet_ui_gift_active(); }

bool PetDisplay::GreetingDue() { return instance_ != nullptr && pet_ui_welcome_due(); }

void PetDisplay::GreetNewOwner() {
    if (!GreetingDue()) return;
    {
        DisplayLockGuard lock(instance_);
        instance_->TickFast();
        pet_ui_welcome();
    }
    ESP_LOGI(TAG, "Greeting the new owner");
    if (!VoiceAllowedNow()) return;
    // As for the menu actions: a short opener, the rest in get_status.
    SetJustHappened("Sono appena nato! Un nuovo padrone mi ha ricevuto in regalo, ha aperto il pacco e mi ha "
                    "collegato al Wi-Fi. Lo saluto, mi presento in una o due frasi e lo invito a parlarmi.");
    Application::GetInstance().TextInvoke("Ciao!");
}

void PetDisplay::SetClock(const struct timeval& tv) {
    {
        // The lock keeps the pet from seeing the new time before it knows why.
        DisplayLockGuard lock(instance_);
        time_t before = time(nullptr);
        settimeofday(&tv, nullptr);
        long long step = (long long)tv.tv_sec - before;
        ESP_LOGI(TAG, "Clock set, %+lld s", step);
        // Daylight saving, a trip, or a clock chip that was off. (The first
        // time after a start without a clock is already handled by the pet.)
        if (before > 1577836800 && (step > 120 || step < -120)) pet_ui_clock_jumped();
    }
    if (on_clock_set) on_clock_set();
}

void PetDisplay::ShowWifiSetup(const char* ssid, const char* url) {
    DisplayLockGuard lock(this);
    TickFast();
    pet_ui_wifi_setup(ssid, url);
}

void PetDisplay::SetStatus(const char* status) {
    DisplayLockGuard lock(this);
    bool speaking = status != nullptr && strcmp(status, Lang::Strings::SPEAKING) == 0;
    pet_ui_set_speaking(speaking);
    pet_ui_set_talking(speaking || (status != nullptr && strcmp(status, Lang::Strings::LISTENING) == 0));
    // "Standby" is the normal state: show the pet's name instead
    bool idle = status == nullptr || strcmp(status, Lang::Strings::STANDBY) == 0;
    TickFast();
    pet_ui_set_status(idle ? nullptr : Localize(status).c_str());
}

void PetDisplay::ShowNotification(const char* notification, int duration_ms) {
    if (notification == nullptr || *notification == '\0') return;
    // Waking from a doze reconnects Wi-Fi: not worth a speech bubble.
    if (hide_network_notices) {
        for (const char* prefix : {Lang::Strings::SCANNING_WIFI, Lang::Strings::CONNECT_TO, Lang::Strings::CONNECTED_TO}) {
            if (strncmp(notification, prefix, strlen(prefix)) == 0) return;
        }
    }
    DisplayLockGuard lock(this);
    TickFast();
    pet_ui_say(Localize(notification).c_str(), (uint32_t)duration_ms);
}

void PetDisplay::ShowNotification(const std::string& notification, int duration_ms) {
    ShowNotification(notification.c_str(), duration_ms);
}

bool PetDisplay::SetEmotion(const char* emotion) {
    // What the AI feels about what it says. Icon names ("gear", "download"...)
    // and "neutral" leave the pet its own mood.
    DisplayLockGuard lock(this);
    TickFast();
    pet_ui_set_emotion(emotion);
    return true;
}

void PetDisplay::SetChatMessage(const char* role, const char* content) {
    DeviceState state = Application::GetInstance().GetDeviceState();
    bool empty = content == nullptr || *content == '\0';
    // Before taking the LVGL lock: it asks the Wi-Fi manager.
    if (!empty && strcmp(role, "system") == 0 && state == kDeviceStateWifiConfiguring && wifi_setup &&
        wifi_setup(content)) {
        return;
    }
    DisplayLockGuard lock(this);
    TickFast();
    if (strcmp(role, "system") == 0) {
        if (empty) {
            pet_ui_notice(nullptr);
        } else if (ShowsNotice(state)) {
            pet_ui_notice(Localize(content).c_str());  // Wi-Fi setup steps, activation code...
        } else if (state != kDeviceStateStarting) {
            pet_ui_say(Localize(content).c_str(), 4000);  // the boot banner (user agent) is skipped
        }
        return;
    }
    if (empty) return;
    // Keep bubbles short enough for the 200x200 screen.
    std::string text(content);
    // The server reports the AI's tool calls as assistant text ("% self.pet.
    // get_status..."): not something the pet says, so keep them off screen.
    if (strcmp(role, "assistant") == 0 && IsToolNotice(text)) return;
    // XiaoZhi's startup wake word hint comes as an "assistant" message. Only
    // whole-message templates are translated, never the AI's own words.
    std::string translated;
    if (strcmp(role, "assistant") == 0 && LocalizeTemplate(text, translated)) text = translated;
    // The role text spells the name the way it is said ("CaccaGòcci"), so the
    // voice says it right; on screen it is CaccaGotchi.
    if (strcmp(role, "assistant") == 0) {
        static const char* const kSpoken[] = {"CaccaGòcci", "Caccagòcci", "CaccaGocci", "Caccagocci"};
        for (const char* spoken : kSpoken) {
            for (size_t at = text.find(spoken); at != std::string::npos; at = text.find(spoken, at)) {
                text.replace(at, strlen(spoken), "CaccaGotchi");
            }
        }
    }
    if (text.size() > 90) {
        size_t cut = 87;
        while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) cut--;  // UTF-8
        text = text.substr(0, cut) + "...";
    }
    pet_ui_say(text.c_str(), strcmp(role, "assistant") == 0 ? 6000 : 3000);
}

void PetDisplay::ClearChatMessages() {
    DisplayLockGuard lock(this);
    pet_ui_notice(nullptr);
}

void PetDisplay::RegisterMcpTools(PetDisplay* display) {
    auto& mcp = McpServer::GetInstance();
    for (int a = 0; a < PET_ACT_COUNT; a++) {
        const pet_action_info_t* info = pet_action_info((pet_action_t)a);
        std::string name = std::string("self.pet.") + info->name;
        std::vector<Property> list;
        if (info->arg_name) {
            list.push_back(Property(info->arg_name, kPropertyTypeInteger, info->arg_min, info->arg_max));
        }
        if (info->arg2_name) {
            // optional: defaults to 0 ("not given")
            list.push_back(Property(info->arg2_name, kPropertyTypeInteger, 0, info->arg2_min,
                                    info->arg2_max));
        }
        PropertyList props(list);
        const char* arg_name = info->arg_name;
        const char* arg2_name = info->arg2_name;
        mcp.AddTool(name, info->description, props,
                    [display, a, arg_name, arg2_name](const PropertyList& properties) -> ReturnValue {
                        int arg = arg_name ? properties[arg_name].value<int>() : 0;
                        int arg2 = arg2_name ? properties[arg2_name].value<int>() : 0;
                        pet_result_t r = display->Do((pet_action_t)a, arg, arg2);
                        std::string out = std::string("{\"ok\":") +
                                          (r.status == PET_OK ? "true" : "false") +
                                          ",\"pet_says\":\"" + (r.msg ? r.msg : "") + "\"";
                        if (r.bristol) out += ",\"bristol\":" + std::to_string(r.bristol);
                        out += "}";
                        return out;
                    });
    }
#if CONFIG_CACCAGOTCHI_LOCAL_SERVER
    if (Ota::ServerChoice() == 1) {  // only the local server has these voices
        static const char* const names[PET_VOICE_COUNT] = PET_VOICE_NAMES;
        std::string desc = "Change my voice (the CaccaGotchi's), when my owner asks. voice:";
        for (int i = 0; i < PET_VOICE_COUNT; i++) desc += std::string(" ") + std::to_string(i) + " = " + names[i] + (i + 1 < PET_VOICE_COUNT ? "," : ".");
        mcp.AddTool("self.voice.set", desc, PropertyList({Property("voice", kPropertyTypeInteger, 0, PET_VOICE_COUNT - 1)}),
                    [](const PropertyList& properties) -> ReturnValue {
                        int v = properties["voice"].value<int>();
                        SetVoiceSetting(v);
                        static const char* const names[PET_VOICE_COUNT] = PET_VOICE_NAMES;
                        return std::string("{\"ok\":true,\"voice\":") + std::to_string(v) + ",\"name\":\"" + names[v] + "\"}";
                    });
    }
#endif
    mcp.AddTool("self.pet.get_status",
                "Get my status (I am the CaccaGotchi): mood, hunger, thirst, health, whether I "
                "need the potty, and my last poop's Bristol type. Check it before saying how I feel, "
                "and right after waking up: just_happened, when present, is what my owner just did "
                "to me from the menu, so react to it.",
                PropertyList(), [display](const PropertyList&) -> ReturnValue {
                    return display->StatusJson();
                });
    mcp.AddTool("self.pet.get_diary",
                "Read my owner's poop diary (THEIR poops, not mine): how many in the last days, average "
                "Bristol type and weight, and the latest entries with date and time. Use it when my owner "
                "asks how their poops are going, this week or this month. Not medical advice.",
                PropertyList({Property("days", kPropertyTypeInteger, 7, 1, 180)}),
                [display](const PropertyList& properties) -> ReturnValue {
                    DisplayLockGuard lock(display);
                    std::string json(1536, '\0');  // too large for the task's stack
                    int n = pet_diary_json(PlatformNow(), PlatformUtcOffset(), properties["days"].value<int>(),
                                           json.data(), json.size());
                    json.resize(n > 0 ? std::min<size_t>(n, json.size() - 1) : 0);
                    return json;
                });
    mcp.AddTool("self.pet.holiday",
                "Send me on holiday to grandma's (on=true) when my owner leaves or cannot look after me: time "
                "stops for me, no hunger and no poops. on=false brings me home. Only when my owner asks.",
                PropertyList({Property("on", kPropertyTypeBoolean)}),
                [display](const PropertyList& properties) -> ReturnValue {
                    DisplayLockGuard lock(display);
                    display->TickFast();
                    pet_ui_set_holiday(properties["on"].value<bool>());
                    return std::string(pet_ui_pet()->holiday ? "{\"on_holiday\":true}" : "{\"on_holiday\":false}");
                });
    mcp.AddTool("self.gift.set_message",
                "Write the card for when my owner gives me away as a gift (\"write the card...\"). It is shown "
                "when the parcel is opened. message: at most 100 characters; from: who it is from, at most 20. "
                "This does not wrap me: the owner does that on the options page.",
                PropertyList({Property("message", kPropertyTypeString),
                              Property("from", kPropertyTypeString, std::string())}),
                [display](const PropertyList& properties) -> ReturnValue {
                    DisplayLockGuard lock(display);
                    pet_ui_gift_set(properties["message"].value<std::string>().c_str(),
                                    properties["from"].value<std::string>().c_str());
                    return std::string("{\"ok\":true,\"next\":\"options page, wrap as a gift\"}");
                });
}

#endif  // CONFIG_CACCAGOTCHI_PET
