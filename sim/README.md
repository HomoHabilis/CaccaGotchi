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
  way voice/MCP tools would, cheats (needs potty, sick, floor poops), and the
  live `get_status` JSON.
- The pet is saved in the browser (localStorage), including fast-forwarded time.

## Build locally

```sh
git clone --depth 1 --branch v9.5.0 https://github.com/lvgl/lvgl.git /tmp/lvgl
# emsdk 7.0.3 activated
emcmake cmake -S sim -B build-web -DLVGL_DIR=/tmp/lvgl -DCMAKE_BUILD_TYPE=Release
cmake --build build-web -j          # writes sim/web/caccagotchi.{js,wasm}
python3 -m http.server -d sim/web 8000
```

A native build (`cmake -S sim -B build-native -DLVGL_DIR=...`) gives a
headless runner for CI: `./caccagotchi out.pbm "hhpbp"` presses buttons
(b/p click, B/P hold, h = skip an hour) and saves the screen.
