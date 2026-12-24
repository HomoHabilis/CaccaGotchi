#include <stdio.h>
#include <driver/i2c_master.h>
#include <driver/spi_common.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_log.h>
#include "application.h"
#include "button.h"
#include "codecs/es8311_audio_codec.h"
#include "config.h"
#include "wifi_board.h"
#include <ssid_manager.h>
#include <wifi_manager.h>
#include "board_power_bsp.h"
#include "custom_lcd_display.h"
#include "lvgl.h"
#if CONFIG_CACCAGOTCHI_PET
#include "pet_display.h"
#include "rtc_pcf85063.h"
#include <driver/rtc_io.h>
#include <esp_event.h>
#include <esp_netif.h>
#include <esp_sleep.h>
#include <esp_wifi.h>
#include <esp_system.h>
#if CONFIG_CACCAGOTCHI_DEV_CONSOLE
#include "dev/caccagotchi_dev.h"
#endif
#endif
#include "mcp_server.h"
#include "led/led.h"
#include <esp_pm.h>
#include <driver/usb_serial_jtag.h>
#include <esp_timer.h>
#include <ctime>
#include <algorithm>
#include <atomic>
#include <mutex>

#define TAG "waveshare_epaper_1_54"
#define CACCAGOTCHI_PERIODIC_UPDATES \
    (CONFIG_CACCAGOTCHI_PET && CONFIG_CACCAGOTCHI_OWN_UPDATES && CONFIG_CACCAGOTCHI_UPDATE_CHECK_HOURS > 0)


// Battery voltage in mV (ADC1 channel 3 behind a 1:2 divider).
static uint16_t BatterygetVoltage(void) {
    static bool initialized = false;
    static adc_oneshot_unit_handle_t adc_handle;
    static adc_cali_handle_t cali_handle = NULL;
    if (!initialized) {
        adc_oneshot_unit_init_cfg_t init_config = {
            .unit_id = ADC_UNIT_1,
        };
        adc_oneshot_new_unit(&init_config, &adc_handle);

        adc_oneshot_chan_cfg_t ch_config = {
            .atten = ADC_ATTEN_DB_12,
            .bitwidth = ADC_BITWIDTH_12,
        };
        adc_oneshot_config_channel(adc_handle, ADC_CHANNEL_3, &ch_config);

        adc_cali_curve_fitting_config_t cali_config = {
            .unit_id = ADC_UNIT_1,
            .atten = ADC_ATTEN_DB_12,
            .bitwidth = ADC_BITWIDTH_12,
        };
        if (adc_cali_create_scheme_curve_fitting(&cali_config, &cali_handle) == ESP_OK) {
            initialized = true;
        }
    }

    if (initialized) {
        int raw_value = 0;
        int raw_voltage = 0;
        adc_oneshot_read(adc_handle, ADC_CHANNEL_3, &raw_value);
        adc_cali_raw_to_voltage(cali_handle, raw_value, &raw_voltage);
        return (uint16_t)(raw_voltage * 2);
    }
    return 0;
}

// CaccaGotchi: the ADC is read from the button, timer and battery test tasks.
// The battery test averages 64 reads (ADC noise ~±10 mV with 10).
static int BatteryAverageMv(int reads = 10) {
    static std::mutex adc_mutex;
    std::lock_guard<std::mutex> lock(adc_mutex);
    int voltage = 0;
    for (int i = 0; i < reads; i++) voltage += BatterygetVoltage();
    return voltage / reads;
}

// CaccaGotchi: % of the charge left, from this board's 250 mAh cell as measured
// (tools/battery, run 2026-12-09: wake word always on, ~55 mA, full to 3.5 V in
// 4h04; the time elapsed at each voltage, at a near-constant load). 0% is 3.5 V,
// where the battery test stops: below, a few minutes are left at most. The
// generic curve used before put 3.70 V at 48%, this cell has ~18% left there.
// Dozing loads the cell less, so it reads a little higher (a few % optimistic).
static constexpr int kBatteryMah = 250;
static const int16_t kCellCurve[][2] = {
    {4050, 100}, {4025, 99}, {4000, 97}, {3975, 93}, {3950, 90}, {3925, 77}, {3900, 72},
    {3875, 67},  {3850, 63}, {3825, 55}, {3800, 44}, {3775, 34}, {3750, 26}, {3725, 21},
    {3700, 18},  {3675, 14}, {3650, 11}, {3625, 9},  {3600, 7},  {3575, 5},  {3550, 3},
    {3525, 1},   {3500, 0},
};

static int BatteryPercentFromMv(int voltage) {
    constexpr int n = sizeof(kCellCurve) / sizeof(kCellCurve[0]);
    if (voltage >= kCellCurve[0][0]) return 100;
    for (int i = 1; i < n; i++) {
        if (voltage >= kCellCurve[i][0]) {
            int v0 = kCellCurve[i][0], v1 = kCellCurve[i - 1][0];
            int p0 = kCellCurve[i][1], p1 = kCellCurve[i - 1][1];
            return p0 + (p1 - p0) * (voltage - v0) / (v1 - v0);
        }
    }
    return 0;
}

// CaccaGotchi (battery): the device's power policy. The LED interface is used
// because the application tells it about every state change.
// - CPU: may slow down to CONFIG_CACCAGOTCHI_IDLE_CPU_MHZ while idle, full speed
//   in every other state (starting, connecting, talking, updating...).
// - Wake word: follows the listening setting (auto / auto, off at night /
//   always on / off; a saved "off at night" loads as auto, off at night). While it
//   is off and the device is idle, the chip may light-sleep between Wi-Fi
//   beacons; buttons and hold BOOT to talk still work.
// - Auto (the default) and auto off at night: after the doze time (listening
//   page: 3/5/10/15 min, default CONFIG_CACCAGOTCHI_AUTO_DOZE_MIN) with no
//   button press and no conversation, the device dozes: wake word off and Wi-Fi off
//   (the radio is most of what is left in light sleep). A button press starts
//   Wi-Fi again; the wake word comes back once it is connected (or after
//   kResumeWaitUs anyway, while Wi-Fi keeps trying), so the pet never tries
//   to talk without a network. The setup hotspot is never opened from here.
// - On USB power (computer, phone, charger, power bank) the device never
//   dozes: with "auto" or "always on" the wake word stays on; "auto, off at night" still
//   turns it off at night and "off" stays off.
// - Updates: besides the check at power on, the firmware manifest is checked
//   again every CONFIG_CACCAGOTCHI_UPDATE_CHECK_HOURS (by day, while idle).
class PowerPolicy : public Led {
  public:
    PowerPolicy() {
#if CONFIG_PM_ENABLE
        if (esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "caccagotchi_busy", &lock_) == ESP_OK) {
            esp_pm_lock_acquire(lock_);
            held_ = true;
        }
#endif
        last_us_ = esp_timer_get_time();
        SampleBattery();
#if CONFIG_CACCAGOTCHI_PET
        PetDisplay::on_wake_mode_changed = [] { ScheduleApply(); };
        PetDisplay::on_user_activity = [] {
            last_activity_us_ = esp_timer_get_time();
            if (PetDisplay::GiftActive()) PetDisplay::listen_tonight = true;  // being opened
            if (wifi_off_ || resuming_) ScheduleApply();
        };
        {
            // Switched on by hand: from off, or with PWR from the sleep that is
            // "off" on USB power (SwitchOff). Not after an update or a crash.
            esp_reset_reason_t reason = esp_reset_reason();
            ESP_LOGI(TAG, "Started: reset reason %d, wake-up causes 0x%lx", (int)reason,
                     (unsigned long)esp_sleep_get_wakeup_causes());
            PetDisplay::listen_tonight = reason == ESP_RST_POWERON || reason == ESP_RST_DEEPSLEEP;
        }
        esp_timer_create_args_t poll = {};
        poll.callback = [](void*) { ScheduleApply(); };
        poll.name = "doze_resume";
        esp_timer_create(&poll, &resume_poll_);
#if CACCAGOTCHI_PERIODIC_UPDATES
        poll.name = "update_wifi";
        esp_timer_create(&poll, &update_poll_);
#endif
#if CONFIG_CACCAGOTCHI_DEV_CONSOLE
        caccagotchi_dev::on_wake_override_changed = [] { ScheduleApply(); };
        caccagotchi_dev::on_usb_power_override_changed = [] { ApplyExternalPower(); };
#if CACCAGOTCHI_PERIODIC_UPDATES
        caccagotchi_dev::on_update_now = [] { UpdateNow(); };
#endif
#if CONFIG_CACCAGOTCHI_DEV_BATTERY_TEST
        caccagotchi_dev::battery_hooks.battery_mv = [] { return BatteryAverageMv(64); };
        caccagotchi_dev::battery_hooks.mode_us = [](int64_t out[3]) {
            Account();
            std::lock_guard<std::mutex> lock(stats_mutex_);
            // the recorder keeps three: busy / listening / resting (dozing counts as resting)
            out[0] = mode_us_[kBusy];
            out[1] = mode_us_[kListen];
            out[2] = mode_us_[kRest] + mode_us_[kDoze];
        };
        caccagotchi_dev::battery_hooks.wifi_connected = [] { return WifiManager::GetInstance().IsConnected(); };
        caccagotchi_dev::battery_hooks.doze_minutes = [] { return PetDisplay::DozeMinutes(); };
        caccagotchi_dev::battery_hooks.charge_state = [] {
            int pct;
            return GetBatteryIcon(&pct);
        };
#endif
#endif
#if CACCAGOTCHI_PERIODIC_UPDATES
        // UI task: hand over to the main task, where the update state lives
        PetDisplay::check_update = [] { Application::GetInstance().Schedule([] { UpdateFromMenu(); }); };
#endif
        PetDisplay::get_power = [](pet_power_t* out) { return GetPower(out); };
        PetDisplay::get_battery = [](int* percent) { return GetBatteryIcon(percent); };
        PetDisplay::get_offline = [] { return Offline() ? 1 : 0; };
        esp_timer_create_args_t args = {};
        args.callback = [](void*) {
            Account();
            SampleBattery();
            CheckBatteryEmpty();
            CheckGiftLeftAlone();
            ScheduleApply();
            UsbProbe();
        };
        args.name = "wake_word_policy";
        esp_timer_handle_t timer;
        if (esp_timer_create(&args, &timer) == ESP_OK) esp_timer_start_periodic(timer, 60 * 1000000LL);
#endif
        started_ = true;
    }

    void OnStateChanged() override {
        Account();
#if CONFIG_CACCAGOTCHI_PET
        last_activity_us_ = esp_timer_get_time();  // a conversation counts as activity
#endif
        bool busy = Application::GetInstance().GetDeviceState() != kDeviceStateIdle;
#if CONFIG_PM_ENABLE
        if (lock_ && busy && !held_) {
            esp_pm_lock_acquire(lock_);
        } else if (lock_ && !busy && held_) {
            esp_pm_lock_release(lock_);
        }
        held_ = busy;
#endif
        // Runs after the application's own idle handling, which turns the
        // wake word back on.
        if (!busy) ScheduleApply();
    }

#if CONFIG_CACCAGOTCHI_PET
    // Wi-Fi events (event task).
    static void SetOnline(bool online) {
        if (online_.exchange(online) != online) online_changed_ms_ = NowMs();
    }
#endif

  private:
#if CONFIG_CACCAGOTCHI_PET
    // "No Wi-Fi" in the top bar: the router is off or out of reach. Not while
    // dozing (Wi-Fi is off on purpose), nor for a short reconnection. From the
    // events, not from WifiManager: the UI task must not wait for its mutex.
    static constexpr uint32_t kOfflineAfterMs = 30000;
    static uint32_t NowMs() { return (uint32_t)(esp_timer_get_time() / 1000); }
    static inline std::atomic<bool> online_{false};
    static inline std::atomic<uint32_t> online_changed_ms_{0};
    static bool Offline() {
        if (wifi_off_ || resuming_) return false;
        return !online_ && NowMs() - online_changed_ms_ >= kOfflineAfterMs;
    }
#endif
#if CONFIG_PM_ENABLE
    esp_pm_lock_handle_t lock_ = nullptr;
    bool held_ = false;
#endif

    // ---- power stats for the battery page (Stats screen) ----
    // kRest: wake word off, Wi-Fi on; kDoze: Wi-Fi stopped too (auto listening).
    enum { kBusy, kListen, kRest, kDoze, kModes };
    static inline std::mutex stats_mutex_;
    static inline int64_t mode_us_[kModes] = {};
    static inline int64_t last_us_ = 0;
    static constexpr int kSamples = 60;  // one a minute: the last hour
    static inline int16_t mv_[kSamples] = {};
    static inline int n_samples_ = 0, next_sample_ = 0;

    // Adds the time since the last call to the mode the device was in during
    // that time, then notes the mode it is in now. (It is called right after
    // a change: counting the elapsed time to the new mode, as before, gave a
    // conversation the idle time that preceded it.)
    static inline int last_mode_ = kBusy;  // starting
    static void Account() {
        auto& app = Application::GetInstance();
        int mode = app.GetDeviceState() != kDeviceStateIdle      ? kBusy
                   : app.GetAudioService().IsWakeWordRunning() ? kListen
                   : wifi_off_                                   ? kDoze
                                                                 : kRest;
        std::lock_guard<std::mutex> lock(stats_mutex_);
        int64_t now = esp_timer_get_time();
        mode_us_[last_mode_] += now - last_us_;
        last_us_ = now;
        last_mode_ = mode;
    }

    static void SampleBattery() {
        int mv = BatteryAverageMv();
        {
            std::lock_guard<std::mutex> lock(stats_mutex_);
            mv_[next_sample_] = (int16_t)mv;
            next_sample_ = (next_sample_ + 1) % kSamples;
            if (n_samples_ < kSamples) n_samples_++;
        }
        UpdateExternalPower(mv);
    }

    // ---- USB power ----
    // The board has no pin that tells whether USB power is present, so:
    // - a computer or a phone is a USB host: IDF sees its frames (needs the
    //   chip awake: UsbProbe below, then CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION);
    // - no cell reading (below 3 V): the board can only be running from USB;
    // - a charger or power bank sends no frames, so the battery voltage tells:
    //   it jumps up when charging starts and down when it stops (two samples
    //   in a row, 1 min apart, at least kJumpMv from the previous average),
    //   keeps rising while charging (also seen after 30 min when the board
    //   starts already plugged in), and sits at the charger's 4.2 V once full.
    //   Below kFullMv and no longer rising, it is on battery. A full cell just
    //   unplugged reads above kFullMv for a while, so the wake word may stay
    //   on up to ~30-60 min longer than needed.
    static constexpr int kJumpMv = 25;            // ADC average noise is ~±10 mV
    static constexpr int kFullMv = 4170;          // charger holding the cell full
    // Slopes over the last kSlopeSamples minutes. ADC noise makes a single
    // estimate uncertain by ~0.2 mV/min; charging at 200 mA raises a cell by
    // ~1 mV/min. Wrongly counting as USB drains the battery (wake word on),
    // wrongly counting as battery only dozes: the rules lean towards battery.
    static constexpr int kSlopeSamples = 30;
    static constexpr double kRiseMvPerMin = 0.6;          // starts counting as charging
    static constexpr double kStillRisingMvPerMin = 0.1;   // below that (and not full): not
    static inline std::atomic<bool> external_power_{false};
    static inline bool charger_ = false;          // charger / power bank (voltage based)
    static inline int jump_ = 0;                  // +1 / -1: first sample of a jump seen
    static inline std::atomic<int> last_mv_{0};
    static inline bool started_ = false;          // constructor done: Apply may run

    static bool UsbHostConnected() { return usb_serial_jtag_is_connected(); }

    // Least-squares slope of the last n samples, in mV per minute.
    static double SlopeMvPerMin(int n) {
        double sx = 0, sy = 0, sxx = 0, sxy = 0;
        for (int i = 0; i < n; i++) {
            double y = mv_[(next_sample_ - n + i + kSamples) % kSamples];
            sx += i; sy += y; sxx += (double)i * i; sxy += i * y;
        }
        return (n * sxy - sx * sy) / (n * sxx - sx * sx);
    }

    // Timer task, after each sample.
    static void UpdateExternalPower(int mv) {
        if (mv >= 3000) {
            std::lock_guard<std::mutex> lock(stats_mutex_);
            // this sample against the 3 before it
            int base = 0, nb = 0;
            for (int i = 2; i <= 4 && i <= n_samples_; i++, nb++)
                base += mv_[(next_sample_ - i + kSamples) % kSamples];
            int step = nb == 3 ? mv - base / 3 : 0;
            int dir = step >= kJumpMv ? 1 : step <= -kJumpMv ? -1 : 0;
            if (dir != 0 && dir == jump_) {
                charger_ = dir > 0;  // second sample in a row past the same jump
                rising_ = charger_;
                jump_ = 0;
            } else {
                jump_ = dir;
            }
            if (n_samples_ >= kSlopeSamples) {
                double slope = SlopeMvPerMin(kSlopeSamples);
                if (slope >= kRiseMvPerMin) charger_ = rising_ = true;  // charging
                else if (slope < kStillRisingMvPerMin) {
                    rising_ = false;
                    if (mv < kFullMv) charger_ = false;  // not charging
                }
            }
            if (mv >= kFullMv) charger_ = true;  // held full by the charger
            if (!charger_) rising_ = false;
        }
        last_mv_ = mv;
        ApplyExternalPower();
        HoldAwakeWhileCharging();
    }

    // While a charger is filling the cell, the chip stays out of light sleep:
    // it is on USB power, so being awake costs no battery, and a computer
    // plugged in sees the board at once (in light sleep its USB port is off:
    // only UsbProbe's short wake-ups once a minute let a computer find it).
    // Only on the rising voltage (a jump up, or still climbing), not on the
    // full-cell reading: a full cell just unplugged reads full for a while,
    // and staying awake then would cost battery.
    static inline bool rising_ = false;  // charging seen in the voltage (jump up or climbing)
    static void HoldAwakeWhileCharging() {
        static esp_pm_lock_handle_t lock = nullptr;
        static bool held = false;
        if (!lock && esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "charging", &lock) != ESP_OK) return;
        bool want = rising_;
        if (want == held) return;
        held = want;
        if (want) esp_pm_lock_acquire(lock);
        else esp_pm_lock_release(lock);
        ESP_LOGI(TAG, "charging: light sleep %s", want ? "off" : "allowed");
    }

    // Timer task, after each sample. Below 3.5 V only minutes are left: stop
    // while there is enough to save the pet and draw the "battery empty"
    // picture, instead of freezing on the last screen. Three samples in a row,
    // so that a dip while the speaker plays does not count, and not climbing
    // (just plugged in: a charger is only recognised after a while).
    static constexpr int kEmptyMv = 3500;
    static constexpr int kEmptySamples = 3;
    static constexpr int64_t kGiftAloneUs = 3 * 60 * 1000000LL;
    static void CheckBatteryEmpty() {
#if !CONFIG_CACCAGOTCHI_DEV_BATTERY_TEST  // the battery test decides when to stop
        static int count = 0;
        static int first_mv = 0;
        int mv = last_mv_.load();
        if (mv < 3000 || mv >= kEmptyMv || external_power_.load() || (count > 0 && mv > first_mv + 10)) {
            count = 0;
            return;
        }
        if (count++ == 0) first_mv = mv;
        if (count < kEmptySamples || Application::GetInstance().GetDeviceState() == kDeviceStateUpgrading) return;
        count = 0;
        ESP_LOGW(TAG, "Battery empty (%d mV): switching off", mv);
        if (on_battery_empty) on_battery_empty();
#endif
    }

    // Plugging in a cable switches the board on by itself, also inside a
    // wrapped gift: with nobody opening it, back off until PWR is pressed.
    static void CheckGiftLeftAlone() {
#if CONFIG_CACCAGOTCHI_PET
        if (!PetDisplay::GiftWaiting() || esp_timer_get_time() - last_activity_us_.load() < kGiftAloneUs) return;
        ESP_LOGI(TAG, "Wrapped gift left alone: switching off");
        if (on_gift_left_alone) on_gift_left_alone();
#endif
    }

    static void ApplyExternalPower() {
        int mv = last_mv_.load();
        int override = -1;
#if CONFIG_CACCAGOTCHI_PET && CONFIG_CACCAGOTCHI_DEV_CONSOLE
        override = caccagotchi_dev::UsbPowerOverride();
#endif
        bool host = UsbHostConnected();
        bool ext = override >= 0 ? override == 1 : (host || mv < 3000 || charger_);
        if (ext != external_power_.exchange(ext)) {
            ESP_LOGI(TAG, "USB power: %s (computer/phone %d, no cell %d, charger %d, %d mV%s)",
                     ext ? "yes" : "no", host, mv < 3000, (int)charger_, mv,
                     override >= 0 ? ", dev override" : "");
            if (started_) ScheduleApply();
        }
    }

  public:
    // The battery is empty: the board shows it and switches off (timer task).
    static inline void (*on_battery_empty)() = nullptr;
    static inline void (*on_gift_left_alone)() = nullptr;

    // Battery is charging or the board runs from USB (GetBatteryLevel).
    static bool OnExternalPower() { return external_power_.load(); }

  private:

#if CONFIG_CACCAGOTCHI_PET
    // Top bar icon, read at every home screen frame: no ADC read here, only
    // the one-minute samples, so it changes at most once a minute.
    // - On battery the % only goes down (ADC noise and the voltage recovering
    //   after a sound must not make it climb and redraw the e-paper).
    // - On USB power: charging, then full. This board's charger stops at full
    //   charge rather than holding the cell at 4.2 V: the reading then falls
    //   ~80 mV from its charging peak and stays flat (the board runs from
    //   USB). Full: two samples in a row kChargeEndDropMv below the peak seen
    //   since plugging in (1-2 min after the cut-off), or (plugged in already full: no peak to see) flat for
    //   kFullFlatMin minutes, measured over 30 samples to rise above the ADC
    //   noise (a 10-sample slope is noisy enough to flip the state). Once full
    //   it stays full until unplugged, or until the voltage climbs again
    //   (the charger restarted). While charging the cell
    //   reads above its resting voltage, so kChargeOffsetMv comes off before
    //   the % curve, it stays at 99 at most and only goes up.
    // - No cell (below 3 V): no icon.
    static constexpr int kChargeOffsetMv = 60;
    static constexpr int kChargedMinMv = 4000;  // below: not rising, but not full either
    static constexpr int kChargeEndDropMv = 40;
    static constexpr int kFullFlatMin = 60;
    static int GetBatteryIcon(int* percent) {
        static int shown_state = PET_BATT_NONE, shown_pct = -1;
        static bool on_usb = false, full = false;
        static int peak_mv = 0, full_mv = 0;
        static int64_t usb_since_us = 0;
        std::lock_guard<std::mutex> lock(stats_mutex_);
        int n = n_samples_ < 3 ? n_samples_ : 3;
        if (n == 0) return PET_BATT_NONE;
        int mv = 0;
        for (int i = 1; i <= n; i++) mv += mv_[(next_sample_ - i + kSamples) % kSamples];
        mv /= n;
        int state, pct;
        if (mv < 3000) {
            state = PET_BATT_NONE;
            pct = 0;
        } else if (!external_power_.load()) {
            on_usb = false;
            state = PET_BATT_DISCHARGING;
            pct = BatteryPercentFromMv(mv);
        } else {
            int64_t now = esp_timer_get_time();
            if (!on_usb) {  // just plugged in
                on_usb = true;
                full = false;
                peak_mv = mv;
                usb_since_us = now;
            }
            // the peak from single samples: a short top-up (the charger on for a
            // minute or two) is flattened by the 3-sample mean
            peak_mv = std::max(peak_mv, (int)mv_[(next_sample_ - 1 + kSamples) % kSamples]);
            if (!full) {
                // The charger has stopped once the last two samples are both
                // kChargeEndDropMv below the peak: a sample is off by ~10 mV at
                // most, and while charging the cell only rises or holds. (The
                // cell then keeps settling down for a while.) So 1-2 min after
                // the cut-off, not after a trend over 10 samples.
                int last = mv_[(next_sample_ - 1 + kSamples) % kSamples];
                int before = n_samples_ >= 2 ? mv_[(next_sample_ - 2 + kSamples) % kSamples] : last;
                bool ended = peak_mv - last >= kChargeEndDropMv && peak_mv - before >= kChargeEndDropMv;
                bool long_flat = now - usb_since_us >= kFullFlatMin * 60 * 1000000LL && n_samples_ >= 30 &&
                                 SlopeMvPerMin(30) < 0.2;
                full = mv >= kChargedMinMv && (ended || long_flat);
                full_mv = mv;
            } else if (mv > full_mv + 30) {
                full = false;  // charging again
                peak_mv = mv;
            }
            state = full ? PET_BATT_FULL : PET_BATT_CHARGING;
            pct = state == PET_BATT_FULL ? 100 : std::min(99, BatteryPercentFromMv(mv - kChargeOffsetMv));
        }
        if (state != shown_state || shown_pct < 0) {
            shown_state = state;
            shown_pct = pct;
        } else if (state == PET_BATT_DISCHARGING) {
            shown_pct = std::min(shown_pct, pct);
        } else {
            shown_pct = std::max(shown_pct, pct);
        }
        *percent = shown_pct;
        return state;
    }

    static int GetPower(pet_power_t* out) {
        Account();
        int mv = BatteryAverageMv();
        // On USB power the reading is inflated by the charge: show the top
        // bar's charging estimate (at most 99 until full), not the raw curve.
        int icon_pct = 0;
        int icon_state = GetBatteryIcon(&icon_pct);  // takes stats_mutex_ itself
        std::lock_guard<std::mutex> lock(stats_mutex_);
        out->millivolts = mv;
        out->percent = mv > 0 ? BatteryPercentFromMv(mv) : -1;
        if (icon_state == PET_BATT_CHARGING || icon_state == PET_BATT_FULL) out->percent = icon_pct;
        // Time left: least-squares slope of the battery % over the last hour.
        out->minutes_left = -1;
        if (mv >= 4150 || external_power_.load()) out->minutes_left = -2;  // charging, full, on USB or no battery
        if (n_samples_ >= 15 && out->minutes_left == -1) {
            double sx = 0, sy = 0, sxx = 0, sxy = 0;
            int first = n_samples_ < kSamples ? 0 : next_sample_;
            for (int i = 0; i < n_samples_; i++) {
                double y = BatteryPercentFromMv(mv_[(first + i) % kSamples]);
                sx += i; sy += y; sxx += (double)i * i; sxy += i * y;
            }
            double n = n_samples_;
            double slope = (n * sxy - sx * sy) / (n * sxx - sx * sx);  // % per minute
            if (slope > 0.02) out->minutes_left = -2;  // charging
            else if (slope < -0.01) out->minutes_left = (int)(out->percent / -slope);
        }
        int64_t total = mode_us_[kBusy] + mode_us_[kListen] + mode_us_[kRest] + mode_us_[kDoze];
        if (total <= 0) total = 1;
        out->busy_pct = (int)(mode_us_[kBusy] * 100 / total);
        out->listen_pct = (int)(mode_us_[kListen] * 100 / total);
        out->rest_pct = 100 - out->busy_pct - out->listen_pct;
        // Measured (battery tests, 2026-12-09/10): listening for the wake word
        // ~56 mA, talking ~167 mA (Wi-Fi streaming and the speaker; the listen and
        // talk runs solved together), dozing ~2 mA (night rest run: Wi-Fi and wake
        // word off, light sleep). Wake word off with Wi-Fi on (~15 mA) is an estimate.
        out->est_ma = (int)((mode_us_[kBusy] * 167 + mode_us_[kListen] * 56 + mode_us_[kRest] * 15 +
                             mode_us_[kDoze] * 2) / total);
        // Before the last hour's trend is available: the charge left at that draw.
        if (out->minutes_left == -1 && out->percent >= 0 && out->est_ma > 0)
            out->minutes_left = out->percent * kBatteryMah * 60 / (100 * out->est_ma);
        return 1;
    }
#endif

    // Plugged into a computer while in light sleep (wake word off, night,
    // doze): the USB port is off in light sleep, so the computer can't see
    // the board and can't flash it. Once a minute stay awake briefly: if a
    // computer is there it enumerates the board, IDF's connection monitor
    // (CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION) sees its frames and keeps the
    // chip out of light sleep for as long as it stays connected. A charger
    // or a battery sends no frames, so nothing else changes (~1% more awake).
    static void UsbProbe() {
#if CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION
        static esp_pm_lock_handle_t probe = nullptr;
        static esp_timer_handle_t release = nullptr;
        if (!probe) {
            if (esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "usb_probe", &probe) != ESP_OK) return;
            esp_timer_create_args_t args = {};
            args.callback = [](void*) { esp_pm_lock_release(probe); };
            args.name = "usb_probe";
            esp_timer_create(&args, &release);
        }
        if (esp_timer_is_active(release)) return;
        esp_pm_lock_acquire(probe);
        esp_timer_start_once(release, kUsbProbeMs * 1000);
#endif
    }
    static constexpr int kUsbProbeMs = 700;

    static void ScheduleApply() {
        Application::GetInstance().Schedule([] { Apply(); });
    }

#if CONFIG_CACCAGOTCHI_PET
    // ---- auto listening: doze after a while idle ----
    static int64_t DozeAfterUs() { return PetDisplay::DozeMinutes() * 60 * 1000000LL; }
    static constexpr int64_t kResumeWaitUs = 30 * 1000000LL;
    static inline std::atomic<int64_t> last_activity_us_{0};
    static inline bool wifi_off_ = false;   // dozing: Wi-Fi stopped by us
    static inline bool resuming_ = false;   // Wi-Fi restarted, waiting for it
    static inline int64_t resume_started_us_ = 0;
    static inline esp_timer_handle_t resume_poll_ = nullptr;

    static bool DevWantsWifi() {
#if CONFIG_CACCAGOTCHI_DEV_BATTERY_TEST
        return caccagotchi_dev::BatteryTestWantsWifi();
#else
        return false;
#endif
    }

    static bool AutoMode() {
#if CONFIG_CACCAGOTCHI_DEV_CONSOLE
        if (caccagotchi_dev::WakeOverride() >= 0) return caccagotchi_dev::WakeOverride() == 2;
#endif
        return PetDisplay::AutoListening();
    }

    // Main task, device idle. After a gift is opened and online for the first
    // time: greet the new owner, a few seconds later so that the "ready" sound
    // and the version are over. Not now (busy)? The next idle tries again.
    static void ApplyGreeting() {
        if (!PetDisplay::GreetingDue() || !WifiManager::GetInstance().IsConnected()) return;
        static esp_timer_handle_t timer = nullptr;
        if (timer == nullptr) {
            esp_timer_create_args_t args = {};
            args.callback = [](void*) {
                Application::GetInstance().Schedule([] {
                    if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle &&
                        WifiManager::GetInstance().IsConnected()) {
                        // They have just set it up: listen, also at night
                        last_activity_us_ = esp_timer_get_time();
                        PetDisplay::listen_tonight = true;
                        PetDisplay::GreetNewOwner();
                        Apply();
                    }
                });
            };
            args.name = "greeting";
            if (esp_timer_create(&args, &timer) != ESP_OK) return;
        }
        if (!esp_timer_is_active(timer)) esp_timer_start_once(timer, 6 * 1000000LL);
    }

    // Main task, device idle. Stops or restarts Wi-Fi for auto listening.
    static void ApplyDoze() {
        int64_t now = esp_timer_get_time();
        bool doze = AutoMode() && !external_power_.load() && !UpdateWantsWifi() && !DevWantsWifi() &&
                    now - last_activity_us_.load() >= DozeAfterUs();
        auto& wifi = WifiManager::GetInstance();
        if (doze && !wifi_off_ && !resuming_) {
            ESP_LOGI(TAG, "Auto listening: idle %d min, dozing (wake word and Wi-Fi off)",
                     PetDisplay::DozeMinutes());
            PetDisplay::voice_ready = false;
            wifi.StopStation();
            SetOnline(false);
            Account();
            wifi_off_ = true;
            Account();
            PetDisplay::SetDozing(true);
        } else if (!doze && wifi_off_) {
            ESP_LOGI(TAG, "Auto listening: waking up, Wi-Fi on");
            PetDisplay::hide_network_notices = true;
            Account();
            wifi_off_ = false;
            Account();
            PetDisplay::SetDozing(false);
            resuming_ = true;
            resume_started_us_ = now;
            online_changed_ms_ = NowMs();
            wifi.StartStation();
        }
        if (resuming_) {
            bool connected = wifi.IsConnected();
            if (connected || now - resume_started_us_ >= kResumeWaitUs) {
                resuming_ = false;
                if (connected) {
                    // StartStation does not restore it; idle uses the lowest level
                    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
                }
                ESP_LOGI(TAG, "Auto listening: %s after %lld ms, wake word back",
                         connected ? "Wi-Fi connected" : "Wi-Fi still connecting",
                         (now - resume_started_us_) / 1000);
                PetDisplay::voice_ready = true;
                // the "Connected to..." notice comes from another task, a bit later
                esp_timer_create_args_t args = {};
                args.callback = [](void*) { PetDisplay::hide_network_notices = false; };
                args.name = "doze_notices";
                static esp_timer_handle_t notices = nullptr;
                if (!notices) esp_timer_create(&args, &notices);
                esp_timer_stop(notices);
                esp_timer_start_once(notices, 5 * 1000000LL);
            } else {
                esp_timer_stop(resume_poll_);
                esp_timer_start_once(resume_poll_, 500 * 1000);  // check again
            }
        }
        if (!AutoMode() && !resuming_) PetDisplay::voice_ready = true;
        if (AutoMode() && !doze && !wifi_off_ && !resuming_ && !external_power_.load()) {
            // check again right when the idle time runs out (the policy
            // timer only runs once a minute)
            int64_t left = DozeAfterUs() - (now - last_activity_us_.load());
            esp_timer_stop(resume_poll_);
            esp_timer_start_once(resume_poll_, (left > 0 ? left : 0) + 100 * 1000);
        }
    }
#endif

#if CACCAGOTCHI_PERIODIC_UPDATES
    // ---- update check every CONFIG_CACCAGOTCHI_UPDATE_CHECK_HOURS ----
    // The check at power on is the first. Due checks wait for the day (not
    // during the night hours, an update shows a notice and plays a sound), an
    // idle device and 2 minutes without a button. A dozing device turns Wi-Fi
    // (and briefly the wake word) back on for it, then dozes again.
    static constexpr int64_t kUpdateEveryUs = CONFIG_CACCAGOTCHI_UPDATE_CHECK_HOURS * 3600LL * 1000000LL;
    static constexpr int64_t kUpdateRetryUs = 3600LL * 1000000LL;  // after a failed check
    static constexpr int64_t kUpdateWifiWaitUs = 60 * 1000000LL;
    static inline int64_t next_update_us_ = kUpdateEveryUs;  // since boot
    static inline bool update_running_ = false;
    static inline int64_t update_wifi_since_us_ = 0;  // waiting for Wi-Fi for the check

    static bool IsNightNow() {
        time_t t = time(nullptr);
        struct tm tm_now;
        localtime_r(&t, &tm_now);
        return tm_now.tm_year + 1900 >= 2020 && (tm_now.tm_hour >= 22 || tm_now.tm_hour < 7);
    }

    static bool UpdateDue() {
        int64_t now = esp_timer_get_time();
        if (update_running_) return false;
        if (update_manual_) return true;  // asked from the menu: now, day or night
        return now >= next_update_us_ && !IsNightNow() && now - last_activity_us_.load() >= 2 * 60 * 1000000LL;
    }

    // The periodic check's outcome, told to the settings page when the owner
    // asked for it ("Updates: check now").
    static void UpdateReport(bool ok) {
        if (!update_manual_) return;
        update_manual_ = false;
        PetDisplay::ReportUpdateStatus(ok ? PET_UPDATE_UP_TO_DATE : PET_UPDATE_FAILED);
    }

    // Waiting for Wi-Fi for the check, or checking / downloading: no doze.
    static bool UpdateWantsWifi() { return update_wifi_since_us_ != 0 || update_running_; }

    // Main task, device idle, after ApplyDoze.
    static void ApplyUpdateCheck() {
        int64_t now = esp_timer_get_time();
        if (!UpdateDue()) {
            update_wifi_since_us_ = 0;
            return;
        }
        auto& wifi = WifiManager::GetInstance();
        if (!wifi.IsConnected()) {
            if (update_wifi_since_us_ == 0) {
                update_wifi_since_us_ = now;
                if (wifi_off_) {
                    ESP_LOGI(TAG, "Update check due: Wi-Fi on for it");
                    ApplyDoze();  // UpdateWantsWifi() now keeps it from dozing
                }
            } else if (now - update_wifi_since_us_ >= kUpdateWifiWaitUs) {
                ESP_LOGW(TAG, "Update check: no Wi-Fi, trying again in an hour");
                next_update_us_ = now + kUpdateRetryUs;
                update_wifi_since_us_ = 0;
                UpdateReport(false);
                return;
            }
            esp_timer_stop(update_poll_);
            esp_timer_start_once(update_poll_, 1000 * 1000);  // check again
            return;
        }
        update_wifi_since_us_ = 0;
        update_running_ = true;
        bool started = Application::GetInstance().StartUpdateCheck([](bool ok) {
            Application::GetInstance().Schedule([ok] {
                update_running_ = false;
                next_update_us_ = esp_timer_get_time() + (ok ? kUpdateEveryUs : kUpdateRetryUs);
                ESP_LOGI(TAG, "Update check %s, next in %lld min", ok ? "done" : "failed",
                         (next_update_us_ - esp_timer_get_time()) / 60000000LL);
                UpdateReport(ok);
                Apply();  // doze again if that is due
            });
        });
        if (!started) {
            update_running_ = false;
            next_update_us_ = now + kUpdateRetryUs;
            UpdateReport(false);
        }
    }

  public:
    // Dev console "update": check now.
    static void UpdateNow() {
        next_update_us_ = 0;
        last_activity_us_ = esp_timer_get_time() - 2 * 60 * 1000000LL;
        ScheduleApply();
    }

    // "Updates: check now" on the settings page.
    static void UpdateFromMenu() {
        ESP_LOGI(TAG, "Update check asked from the menu");
        update_manual_ = true;
        ScheduleApply();
    }

  private:
    static inline bool update_manual_ = false;  // main task
    static inline esp_timer_handle_t update_poll_ = nullptr;
#else
    static bool UpdateWantsWifi() { return false; }
    static void ApplyUpdateCheck() {}
#endif

    // In the main task.
    static void Apply() {
#if CONFIG_CACCAGOTCHI_PET
        auto& app = Application::GetInstance();
        if (app.GetDeviceState() != kDeviceStateIdle) return;
        static bool logged = false;
        if (!logged) {
            logged = true;
            ESP_LOGI(TAG, "Listening setting %d (0 always on, 2 off, 3 auto, 4 auto night off), doze after %d min",
                     PetDisplay::WakeMode(), PetDisplay::DozeMinutes());
        }
        // Also on USB power, where it never dozes: not listening all night.
        if (PetDisplay::listen_tonight && esp_timer_get_time() - last_activity_us_.load() >= DozeAfterUs()) {
            ESP_LOGI(TAG, "Left alone since it was switched on: back to the night setting");
            PetDisplay::listen_tonight = false;
        }
        ApplyDoze();
        ApplyUpdateCheck();
        ApplyGreeting();
        bool want = PetDisplay::VoiceAllowedNow();
        auto& audio = app.GetAudioService();
        if (audio.IsWakeWordRunning() != want) {
            Account();  // the time so far, in the mode before the change
            ESP_LOGI(TAG, "Wake word %s (setting %d)", want ? "on" : "off", PetDisplay::WakeMode());
            audio.EnableWakeWordDetection(want);
            Account();  // and note the new mode
        }
#if CONFIG_PM_ENABLE
        static int light_sleep = -1;
        if (light_sleep != (int)!want) {
            light_sleep = !want;
            esp_pm_config_t pm_config = {
                .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
                .min_freq_mhz = want ? CONFIG_CACCAGOTCHI_IDLE_CPU_MHZ : 40,
                .light_sleep_enable = !want,
            };
            esp_pm_configure(&pm_config);
        }
#endif
#endif
    }
};

class CustomBoard : public WifiBoard {
  private:
#if CONFIG_CACCAGOTCHI_PET
    // The Wi-Fi setup screen (main task). XiaoZhi's notice names the hotspot; any
    // other notice, or no hotspot open: false.
    bool ShowWifiSetup(const char* notice) {
        auto& wifi = WifiManager::GetInstance();
        std::string ssid = wifi.GetApSsid();
        if (ssid.empty() || strstr(notice, ssid.c_str()) == nullptr) return false;
        display_->ShowWifiSetup(ssid.c_str(), wifi.GetApWebUrl().c_str());
        return true;
    }

    void InitializeWifiEvents() {
        static CustomBoard* self = this;
        PetDisplay::wifi_setup = [](const char* notice) { return self->ShowWifiSetup(notice); };
        esp_err_t err = esp_event_loop_create_default();  // WifiManager accepts an existing one
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return;
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                   [](void*, esp_event_base_t, int32_t, void*) { PowerPolicy::SetOnline(true); }, nullptr);
        esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                   [](void*, esp_event_base_t, int32_t, void*) { PowerPolicy::SetOnline(false); }, nullptr);
        esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, OnSetupHotspot, nullptr);
    }

    // Which phones are on the setup hotspot, a bit for each association id
    // (a phone that comes back without having left keeps its bit).
    static void OnSetupHotspot(void*, esp_event_base_t, int32_t id, void* data) {
        static uint32_t phones = 0;
        switch (id) {
            case WIFI_EVENT_AP_START:
                phones = 0;
                break;
            case WIFI_EVENT_AP_STACONNECTED:
                phones |= 1u << (static_cast<wifi_event_ap_staconnected_t*>(data)->aid & 31);
                break;
            case WIFI_EVENT_AP_STADISCONNECTED:
                phones &= ~(1u << (static_cast<wifi_event_ap_stadisconnected_t*>(data)->aid & 31));
                break;
            case WIFI_EVENT_AP_STOP:
                PetDisplay::setup_phones = -1;
                return;
            default:
                return;
        }
        PetDisplay::setup_phones = __builtin_popcount(phones);
    }
#endif

    i2c_master_bus_handle_t   i2c_bus_;
    Button                    boot_button_;
    Button                    pwr_button_;
#if CONFIG_CACCAGOTCHI_PET
    PetDisplay               *display_ = nullptr;
#else
    CustomLcdDisplay         *display_ = nullptr;
#endif
    BoardPowerBsp            *power_;
    adc_oneshot_unit_handle_t adc1_handle;
    adc_cali_handle_t         cali_handle;

    void InitializeI2c() {
        i2c_master_bus_config_t i2c_bus_cfg = {};
        i2c_bus_cfg.i2c_port          = (i2c_port_t) 0;
        i2c_bus_cfg.sda_io_num        = AUDIO_CODEC_I2C_SDA_PIN;
        i2c_bus_cfg.scl_io_num        = AUDIO_CODEC_I2C_SCL_PIN;
        i2c_bus_cfg.clk_source        = I2C_CLK_SRC_DEFAULT;
        i2c_bus_cfg.glitch_ignore_cnt = 7;
        i2c_bus_cfg.intr_priority     = 0;
        i2c_bus_cfg.trans_queue_depth = 0;
        i2c_bus_cfg.flags.enable_internal_pullup = 1;
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_));
    }

    void InitializeButtons() {
#if CONFIG_CACCAGOTCHI_PET
        // CaccaGotchi: BOOT = next, PWR = choose (hold: power off).
        // Hold BOOT: talk on the pet's home screen (or stop a conversation
        // anywhere), back in its menus. The wake word works too.
        boot_button_.OnClick([this]() {
            auto &app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting && !PetDisplay::GiftActive()) {
                EnterWifiConfigMode();
                return;
            }
            if (PetButtonsActive()) display_->Button(PET_BTN_BOOT, PET_PRESS_CLICK);
        });
        boot_button_.OnLongPress([this]() {
#if CONFIG_CACCAGOTCHI_BOOT_HOLD_TALKS
            auto &app = Application::GetInstance();
            auto state = app.GetDeviceState();
            if (state == kDeviceStateListening || state == kDeviceStateSpeaking ||
                state == kDeviceStateConnecting) {
                app.ToggleChatState();  // end the conversation from any screen
                return;
            }
#endif
            if (PetButtonsActive()) display_->Button(PET_BTN_BOOT, PET_PRESS_LONG);
        });
        pwr_button_.OnClick([this]() {
            if (PetButtonsActive()) display_->Button(PET_BTN_PWR, PET_PRESS_CLICK);
        });
#if CONFIG_CACCAGOTCHI_DEV_CONSOLE
        static CustomBoard* self = this;
        caccagotchi_dev::on_button = [](int which) {
            if (self->PetButtonsActive())
                self->display_->Button(which == 0 ? PET_BTN_BOOT : PET_BTN_PWR, PET_PRESS_CLICK);
        };
#endif
#else
        boot_button_.OnClick([this]() {
            auto &app = Application::GetInstance();
            // During startup (before connected), pressing BOOT button enters Wi-Fi config mode without reboot
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });
#endif

#if CONFIG_CACCAGOTCHI_PET
        pwr_button_.OnLongPress([this]() { SwitchOff(false); });
#else
        pwr_button_.OnLongPress([this]() {
            GetDisplay()->SetChatMessage("system", "OFF");
            vTaskDelay(pdMS_TO_TICKS(1000));
            power_->PowerAudioOff();
            power_->PowerEpdOff();
            power_->VbatPowerOff();
        });
#endif
#if CONFIG_CACCAGOTCHI_DEV_BATTERY_TEST
        static CustomBoard* board = this;
        caccagotchi_dev::battery_hooks.power_off = [] {
            board->GetDisplay()->SetChatMessage("system", "OFF");
            vTaskDelay(pdMS_TO_TICKS(1000));
            board->power_->PowerAudioOff();
            board->power_->PowerEpdOff();
            board->power_->VbatPowerOff();
        };
#endif
    }

#if CONFIG_CACCAGOTCHI_PET
    // CaccaGotchi: draw the last picture, then cut the power. Any task.
    void SwitchOff(bool battery) {
        static std::atomic<bool> started{false};
        if (display_ == nullptr || started.exchange(true)) return;
        static bool empty;
        empty = battery;
        auto task = [](void* p) {
            auto* self = static_cast<CustomBoard*>(p);
            ESP_LOGI(TAG, "Switching off");
            self->display_->PowerOff(empty);
            vTaskDelay(pdMS_TO_TICKS(4000));  // a full e-paper refresh takes about 2 s
            self->power_->PowerAudioOff();
            self->power_->PowerEpdOff();
            self->power_->VbatPowerOff();
            // Only on USB power is the chip still running here: sleep until PWR
            // is pressed, which starts it again as from off.
            vTaskDelay(pdMS_TO_TICKS(500));
            while (!gpio_get_level(VBAT_PWR_GPIO)) vTaskDelay(pdMS_TO_TICKS(50));  // still held
            vTaskDelay(pdMS_TO_TICKS(100));
            ESP_LOGI(TAG, "Still powered (USB): sleeping until PWR is pressed");
            // The automatic light sleep leaves its own wake-up timer set (and the
            // buttons'), which would start the chip again within seconds. The
            // lock keeps it from setting them once more.
#if CONFIG_PM_ENABLE
            esp_pm_lock_handle_t awake;
            if (esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "switch_off", &awake) == ESP_OK) {
                esp_pm_lock_acquire(awake);
            }
#endif
            esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
            esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);  // keeps the pull-up
            rtc_gpio_pullup_en(VBAT_PWR_GPIO);
            rtc_gpio_pulldown_dis(VBAT_PWR_GPIO);
            esp_sleep_enable_ext0_wakeup(VBAT_PWR_GPIO, 0);
            esp_deep_sleep_start();
        };
        if (xTaskCreate(task, "switch_off", 4096, this, 5, nullptr) != pdPASS) started = false;
    }

    // Keep the Wi-Fi setup / activation / update notices on screen. While the
    // device is wrapped as a gift they wait behind the parcel, which any button
    // opens.
    bool PetButtonsActive() {
        if (PetDisplay::GiftActive()) return true;
        auto state = Application::GetInstance().GetDeviceState();
        return display_ && state != kDeviceStateWifiConfiguring && state != kDeviceStateActivating &&
               state != kDeviceStateUpgrading;
    }
#endif

    void InitializeTools() {
        auto &mcp_server = McpServer::GetInstance();
        mcp_server.AddTool("self.disp.network", "重新配网", PropertyList(), [this](const PropertyList &) -> ReturnValue {
            EnterWifiConfigMode();
            return true;
        });
    }

    void InitializeLcdDisplay() {
        custom_lcd_spi_t lcd_spi_data = {};
        lcd_spi_data.cs               = EPD_CS_PIN;
        lcd_spi_data.dc               = EPD_DC_PIN;
        lcd_spi_data.rst              = EPD_RST_PIN;
        lcd_spi_data.busy             = EPD_BUSY_PIN;
        lcd_spi_data.mosi             = EPD_MOSI_PIN;
        lcd_spi_data.scl              = EPD_SCK_PIN;
        lcd_spi_data.spi_host         = EPD_SPI_NUM;
        lcd_spi_data.buffer_len       = 5000;
#if CONFIG_CACCAGOTCHI_PET
        display_                      = new PetDisplay(NULL, NULL, EXAMPLE_LCD_WIDTH, EXAMPLE_LCD_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY, lcd_spi_data);
        PetDisplay::RegisterMcpTools(display_);
        // Stats screen > options > Reset Wi-Fi: forget every saved network
        // (only the Wi-Fi list: the pet, settings and the xiaozhi.me
        // registration stay) and restart; with no network saved the board
        // opens the setup hotspot.
        PetDisplay::reset_wifi = [] {
            xTaskCreate([](void*) {
                vTaskDelay(pdMS_TO_TICKS(2500));  // let the e-paper show the notice
                ESP_LOGI(TAG, "Reset Wi-Fi from the menu");
                SsidManager::GetInstance().Clear();
                auto& app = Application::GetInstance();
                app.Schedule([&app]() { app.Reboot(); });
                vTaskDelete(NULL);
            }, "wifi_reset", 4096, nullptr, 2, nullptr);
        };
        // Options > wrap as a gift: whoever opens it sets up their own Wi-Fi.
        static CustomBoard* self = this;
        PetDisplay::gift_wrapped = [] {
            ESP_LOGI(TAG, "Wrapped as a gift: forgetting the Wi-Fi");
            // UI task: the flash write and the power-off go elsewhere
            Application::GetInstance().Schedule([] { SsidManager::GetInstance().Clear(); });
            self->SwitchOff(false);
        };
        PowerPolicy::on_battery_empty = [] { self->SwitchOff(true); };
        PowerPolicy::on_gift_left_alone = [] { self->SwitchOff(false); };
        PetDisplay::on_clock_set = RtcStore;
#else
        display_                      = new CustomLcdDisplay(NULL, NULL, EXAMPLE_LCD_WIDTH, EXAMPLE_LCD_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY, lcd_spi_data);
#endif
    }

    void Power_Init() {
        power_ = new BoardPowerBsp(EPD_PWR_PIN, Audio_PWR_PIN, VBAT_PWR_PIN);
        power_->VbatPowerOn();
        power_->PowerAudioOn();
        power_->PowerEpdOn();
        do {
            vTaskDelay(pdMS_TO_TICKS(10));
        } while (!gpio_get_level(VBAT_PWR_GPIO));
    }

    void InitializePowerManagement() {
#if CONFIG_PM_ENABLE
        // No light sleep: the always-on wake word keeps the microphone running.
        esp_pm_config_t pm_config = {
            .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
            .min_freq_mhz = CONFIG_CACCAGOTCHI_IDLE_CPU_MHZ,
            .light_sleep_enable = false,
        };
        esp_err_t err = esp_pm_configure(&pm_config);
        ESP_LOGI(TAG, "CPU %d-%d MHz: %s", pm_config.min_freq_mhz, pm_config.max_freq_mhz, esp_err_to_name(err));
#endif
    }

  public:
    // CaccaGotchi (battery): buttons wake on an interrupt instead of being
    // checked every 5 ms (enable_power_save).
    CustomBoard() : boot_button_(BOOT_BUTTON_GPIO, false, 0, 0, true), pwr_button_(VBAT_PWR_GPIO, false, 0, 0, true) {
        Power_Init();
        InitializePowerManagement();
        InitializeI2c();
#if CONFIG_CACCAGOTCHI_PET
        RtcLoad(i2c_bus_);  // before the pet's screen: it needs to know the time
#endif
        InitializeButtons();
        InitializeTools();
        InitializeLcdDisplay();
#if CONFIG_CACCAGOTCHI_PET
        InitializeWifiEvents();
#endif
    }

    virtual AudioCodec *GetAudioCodec() override {
#if CONFIG_CACCAGOTCHI_AEC
        // CaccaGotchi (AEC): stereo read, right = what the codec plays.
        static Es8311AudioCodec audio_codec(i2c_bus_, I2C_NUM_0, AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE, AUDIO_I2S_GPIO_MCLK, AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN, AUDIO_CODEC_PA_PIN, AUDIO_CODEC_ES8311_ADDR, true, false, true);
#else
        static Es8311AudioCodec audio_codec(i2c_bus_, I2C_NUM_0, AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE, AUDIO_I2S_GPIO_MCLK, AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN, AUDIO_CODEC_PA_PIN, AUDIO_CODEC_ES8311_ADDR);
#endif
        return &audio_codec;
    }

    virtual Led *GetLed() override {
        static PowerPolicy power_policy;
        return &power_policy;
    }

    virtual Display *GetDisplay() override {
        return display_;
    }

    virtual bool GetBatteryLevel(int &level, bool& charging, bool& discharging) override {
        // CaccaGotchi: "charging" = on USB power (PowerPolicy's estimate), which also lets
        // updates through on a low battery (Ota::BatteryTooLowToUpdate).
        charging = PowerPolicy::OnExternalPower();
        discharging = !charging;
        int mv = BatteryAverageMv();
        // CaccaGotchi: no usable reading (ADC failed, or no cell on the connector). A Li-ion
        // cell below 3 V would have shut the board down already, so this is not "0%", and
        // must not hold updates back (Ota::BatteryTooLowToUpdate).
        if (mv < 3000) {
            return false;
        }
        level = BatteryPercentFromMv(mv);

        return true;
    }
};

DECLARE_BOARD(CustomBoard);