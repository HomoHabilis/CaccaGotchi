# Emulator: check the display and updates before touching the board

The real board can't be emulated completely (no emulator has its microphone,
speaker or Wi-Fi). What we *can* check safely, with Espressif's QEMU:

| Checked in the emulator | How |
| --- | --- |
| The firmware boots without crashing | full boot of an ESP32-S3 image with 8 MB flash and PSRAM |
| What the e-paper shows | the **real** Waveshare e-paper driver runs; its SPI writes feed a model of the panel controller (`firmware/main/boards/caccagotchi/qemu-epaper-1.54/epd_qemu_panel.cc`) that is shown on QEMU's virtual screen and saved as PNG |
| How often the panel refreshes | every refresh is logged as `EPD_REFRESH type=full\|partial`, so we can catch a UI that refreshes the e-paper too often |
| Over-the-air updates | a local fake OTA server offers updates; the test checks that a good update installs, a corrupted download is rejected, and a firmware that crashes on boot is rolled back by the bootloader |

Not covered: wake word, microphone and speaker, Wi-Fi provisioning, battery,
real e-paper timing and ghosting. Those need the board.

## Run it

GitHub Actions runs everything on every push (`.github/workflows/firmware.yml`)
and uploads screenshots and serial logs as the `emulator-results` artifact.

Locally (Linux, ESP-IDF `release/v6.1` installed and exported):

```bash
python3 $IDF_PATH/tools/idf_tools.py install qemu-xtensa   # once
cd firmware
CACCAGOTCHI_PROJECT_VER=2.6.0 python scripts/build.py --name caccagotchi-qemu caccagotchi/qemu-epaper-1.54
cd ..
python3 emulator/qemu_test.py boot --flash firmware/build/merged-binary.bin --out out/boot
```

To watch it live in a window instead: `cd firmware && idf.py qemu --graphics monitor`.

For the OTA test, also build a newer version (`CACCAGOTCHI_PROJECT_VER=2.6.1`)
and version `2.7.0` (that version aborts at boot on purpose, see
`CONFIG_CACCAGOTCHI_QEMU_CRASH_VERSION`), then see the `ota` command in
`qemu_test.py --help` or the workflow file.
