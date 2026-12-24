# Simulator

The pet UI from `pet/` compiled to WebAssembly, in a page that looks like the
device and installs on a phone as an app (PWA). It runs the same C code as the
firmware, and draws the screen with the same black/white rule as the board's
e-paper driver.

Live at https://homohabilis.github.io/CaccaGotchi/sim/ once merged to main
(`.github/workflows/pages.yml` builds and publishes it). Every other branch
gets its own preview at `.../CaccaGotchi/preview/<branch>/sim/` (slashes in
the branch name become dashes) a few minutes after each push. On Android, open it
in Chrome and choose "Add to Home screen" / "Install app".

- Tap **BOOT** for the next item, hold it for back. Tap **PWR** to choose.
  On the home screen, holding BOOT talks to the assistant (on the device).
  Keyboard: left arrow or B, right arrow or P.
- **Developer tools** under the device: fast-forward time, call actions the
  way voice/MCP tools would, cheats (needs potty, sick, floor poops), the AI's
  emotions and the talking mouth, the Wi-Fi setup screens, no Wi-Fi, dozing, battery level, switching off, the gift card,
  and the live `get_status` and `get_diary` JSON.
- **Wake word test**: tap "Start listening" and say "Ciao CaccaGotchi". The
  firmware's own detector (`firmware/main/audio/wake_words/micro_wake_word.cc`,
  compiled unchanged with TensorFlow Lite Micro) and the same model listen to
  the phone's microphone; a detection lights up the device and beeps. The
  lower bar is the model's score, the red line the cutoff (adjustable, the
  firmware default is 97%). Unlike the board there is no echo cancellation.
- The pet is saved in the browser (localStorage), including fast-forwarded time.
  Closing the page is like switching the device off: the pet's time stops
  meanwhile. Holding PWR switches it off, tapping PWR on again.

## Build locally

```sh
git clone --depth 1 --branch v9.5.0 https://github.com/lvgl/lvgl.git /tmp/lvgl
# emsdk 7.0.3 activated
# optional, for the wake word test (versions as in .github/workflows/pages.yml):
git clone --depth 1 --branch v1.4.4 https://github.com/espressif/esp-tflite-micro.git /tmp/tflm
git clone --depth 1 --branch v1.2.3 https://github.com/esphome-libs/esp-micro-speech-features.git /tmp/msf
emcmake cmake -S sim -B build-web -DLVGL_DIR=/tmp/lvgl -DTFLM_DIR=/tmp/tflm -DMSF_DIR=/tmp/msf -DCMAKE_BUILD_TYPE=Release
cmake --build build-web -j          # writes sim/web/caccagotchi.{js,wasm} (+ mww.{js,wasm}, model)
python3 -m http.server -d sim/web 8000
```

A native build (`cmake -S sim -B build-native -DLVGL_DIR=...`) gives a
headless runner for CI: `./caccagotchi out.pbm "hhpbp"` presses buttons
(b/p click, B/P hold, h = skip an hour; the full list is at the top of
`sim_main.c`) and saves the screen. `SIM_SAVES=<prefix>` keeps the saves in
files, to try a restart. With the wake
word libraries it also builds `mww_sim model.tflite audio.raw` (16 kHz mono
s16le), which runs the detector over a recording and prints the detections.
