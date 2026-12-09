# Developing on the board (macOS)

Everything goes over the board's one USB-C cable: the ESP32-S3's built-in
USB Serial/JTAG gives the serial log, flashing **and** JTAG debugging, with no
extra probe. It shows up as `/dev/cu.usbmodem*`.

## One-time setup

```bash
brew install cmake ninja dfu-util ccache libusb python@3.12 clang-format
mkdir -p ~/esp && cd ~/esp
git clone -b release/v6.1 --recursive --shallow-submodules --depth 1 https://github.com/espressif/esp-idf.git
cd esp-idf
PATH="/opt/homebrew/opt/python@3.12/libexec/bin:$PATH" ./install.sh esp32s3
PATH="/opt/homebrew/opt/python@3.12/libexec/bin:$PATH" python3 tools/idf_tools.py install qemu-xtensa
```

Then in every new terminal: `. tools/dev/env.sh` (loads ESP-IDF, sets `ESPPORT`).

## Build, flash, watch

| Command | What it does |
| --- | --- |
| `tools/dev/build.sh` | release build, same as CI (V2, en-US + pet in Italian) |
| `tools/dev/build.sh --dev` | + [`sdkconfig.dev`](sdkconfig.dev): refresh timings, screen dump, CPU stats, no light sleep, crash halts for GDB |
| `tools/dev/build.sh --dev --power` | + [`sdkconfig.power`](sdkconfig.power): release power settings plus a `POWER` trace every 10 s (see Battery below) |
| `tools/dev/build.sh --dev --pcm` | + [`sdkconfig.pcm`](sdkconfig.pcm): record what the speaker is sent, as WAV files (combines with `--power`/`--audio`) |
| `tools/dev/build.sh --dev --fast` | rebuild after a code change, keep the configuration |
| `tools/dev/build.sh --battery` | release configuration + [`sdkconfig.battery`](sdkconfig.battery): the battery test recorder and the dev console only (see [`tools/battery/`](../battery/README.md)) |
| `tools/dev/flash_app.py` | **flash safely**: app + assets only, into the slot the board boots now. Never writes NVS (Wi-Fi, pet) or otadata. Backs up the whole flash first (once a day) to `~/caccagotchi-backups/` |
| `tools/dev/flash_app.py --no-assets` | app only |
| `tools/dev/flash_app.py --restore <backup.bin>` | put the board back exactly as it was in that backup |
| `cd firmware && idf.py monitor` | serial monitor (Ctrl+] to quit), backtraces decoded |
| `tools/dev/epd_capture.py` | monitor that also saves every screen as PNG and shows it live at http://localhost:8001 |

Don't use `idf.py flash` on your own board: it also rewrites otadata (forcing
`ota_0`, possibly an older app than the one running) and, with
`idf.py erase-flash`, everything. Dev builds report version **99.0.0**, so the
board's own updater never replaces them with the published release; go back to
a release with `flash_app.py --restore` or the install page.

If flashing can't find the board (e.g. it's in deep sleep): hold **BOOT**,
press **RESET** (or plug in), release BOOT, flash, then press RESET.

## Screen graphics

With a `--dev` build, every e-paper refresh prints the exact 1-bit frame the
panel received (`EPD_FRAME …`) and its timings (`EPD_REFRESH … draw_us spi_us busy_us`).
`tools/dev/epd_capture.py` turns them into `out/capture/screens/frame_NNNNN.png`,
`refresh.csv`, and the live page. Use `--scale 3` for bigger PNGs, `--save-log run.txt`
to keep the raw log and `--log run.txt` to replay it later.

Without the board: the web simulator (`sim/`) runs the same pet code, and the
QEMU emulator (`emulator/`) runs the real firmware and e-paper driver.

## Timings

- `EPD_REFRESH` lines: per refresh, the time to convert LVGL's frame (`draw_us`),
  to send 5000 bytes over SPI (`spi_us`), and the panel's BUSY time (`busy_us`, the
  physical refresh, ~0.3 s partial).
- Every 5 s (`CONFIG_CACCAGOTCHI_DEV_TASK_STATS`): each FreeRTOS task's share of
  CPU over the period, and the free heap. Look for the audio, `opus`, wake-word and
  `taskLVGL` tasks.
- Precise timing of your own code: `esp_timer_get_time()` (µs) around it, and
  `ESP_LOGI` the difference.

## JTAG debugging (breakpoints, stepping, variables)

```bash
tools/dev/build.sh --dev && tools/dev/flash_app.py
tools/dev/debug.sh            # OpenOCD + GDB text UI, stops at app_main
```

Other modes: `debug.sh attach` stops the running board where it is (no
reset), `debug.sh run my.gdb` runs a GDB script unattended and then lets the
board go.

Variables: the firmware is built with `-Os`, so some arguments and locals
show as `<optimized out>`. Break a few lines into a function rather than on
its first line, or put `#pragma GCC optimize("Og")` at the top of the one file
you are debugging (a whole-firmware `-Og` build doesn't fit the project's
stack-frame limit).

If the board stops responding after a debug session (no log, esptool
"No serial data received", OpenOCD "libusb ... failed"), the chip was left
halted by its debug unit: unplug it and plug it back in. Flash is not affected.

Useful GDB commands: `b pet_display.cc:120`, `c`, `n`/`s`, `bt`, `p var`,
`info threads`, `thread N`, `mon reset halt`. Up to 2 hardware breakpoints
in flash code. `tools/dev/debug.sh openocd` runs only OpenOCD, to attach from
VS Code (ESP-IDF extension) or another GDB on `localhost:3333`.

The serial log keeps working over the same cable while you debug. Light sleep
(`CONFIG_PM_ENABLE`) would drop the JTAG connection, so the `--dev` overlay
turns it off: measure battery use with a release build.

## Electrical signals

The firmware can't see its own wires. For SPI to the e-paper (SCK 12, MOSI 13,
CS 11, DC 10, BUSY 8, RST 9), I2S audio (MCLK 14, BCLK 15, WS 38, DIN 16,
DOUT 45) or I2C to the codec (SDA 47, SCL 48), use a logic analyzer (any cheap
24 MHz 8-channel one with PulseView/sigrok, `brew install --cask pulseview`, or a
Saleae) on the board's test points or header. Set PulseView's SPI decoder
to mode 0, MSB first, CS active low.

## Voice cuts: profiling the AI's speech

```bash
tools/dev/build.sh --dev --audio && tools/dev/flash_app.py
tools/dev/epd_capture.py --say "Raccontami una storia" --say-after 25 --say-every 45
```

- `--say` makes the pet talk with no microphone (dev console `say <text>`,
  the same path as the menu's spoken reactions). Type `say …`, `tasks`,
  `state` or `prio <task> <n>` while the capture runs.
- The `--audio` profile keeps the release power settings (CPU slows down when
  idle), turns the screen dump off, and logs:
  - `AUDIO_CUT`: every time the speaker ran out of audio, with the decode
    queue, the longest recent gap between voice packets, how much of the cut
    an e-paper refresh overlapped, Wi-Fi power save and CPU MHz, and a guess
    at the cause;
  - `AUDIO_STAT` once a second while audio plays.
  `out/capture/screens/audio_cuts.csv`, `audio_stats.csv` and `udp_loss.csv`
  (voice packets that never arrived, per answer) collect them.
- To compare the local Wi-Fi hop with the Internet path during a run, ping the
  board's IP and the server from the Mac at the same time.

## Battery: estimating consumption without a battery

With the battery installed, the real measure is `tools/battery/battery_test.py`
(see `tools/battery/README.md`): voltage recorded on the board, on battery,
with a fixed scenario, compared with earlier runs. The tools below explain
*why* a figure changed (light sleep, wake-ups, who keeps the CPU awake).

```bash
tools/dev/build.sh --dev --power && tools/dev/flash_app.py --no-assets
tools/dev/epd_capture.py --netlog 5555 --save-log out/capture/power.log --at "150:wake off 120" --at "330:power"
tools/dev/power_model.py out/capture/power.log
```

- The `--power` profile keeps the release power settings (light sleep,
  slower CPU when idle) and every 10 s logs a `POWER` line: time spent in
  light sleep / slow CPU / fast CPU (from the power-management profiler),
  wake-ups, microphone, speaker, amplifier, Wi-Fi power save and e-paper
  refreshes. A crash reboots instead of halting.
- `power_model.py` turns those lines into an estimated current per state
  (wake word on/off). The per-part currents at its top are datasheet
  estimates: adjust them once you can measure the real board.
- With the wake word off the chip light-sleeps and USB drops. `wake off N`
  (dev console) turns it off for N seconds only, so the board comes back on
  its own; `epd_capture.py` reopens the port when the log has been silent for
  15 s. The last 48 `POWER` lines stay in RAM: `power` prints them, covering
  the time USB was down. `pmlocks` shows which power locks keep the CPU fast.
- `wk_*` in each `POWER` line counts what ended each light sleep: an
  esp_timer, a task's delay or timeout running out (`task`), Wi-Fi, or a
  button (`gpio`). `timers` lists every esp_timer with how often it fired;
  `tasks` shows each task's CPU share over 5 s (`cpu_pm`, per mille of one
  core).
- `--netlog 5555` also receives the log over Wi-Fi (the board sends each
  line by UDP once the capture tells it where; RAM only, gone after a reset).
  The log then keeps coming while USB is down in light sleep. Each line costs
  a Wi-Fi packet, so the figures read a little high while it is on. Allow
  incoming UDP for Python if the macOS firewall asks.

## Auto listening: doze and resume

```bash
tools/dev/epd_capture.py --netlog 5555 --save-log out/capture/doze.log \
  --at "14:usbpower off" --at "15:wake doze" --at "20:later 255 button pwr" --at "370:crash" --at "380:power"
```

- Release and plain `--dev` builds stay awake while a computer is connected
  (a board found asleep is reached within a minute), so flashing just works.
  `--power` builds keep light sleep over USB so the figures match a battery:
  then the USB port is gone while the board sleeps, and `flash_app.py` waits
  for it (up to 90 s). If it never shows up, unplug and plug it back in, or
  hold BOOT while plugging in (ROM download mode, never sleeps). Once a flash
  has started the board can't sleep. OTA updates are not affected: the device
  is busy while upgrading, so it runs at full speed and no idle power
  setting applies.
- On USB power the device never dozes, and the computer counts as USB power:
  `usbpower off` makes it behave as on battery for this boot (`usbpower on`
  as on a charger, `usbpower auto` detects again). The board logs
  `USB power: yes|no (...)` whenever its estimate changes.
- `wake doze` switches the listening setting to auto for this boot (RAM
  only, the saved setting is untouched). For a quick test build with a
  shorter idle time: `CONFIG_CACCAGOTCHI_AUTO_DOZE_MIN=2`.
- While dozing, Wi-Fi is off, so neither USB (light sleep) nor the Wi-Fi log
  reach the Mac. `later <s> <command>` runs a command on the board after a
  delay, e.g. `button boot|pwr` (a click, sent through the same code as the
  real buttons).
- `epd_capture.py` keeps the Mac and its display awake while it runs
  (`caffeinate`), so a sleeping Mac doesn't cut long tests short.
- Commands also go over Wi-Fi: once `--netlog` is set up, `epd_capture.py`
  sends them by UDP when USB has been quiet for 5 s.
- Black box: every log line is also kept in RTC memory (last 3 KB), along
  with the reason and backtrace of an abort, a failed `ESP_ERROR_CHECK` or a
  CPU exception. It survives a crash reboot (not a power cut); `crash` prints
  the reset reason and that log. `DEV_BOOT reset_reason=…` is logged at boot.
  Decode backtraces with
  `xtensa-esp32s3-elf-addr2line -pfiaC -e firmware/build/xiaozhi.elf <addr>…`.

## Update check while running

Besides the check at power on, the firmware manifest is checked again every
24 hours (`CONFIG_CACCAGOTCHI_UPDATE_CHECK_HOURS`; one hour after a failed
check), by day (not 22-7), while idle, 2 minutes after the last button. A
dozing device turns Wi-Fi on for it. `update` (dev console) runs it now; look
for `Periodic update check` and `Update check done, next in … min`.

Development builds (`--dev`, `--battery`: version 99.0.0) are never replaced
by a release, and don't download a release's assets either: they bring their
own (`flash_app.py`), which a release's could not match, and a download in the
middle of a battery test would skew it. The check itself still runs, as in
release, so its small cost stays in the measurements.

## Speaker audio: what the firmware actually played

```bash
tools/dev/build.sh --dev --power --pcm && tools/dev/flash_app.py --no-assets
tools/dev/epd_capture.py --say "Ciao, come stai?"
```

With `--pcm`, the first 2 s sent to the speaker after each silence are kept in
PSRAM and printed as `PCM` lines; `epd_capture.py` saves each one to
`out/capture/pcm/pcm_NNN_t<ms>.wav`. Compare with a phone recording of the
speaker: noise in the WAV came from the server or the decoder; noise only in
the recording comes from the codec, its clock or the amplifier. (A noisy
burst at the start of answers turned out to be the AI saying "Zzz...".)

The board can also record itself: `rec 7 test` (dev console) records the
microphone for 7 s while playing the same sounds every time (popup, spoken
digits, success), so builds can be compared sample for sample, e.g.
`--at "40:rec 7 test"`. Printing over USB is slow (~12 KB/s: about 40 s for
7 s of audio); `rec` refuses while a recording is still printing. Loud
playback clips the microphone, so compare quiet passages and word ends.
This is how the crystal audio clock was checked against the PLL: no clicks,
same hiss and spectrum.

eFuses: `env.sh` blocks `espefuse` and `idf.py efuse-*/secure-*/erase-flash`,
and `build.sh` refuses any configuration that enables secure boot or flash
encryption (they burn eFuses on first boot). Nothing in these tools writes
eFuses or the bootloader.
