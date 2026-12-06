# CaccaGotchi

A humorous "poop health" virtual pet for the **Waveshare ESP32-S3-ePaper-1.54** (200×200 B/W e-paper, ES8311 mic/speaker, RTC, Wi-Fi/BLE).

## Layout

- `firmware/` — ESP-IDF firmware, based on [XiaoZhi AI](https://github.com/78/xiaozhi-esp32) (MIT), imported unmodified at upstream commit `64fce182127080bcb7854c13206dc37a60ccd217`. Upstream already supports this board (`main/boards/waveshare/esp32-s3-epaper-1.54`).
- `pet/` — the pet itself (rules, pixel art, 200×200 screens), portable C shared by the firmware and the simulator.
- `sim/` — the pet UI compiled to WebAssembly: a phone-installable simulator at https://homohabilis.github.io/CaccaGotchi/sim/

## Upstream

XiaoZhi is MIT licensed; see `firmware/LICENSE`. To pull upstream changes later, diff against the commit above.
