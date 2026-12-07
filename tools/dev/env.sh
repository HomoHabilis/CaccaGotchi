# Source this file:  . tools/dev/env.sh
# Loads ESP-IDF (release/v6.1, as in CI) and picks the board's serial port.
IDF_PATH="${IDF_PATH:-$HOME/esp/esp-idf}"
if [ ! -f "$IDF_PATH/export.sh" ]; then
    echo "ESP-IDF not found at $IDF_PATH (set IDF_PATH)" >&2
    return 1 2>/dev/null || exit 1
fi
# ESP-IDF 6 needs Python >= 3.10; macOS's own python3 is 3.9.
if [ -d /opt/homebrew/opt/python@3.12/libexec/bin ]; then
    export PATH="/opt/homebrew/opt/python@3.12/libexec/bin:$PATH"
fi
. "$IDF_PATH/export.sh" >/dev/null || { echo "ESP-IDF export failed" >&2; return 1 2>/dev/null || exit 1; }

# The ESP32-S3's built-in USB Serial/JTAG shows up as /dev/cu.usbmodem*.
if [ -z "${ESPPORT:-}" ]; then
    ESPPORT=$(ls /dev/cu.usbmodem* 2>/dev/null | head -1 || true)
    export ESPPORT
fi
export ESPBAUD="${ESPBAUD:-921600}"
if [ -n "${BASH_SOURCE:-}" ]; then _cg_src="${BASH_SOURCE[0]}"; else eval '_cg_src="${(%):-%x}"'; fi
CACCAGOTCHI_ROOT="$(cd "$(dirname "$_cg_src")/../.." && pwd)"
unset _cg_src
export CACCAGOTCHI_ROOT
# Safety: eFuses are one-time-programmable. Nothing in tools/dev needs them,
# so block the commands that write them (and full erase, which would wipe the
# pet and Wi-Fi) in shells that source this file.
espefuse() { echo "blocked by tools/dev/env.sh: no eFuse commands on this board" >&2; return 1; }
espefuse.py() { espefuse "$@"; }
idf.py() {
    case "${1:-}" in
        efuse-*|secure-*|encrypted-flash|encrypted-app-flash|erase-flash|erase_flash)
            echo "blocked by tools/dev/env.sh: 'idf.py $1' (eFuses / full erase). Use tools/dev/flash_app.py." >&2
            return 1 ;;
    esac
    command idf.py "$@"
}

echo "ESP-IDF $(idf.py --version 2>/dev/null | tail -1)  port=${ESPPORT:-none}  repo=$CACCAGOTCHI_ROOT"
