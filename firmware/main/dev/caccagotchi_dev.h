// CaccaGotchi: development-only tools (all off unless enabled in menuconfig /
// tools/dev/sdkconfig.*). Nothing here is built into release firmware.
#ifndef CACCAGOTCHI_DEV_H
#define CACCAGOTCHI_DEV_H

#include <sdkconfig.h>
#include <cstddef>
#include <cstdint>

namespace caccagotchi_dev {

// Starts the dev console and the audio trace reporter (if enabled).
void Start();

#if CONFIG_CACCAGOTCHI_DEV_CONSOLE
// "wake on|off|auto": overrides the wake word setting in RAM only (never
// saved). -1 = follow the setting, 0 = off, 1 = on, 2 = as "auto" (doze when
// idle). The board sets
// on_wake_override_changed to re-apply its power policy.
int WakeOverride();
extern void (*on_wake_override_changed)();
// "usbpower on|off|auto": pretend the board is (not) on USB power, RAM only.
// -1 = detect, 0 = battery, 1 = USB. Plugged into the computer, the board
// always counts as on USB: "usbpower off" lets power tests doze as on battery.
int UsbPowerOverride();
extern void (*on_usb_power_override_changed)();
// "update": run the periodic update check now (set by the board).
extern void (*on_update_now)();
// "button boot|pwr": a click as if the button were pressed (set by the board).
extern void (*on_button)(int which);  // 0 = BOOT, 1 = PWR
#endif

#if CONFIG_CACCAGOTCHI_DEV_AUDIO_TRACE
// Hooks for AudioService. They only update counters and a small event ring
// (no logging, no allocation): a priority-1 task prints the results, so the
// trace itself can't cause the gaps it is looking for.
void AudioPacketIn(bool accepted, size_t decode_queue_size, uint32_t server_timestamp);
void AudioDecoded(int64_t decode_us);
void AudioOutputStart(size_t samples, int sample_rate, size_t decode_queue_size,
                      size_t playback_queue_size);
void AudioOutputEnd();
#endif

#if CONFIG_CACCAGOTCHI_DEV_PCM_DUMP
// Audio about to go to the speaker (interleaved samples), from AudioService.
void PcmOut(const int16_t* samples, size_t count, int sample_rate, int channels);
// What the microphone delivered (before resampling), recorded on "rec".
void PcmIn(const int16_t* samples, size_t count, int sample_rate, int channels);
#endif

#if CONFIG_CACCAGOTCHI_DEV_AUDIO_TRACE || CONFIG_CACCAGOTCHI_DEV_POWER_TRACE
// The e-paper panel's BUSY wait (a refresh), from the display driver.
void EpdBusy(bool busy);
#endif

}  // namespace caccagotchi_dev

#endif
