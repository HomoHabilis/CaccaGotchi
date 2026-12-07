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
- `emulator/` — QEMU-based checks of the display and over-the-air updates, run in GitHub Actions (see `emulator/README.md`).

## CaccaGotchi changes to the XiaoZhi base

Kept small and marked with `CaccaGotchi` comments so upstream updates stay easy to merge:

- `firmware/main/boards/caccagotchi/qemu-epaper-1.54/` — emulator-only board
- `firmware/main/boards/waveshare/esp32-s3-epaper-1.54/custom_lcd_display.*` — SPI writes go to the emulated panel when `CONFIG_CACCAGOTCHI_QEMU=y` (no change for real hardware)
- `firmware/main/boards/common/ethernet_board.cc` — QEMU Ethernet support
- `firmware/CMakeLists.txt`, `firmware/main/{CMakeLists.txt,Kconfig.projbuild,idf_component.yml,main.cc}` — board wiring, version override and the crash-test option for the rollback test
- `firmware/main/application.{h,cc}` — `TextInvoke()`: start a conversation with a text message instead of wake word audio (the pet reacts out loud to menu actions)
- `firmware/main/audio/engines/afe_audio_engine.*`, `firmware/main/audio/wake_words/micro_wake_word.*` — our own Italian wake word "Ciao CaccaGotchi": a [microWakeWord](https://github.com/kahrendt/microWakeWord) model (`audio/wake_words/micro/`, trained with `wakeword/`, packed into the assets partition) runs on the AFE's output instead of WakeNet (`CONFIG_CACCAGOTCHI_MICRO_WAKE_WORD`; cutoff and window in menuconfig). The build still packs the WakeNet "Hi Jason" model as a fallback if ours fails to load. With it on, MultiNet's custom-command detector is replaced by a stub (`custom_wake_word_off.cc`, no MultiNet model is packed) and `firmware/CMakeLists.txt` builds TensorFlow Lite Micro with `-Os`, to save app space. `firmware/main/CMakeLists.txt` also leaves out the 4G modem, camera, USB-network and JPEG-decoding sources on our boards (none of that hardware exists, and `main` is linked whole). The same block drops the unused OLED display, and the board entries use XiaoZhi's small 1-bit built-in fonts (the pet draws with its own).
