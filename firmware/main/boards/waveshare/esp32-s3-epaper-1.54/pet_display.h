// CaccaGotchi: the pet screen on the Waveshare ESP32-S3-ePaper-1.54.
//
// Keeps the board's e-paper driver (CustomLcdDisplay) but replaces XiaoZhi's
// chat screen with the pet UI from /pet (shared with the web simulator).
// XiaoZhi's status, chat and notification calls are shown the pet's way:
// speech bubbles, a status line in the top bar, and a full-screen notice for
// Wi-Fi setup, activation and updates.
#ifndef CACCAGOTCHI_PET_DISPLAY_H
#define CACCAGOTCHI_PET_DISPLAY_H

#include "custom_lcd_display.h"
#include "pet_ui.h"

#include <atomic>
#include <sys/time.h>

class PetDisplay : public CustomLcdDisplay {
public:
    using CustomLcdDisplay::CustomLcdDisplay;

    void SetupUI() override;
    void SetStatus(const char* status) override;
    void ShowNotification(const char* notification, int duration_ms = 3000) override;
    void ShowNotification(const std::string& notification, int duration_ms = 3000) override;
    bool SetEmotion(const char* emotion) override;
    void SetChatMessage(const char* role, const char* content) override;
    void RemoveChatMessage(const char* role, const char* content) override {}
    void ClearChatMessages() override;
    void UpdateStatusBar(bool update_all = false) override {}
    void SetPreviewImage(std::unique_ptr<LvglImage> image) override {}
    void SetTheme(Theme* theme) override {}
    void SetHideSubtitle(bool hide) override {}
    bool IsMonochrome() const override { return true; }
    bool AlertsMuted() const override { return GiftActive(); }
    // e-paper driver: a full refresh when the kind of screen changes.
    int ScreenKind() override;

    // Button presses from the board, called from the button task.
    void Button(pet_button_t button, pet_press_t press);
    // Runs a pet action as a voice/MCP tool would; returns the pet's answer.
    pet_result_t Do(pet_action_t action, int arg, int arg2 = 0);
    std::string StatusJson();
    // Leaves the "switched off" (or "battery empty") picture and saves the pet;
    // the board cuts the power once the panel has drawn it.
    void PowerOff(bool battery);
    // Wrapped as a gift and not opened yet: the parcel covers everything.
    static bool GiftActive();
    static bool GiftWaiting();  // nobody has started opening it
    // The gift was opened and the new owner not greeted yet: once online and
    // idle, the board calls GreetNewOwner (main task). It shows how to talk to
    // the pet, which also says hello out loud when it is allowed to talk now.
    static bool GreetingDue();
    static void GreetNewOwner();
    // Sets the system clock (Ota::set_clock): tells the pet when it jumps, so
    // that a correction does not count as time it lived.
    static void SetClock(const struct timeval& tv);
    // After SetClock: the board writes the new time to its clock chip.
    static void (*on_clock_set)();

    static void RegisterMcpTools(PetDisplay* display);
    // Wake word setting from the Stats screen (pet_wake_mode_t); the board
    // sets the callback to apply a change right away.
    static int WakeMode();
    // Auto listening (auto, or auto and off at night): dozes after
    // DozeMinutes() idle (listening page setting, 3/5/10/15 min).
    static bool AutoListening();
    static int DozeMinutes();
    // Called when the listening mode or the doze time changes.
    static void (*on_wake_mode_changed)();
    // True when the wake word setting allows listening now (always on, or
    // off at night and it is day). Menu actions get a voice reaction then too.
    static bool VoiceAllowedNow();
    // Battery page on the Stats screen; set by the board.
    static int (*get_power)(pet_power_t* out);
    // Top bar battery icon: pet_batt_state_t, *percent 0-100 (set by the board).
    static int (*get_battery)(int* percent);
    // "Reset Wi-Fi" on the Stats screen's options page: forget the saved
    // networks and restart into the setup hotspot. Set by the board; nullptr
    // hides the option.
    static void (*reset_wifi)();
    // "Updates: check now" on the settings page: the board checks right away
    // (also at night, also just after a button) and reports with
    // ReportUpdateStatus(pet_update_status_t); a new version installs and
    // restarts. nullptr: the check reports a failure.
    static void (*check_update)();
    // The owner wrapped the device as a gift: the board forgets the Wi-Fi and
    // switches off with the parcel on screen.
    static void (*gift_wrapped)();
    static void ReportUpdateStatus(int status);  // any task
    // The setup hotspot is open: the board shows it as a QR code with
    // ShowWifiSetup and returns true. `notice` is XiaoZhi's text about it; false
    // (or nullptr hook) shows a text as it is.
    static bool (*wifi_setup)(const char* notice);
    void ShowWifiSetup(const char* ssid, const char* url);
    // Should be online but has had no Wi-Fi for a while (set by the board; UI
    // task with the LVGL lock held: must not wait for the Wi-Fi manager).
    static int (*get_offline)();
    // Phones on the setup hotspot, -1 while it is off. Set by the board.
    static std::atomic<int> setup_phones;
    // Auto listening (PET_WAKE_AUTO / AUTO_NIGHT_OFF), driven by the board's power policy:
    // a button press counts as activity; voice_ready is false while the
    // device dozes or Wi-Fi is coming back (no wake word, no spoken
    // reactions); hide_network_notices drops the reconnection bubbles.
    static void (*on_user_activity)();
    static std::atomic<bool> voice_ready;
    // Night exception for "auto, off at night": the owner has just switched the
    // device on or opened the gift, so it listens until left alone for the doze
    // time. Driven by the board; the pet's own beeps stay silent at night.
    static std::atomic<bool> listen_tonight;
    static std::atomic<bool> hide_network_notices;
    // The board's power policy: the device dozes (Wi-Fi and wake word off).
    // The pet stops its idle animation, hides the clock and redraws only
    // when something it shows changes. Any task.
    static void SetDozing(bool dozing);

private:
    static PetDisplay* instance_;
    lv_timer_t* tick_timer_ = nullptr;
    void TickFast();
    static void TickCb(lv_timer_t* timer);
};

#endif
