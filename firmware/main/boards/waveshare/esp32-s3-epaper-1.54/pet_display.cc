// CaccaGotchi: see pet_display.h.
#include "sdkconfig.h"
#if CONFIG_CACCAGOTCHI_PET
#include "pet_display.h"

#include <esp_log.h>
#include <esp_random.h>
#include <nvs.h>
#include <sys/time.h>

#include <cstring>
#include <ctime>

#include "application.h"
#include "assets/lang_config.h"
#include "mcp_server.h"

#define TAG "PetDisplay"
#define NVS_NAMESPACE "caccagotchi"
#define NVS_KEY "pet"

namespace {

// XiaoZhi sets the system clock to local time from its server, so the
// UTC offset seen by the pet is 0.
int64_t PlatformNow() { return (int64_t)time(nullptr); }
int PlatformUtcOffset() { return 0; }
uint32_t PlatformRandom() { return esp_random(); }
void PlatformTalk() { Application::GetInstance().ToggleChatState(); }  // only sets an event bit

size_t PlatformLoad(void* buf, size_t len) {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return 0;
    size_t n = len;
    esp_err_t err = nvs_get_blob(h, NVS_KEY, buf, &n);
    nvs_close(h);
    return err == ESP_OK ? n : 0;
}

void PlatformSave(const void* buf, size_t len) {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_blob(h, NVS_KEY, buf, len) == ESP_OK) nvs_commit(h);
    nvs_close(h);
}

bool ShowsNotice(DeviceState s) {
    return s == kDeviceStateWifiConfiguring || s == kDeviceStateActivating ||
           s == kDeviceStateUpgrading || s == kDeviceStateFatalError;
}

}  // namespace

void PetDisplay::SetupUI() {
    // Deliberately not LcdDisplay::SetupUI(): the pet owns the whole screen.
    Display::SetupUI();
    DisplayLockGuard lock(this);
    static const pet_platform_t platform = {
        .now = PlatformNow,
        .utc_offset_min = PlatformUtcOffset,
        .load = PlatformLoad,
        .save = PlatformSave,
        .beep = nullptr,
        .random = PlatformRandom,
        // e-paper: a partial refresh every 2 s keeps the pet alive without
        // constant flicker
        .idle_frame_ms = 2000,
#if CONFIG_CACCAGOTCHI_BOOT_HOLD_TALKS
        .talk = PlatformTalk,
#else
        .talk = nullptr,
#endif
    };
    lv_obj_t* screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_white(), 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    pet_ui_create(screen, &platform);
    tick_timer_ = lv_timer_create(TickCb, 100, this);
}

void PetDisplay::TickCb(lv_timer_t* timer) {
    (void)timer;
    // runs in the LVGL task, which already holds the LVGL lock
    pet_ui_tick(lv_tick_get());
}

void PetDisplay::Button(pet_button_t button, pet_press_t press) {
    DisplayLockGuard lock(this);
    pet_ui_button(button, press);
}

pet_result_t PetDisplay::Do(pet_action_t action, int arg, int arg2) {
    DisplayLockGuard lock(this);
    return pet_ui_do(action, arg, arg2);
}

std::string PetDisplay::StatusJson() {
    DisplayLockGuard lock(this);
    char buf[512];
    pet_status_json(pet_ui_pet(), PlatformNow(), buf, sizeof buf);
    return buf;
}

void PetDisplay::SetStatus(const char* status) {
    DisplayLockGuard lock(this);
    // "Standby" is the normal state: show the pet's name instead
    bool idle = status == nullptr || strcmp(status, Lang::Strings::STANDBY) == 0;
    pet_ui_set_status(idle ? nullptr : status);
}

void PetDisplay::ShowNotification(const char* notification, int duration_ms) {
    if (notification == nullptr || *notification == '\0') return;
    DisplayLockGuard lock(this);
    pet_ui_say(notification, (uint32_t)duration_ms);
}

void PetDisplay::ShowNotification(const std::string& notification, int duration_ms) {
    ShowNotification(notification.c_str(), duration_ms);
}

bool PetDisplay::SetEmotion(const char* emotion) {
    // The pet shows its own mood; XiaoZhi's emotions are not used yet.
    return true;
}

void PetDisplay::SetChatMessage(const char* role, const char* content) {
    DeviceState state = Application::GetInstance().GetDeviceState();
    bool empty = content == nullptr || *content == '\0';
    DisplayLockGuard lock(this);
    if (strcmp(role, "system") == 0) {
        if (empty) {
            pet_ui_notice(nullptr);
        } else if (ShowsNotice(state)) {
            pet_ui_notice(content);  // Wi-Fi setup steps, activation code...
        } else if (state != kDeviceStateStarting) {
            pet_ui_say(content, 4000);  // the boot banner (user agent) is skipped
        }
        return;
    }
    if (empty) return;
    // Keep bubbles short enough for the 200x200 screen.
    std::string text(content);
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
    mcp.AddTool("self.pet.get_status",
                "Get the CaccaGotchi pet's status: mood, hunger, thirst, health, whether it "
                "needs the potty, and its last poop's Bristol type.",
                PropertyList(), [display](const PropertyList&) -> ReturnValue {
                    return display->StatusJson();
                });
}

#endif  // CONFIG_CACCAGOTCHI_PET
