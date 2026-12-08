# CaccaGotchi

A humorous "poop health" virtual pet for the **Waveshare ESP32-S3-ePaper-1.54** (200×200 B/W e-paper, ES8311 mic/speaker, RTC, Wi-Fi/BLE).

## Layout

- `firmware/` — ESP-IDF firmware, based on [XiaoZhi AI](https://github.com/78/xiaozhi-esp32) (MIT), imported unmodified at upstream commit `64fce182127080bcb7854c13206dc37a60ccd217`. Upstream already supports this board (`main/boards/waveshare/esp32-s3-epaper-1.54`).
- `pet/` — the pet itself (rules, pixel art, 200×200 screens), portable C shared by the firmware and the simulator.
- Install page: https://homohabilis.github.io/CaccaGotchi/ (flash the latest release to the board from Chrome over USB, Android included)
- `sim/` — the pet UI compiled to WebAssembly: a phone-installable simulator at https://homohabilis.github.io/CaccaGotchi/sim/

## Upstream

XiaoZhi is MIT licensed; see `firmware/LICENSE`. To pull upstream changes later, diff against the commit above.
- `wakeword/` — Colab notebook that trains the Italian "Ciao CaccaGotchi" wake word (microWakeWord); see `wakeword/README.md`.
- `tools/dev/` — developing on the real board from a Mac: safe flashing (keeps Wi-Fi and the pet), JTAG debugging, screen capture, refresh/CPU/voice-cut traces; see `tools/dev/README.md`.
- `emulator/` — QEMU-based checks of the display and over-the-air updates, run in GitHub Actions (see `emulator/README.md`).

## CaccaGotchi changes to the XiaoZhi base

Kept small and marked with `CaccaGotchi` comments, so upstream updates stay easy to merge. Paths are under `firmware/`.

### Added

- **The pet** — `main/boards/waveshare/esp32-s3-epaper-1.54/pet_display.*` replaces XiaoZhi's chat screen with the pet from `/pet` (`CONFIG_CACCAGOTCHI_PET`). Its actions are MCP tools (`self.pet.*`) the AI can call, and its state is saved in NVS. `system_strings_it.h` shows XiaoZhi's system messages in Italian. Board file: BOOT/PWR mapping, hold BOOT to talk (`CONFIG_CACCAGOTCHI_BOOT_HOLD_TALKS`), power policy (lower CPU clock when idle, interrupt-driven buttons, status LED off), and the wake word on/off/night/auto setting. The Stats screen's options page has "New egg" and "Reset Wi-Fi" (forgets the saved networks with `SsidManager::Clear()` and restarts into the setup hotspot; the pet, settings and xiaozhi.me registration stay), each behind a confirmation.
- **Our own wake word "Ciao CaccaGotchi"** — `main/audio/wake_words/micro_wake_word.*` runs a [microWakeWord](https://github.com/kahrendt/microWakeWord) model on the AFE's processed audio in place of WakeNet (`CONFIG_CACCAGOTCHI_MICRO_WAKE_WORD`; cutoff and window in menuconfig). The model runs in its own priority-1 task, below the Opus codec, so it only uses spare CPU and can't cause gaps in the speaker's audio; if it falls behind, it drops audio and logs it. Unlike WakeNet it is off while the device speaks or plays a notification, because the pet says its own name and would wake itself (hold BOOT to interrupt instead).
  - The model is trained with `wakeword/` and lives in `main/audio/wake_words/micro/`. It is packed into the assets partition, not the app.
  - It needs TensorFlow Lite Micro and the microWakeWord audio frontend (`espressif/esp-tflite-micro`, `esphome/esp-micro-speech-features` in `main/idf_component.yml`). Only the model's 13 operators are linked, and TFLite Micro is built with `-Os` (`firmware/CMakeLists.txt`).
- **Own updates** — `main/ota.*`: firmware and assets updates come from our manifest on GitHub Pages (`CONFIG_CACCAGOTCHI_OWN_UPDATES`); xiaozhi.me is used only for the AI connection. A leading "v" in versions is accepted. Updates are postponed while the battery is below `CONFIG_CACCAGOTCHI_UPDATE_MIN_BATTERY` (30%) and not on USB power. Besides the check at power on, the manifest is checked again every 24 hours while running (`CONFIG_CACCAGOTCHI_UPDATE_CHECK_HOURS`, `Application::StartUpdateCheck`, `Ota::CheckOwnUpdates`): by day, while idle, and a dozing device turns Wi-Fi on for it. An assets download cut short (power loss) leaves a partition that fails its check at boot; the device then runs without it and downloads it again (`main/application.cc`, `main/assets.cc`).
- **Spoken reactions** — `main/application.{h,cc}`: `TextInvoke()` starts a conversation with a text message instead of wake word audio, so the pet reacts out loud to menu actions.
- **Emulator** — `main/boards/caccagotchi/qemu-epaper-1.54/` is an emulator-only board. `custom_lcd_display.*` sends SPI writes to the emulated panel when `CONFIG_CACCAGOTCHI_QEMU=y`, with no change on real hardware. `main/boards/common/ethernet_board.cc` adds QEMU Ethernet, and `main/main.cc` has the version override and the crash test for the rollback check.

### Changed

- **Wake word engine** — `main/audio/engines/afe_audio_engine.*` gains a third detector next to WakeNet and MultiNet. The AFE keeps doing echo cancellation and voice detection. The WakeNet "Hi Jason" model is still packed and used as a fallback if our model fails to load. The WakeNet library can't be removed anyway, because the AFE references it.
- **Fonts** — the e-paper boards use XiaoZhi's small 1-bit built-in fonts (`font_noto_sans_basic_14_1`, as V1 already did) instead of the 4-bit 20 px ones. The pet draws with its own fonts (`/pet`), so these were unused. This saves about 100 KB.
- **Speech playback** — `main/audio/audio_service.*`: the queue of speech received ahead of playback holds 2.7 s instead of 1.2 s (`CONFIG_CACCAGOTCHI_AUDIO_QUEUE_MS`), because the server often sends ~2.4 s in a burst and the excess was dropped (60 ms of speech per packet). At the start of each answer from the server, playback waits until 480 ms are queued, but never more than 200 ms (`CONFIG_CACCAGOTCHI_AUDIO_PREBUFFER_MS`, `_MAX_WAIT_MS`), so later late packets cut the voice less: on recorded traffic it added 126 ms on average before the first word and removed roughly 10–70% of the silent gaps (`tools/dev/jitter_sim.py`). Local sounds are not delayed.
- **E-paper busy wait** — `custom_lcd_display.cc`: the wait for the panel's BUSY pin slept `pdMS_TO_TICKS(5)` = 0 ticks at the 100 Hz tick, so it spun for each whole refresh (~0.57 s). It now sleeps at least one tick: the display task went from 13–45% CPU to 0–2%.
- **Speaker amplifier** — `main/audio/codecs/es8311_audio_codec.*`, `audio_service.cc`: while the microphone keeps the codec's output on (listening for the wake word), the amplifier (GPIO46) is switched off once nothing has played for 15 s, and back on before the next sound.
- **Pet tick when quiet** — `pet_display.cc`, `pet/src/pet_ui.c`: after 2 minutes with no input and nothing on screen changing, the pet UI ticks once a second instead of every 100 ms; a button, a status or a message brings 100 ms back at once.
- **LVGL clock** — `custom_lcd_display.cc`: esp_lvgl_port counted LVGL's time with an esp_timer every 50 ms, which woke the chip from light sleep 20 times a second. LVGL now reads the system clock (`lv_tick_set_cb`) and that timer fires once a minute: with the wake word off, wake-ups went from 16–20/s to about 6/s (now mostly lwIP's TCP timer and Wi-Fi beacons).
- **Audio clock from the crystal** — `es8311_audio_codec.cc`, `CONFIG_CACCAGOTCHI_AUDIO_XTAL_CLOCK`: I2S runs from the 40 MHz crystal instead of the PLL. From the PLL, the I2S driver held the bus at 80 MHz for as long as the microphone ran, i.e. always while listening for the wake word; now the CPU idles at 40 MHz (`CONFIG_CACCAGOTCHI_IDLE_CPU_MHZ`, was 80).
- **Auto listening (new default)** — `pet/src/pet_ui.c`, `pet_display.*`, `waveshare-s3-epaper-1.54.cc`: the listening setting gains "auto 10 min" (`PET_WAKE_AUTO`, appended so saved values keep their meaning), used when nothing is saved. After 10 minutes with no button and no conversation (`CONFIG_CACCAGOTCHI_AUTO_DOZE_MIN`) the device dozes: wake word and Wi-Fi off, the screen still refreshes every 20 s. Any button wakes it: Wi-Fi restarts (`WifiManager::StartStation`, then the low power-save level again) and the wake word comes back once it is connected, or after 30 s. The Wi-Fi notices ("Scanning", "Connected to …") are hidden during that reconnect. `mqtt_protocol.cc`: with Wi-Fi off, the MQTT client is stopped and the reconnect timer waits for Wi-Fi, instead of retrying DNS and connect every 10 s and raising an error alert.
- **Night wake-up** — `pet/src/pet.c`: at night the first action is refused, the 2nd or 3rd within 5 minutes wakes the pet at a small health cost, and it falls back asleep 10 minutes after the last action (`pet/README.md`). RAM only: the saved pet keeps its format.
- **Wake word always on with USB power** — `waveshare-s3-epaper-1.54.cc`: plugged into a computer, a phone, a charger or a power bank, "auto" listening never dozes, so the wake word stays on with "auto" and "always on"; "off at night" still turns it off at night and "always off" stays off. The board has no USB-power pin: a computer or phone is seen by its USB frames (`usb_serial_jtag_is_connected`), a charger or power bank by the battery voltage (a jump of 25 mV or more over two samples, a rise of 0.6 mV/min over 30 minutes, or 4.17 V and above, held there by the charger; below 4.17 V and no longer rising means battery), and no cell reading means USB too. A full cell just unplugged still reads like a charger for up to ~30-60 minutes; a board started already on a power bank is recognised after ~30 minutes. "Charging" from `GetBatteryLevel` now follows this, so updates also go through on a low battery while plugged in.
- **Listening page and doze time** — `pet/src/pet_ui.c`, `pet_display.*`, `waveshare-s3-epaper-1.54.cc`: the listening setting moves from the Stats screen to its own page (after Stats, before the battery) with four modes, "Auto", "Auto, off at night" (`PET_WAKE_AUTO_NIGHT_OFF`, dozes like auto and the wake word stays off 22-7), "Always on" (never dozes) and "Off", and a second row, "Doze after: 3/5/10/15 min" (default 5, `CONFIG_CACCAGOTCHI_AUTO_DOZE_MIN`; saved in NVS `caccagotchi/doze`, applies at once). The never-dozing "off at night" is no longer offered: a saved one loads as "Auto, off at night" (`pet_wake_mode_normalize`). On USB power the auto modes never doze, as before.
- **Awake while plugged into a computer** — `config.json` (`CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION`), `waveshare-s3-epaper-1.54.cc`: light sleep switches the USB port off, so a sleeping board (wake word off, night, auto listening) could not be flashed. Now the chip stays out of light sleep while a computer is connected (IDF watches for its USB frames). A board already asleep when plugged in stays awake 0.7 s once a minute so the computer can find it, then stays awake. A charger or battery sends no frames: nothing changes there except ~1% more awake time.

### Dropped (on the CaccaGotchi boards only)

`main` is linked whole, so every source file in it pulls its libraries into the app. These sources are left out in `main/CMakeLists.txt` (under `CONFIG_CACCAGOTCHI_PET`) or switched off in the board's `config.json`:

| What | Why it's safe | Saves |
|---|---|---|
| MultiNet custom-command detector (`custom_wake_word.cc` → `custom_wake_word_off.cc` stub) | no MultiNet model is packed | ~40 KB |
| 4G/NB modem boards (`ml307_board.cc`, `nt26_board.cc`, `dual_network_board.cc`), USB networking (`rndis_board.cc`) | the board has Wi-Fi only (the `esp-ml307` library stays: it also holds the Wi-Fi HTTP/WebSocket/MQTT layer) | small |
| Camera (`esp32_camera.cc`, `esp_video.cc`) | no camera connector | small |
| OLED display (`oled_display.cc`) and its fonts | e-paper screen | part of the font saving |
| JPEG decoder (`jpeg_to_image.c`) and, with `CONFIG_LV_USE_SNAPSHOT=n`, the screen-snapshot tool with its JPEG encoder and image-effects library | `self.screen.snapshot` (upload a screenshot from the xiaozhi.me console) is gone; nothing else used them | ~80 KB |

The app's size per library is printed by the firmware CI job (`idf.py size-components`).
