# CaccaGotchi QEMU emulator board

Not real hardware. This board lets the firmware run in Espressif's QEMU so the
display and over-the-air (OTA) update path can be checked before flashing the
Waveshare ESP32-S3-ePaper-1.54.

It reuses the real e-paper driver from `boards/waveshare/esp32-s3-epaper-1.54`.
Only the driver's lowest SPI writes are redirected (when
`CONFIG_CACCAGOTCHI_QEMU=y`) to `EpdQemuPanel`, a small model of the panel
controller that copies its RAM to QEMU's virtual framebuffer on every refresh
and logs `EPD_REFRESH type=full|partial ...`.

Differences from the real board: Ethernet (QEMU OpenCores MAC) instead of
Wi-Fi, a silent audio codec, no wake word audio, no battery or power latch.
The OTA URL points at `http://10.0.2.2:8070/xiaozhi/ota/`, i.e. the host
machine as seen from QEMU's user-mode network.

See `emulator/README.md` at the repository root for how to build and run it.

PSRAM: the real V2 board has octal PSRAM, but Espressif's QEMU (9.2.2) crashes
with octal PSRAM, so this emulator build uses quad PSRAM.
Flash mode is DIO for the same reason: the app asserts at startup in QEMU with
the QIO mode the real board uses (the emulated flash refuses the QE bit).
The secondary USB-Serial/JTAG console is off: its connection monitor
re-calibrates the PLL at startup, and QEMU never reports the calibration done.
The emulator's eFuse image (emulator/qemu_efuse_esp32s3.bin) sets
BLK_VERSION_MAJOR=1 so ADC calibration comes from eFuse; otherwise the startup
ADC self-calibration waits forever on hardware QEMU doesn't model.
