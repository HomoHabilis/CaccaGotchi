# Emulator: check the display and updates before touching the board

The real board can't be emulated completely (no emulator has its microphone,
speaker or Wi-Fi). What we *can* check safely, with Espressif's QEMU:

| Checked in the emulator | How |
| --- | --- |
| The firmware boots without crashing | full boot of an ESP32-S3 image with 8 MB flash and PSRAM |
| What the e-paper shows | the **real** Waveshare e-paper driver runs; its SPI writes feed a model of the panel controller (`firmware/main/boards/caccagotchi/qemu-epaper-1.54/epd_qemu_panel.cc`) that is shown on QEMU's virtual screen and saved as PNG |
| How often the panel refreshes | every refresh is logged as `EPD_REFRESH type=full\|partial`, so we can catch a UI that refreshes the e-paper too often |
| Over-the-air updates | a local fake OTA server offers updates; the test checks that a good update installs, a corrupted download is rejected, and a firmware that crashes on boot is rolled back by the bootloader |
| Power cut during an assets update | the fake server stops halfway through a new assets image and the emulator is killed; at the next power-on the device must boot, notice the damaged partition, download it again and load its wake word |

Not covered: wake word, microphone and speaker, Wi-Fi provisioning, battery,
real e-paper timing and ghosting. Those need the board.

## Run it

GitHub Actions (`.github/workflows/firmware.yml`) runs on firmware, pet and
emulator changes. One job builds the emulator images, then each check runs in
its own job, side by side, and uploads screenshots and serial logs as the
`emulator-results-boot` / `-ota` / `-assets` artifacts:

- every run: board build, then boot + display check in the emulator;
- OTA update + rollback check and assets power-cut check (the long ones): on pushes to main, on releases
  (the release waits for it before publishing), and on pull requests that
  touch the update path (`ota.*`, `assets.*`, partitions, sdkconfig,
  `scripts/build.py`, the QEMU board or this folder). Add the `full-ci` label
  to a pull request to force it.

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
