#!/usr/bin/env bash
# JTAG debugging over the board's USB cable (ESP32-S3 built-in USB-JTAG).
#   tools/dev/debug.sh                 reset the board, stop at app_main, GDB text UI
#   tools/dev/debug.sh attach          stop the running board where it is (no reset)
#   tools/dev/debug.sh run FILE.gdb    run a GDB script unattended (batch), then let the board go
#   tools/dev/debug.sh openocd         only OpenOCD, for VS Code or another GDB on :3333
# Build with tools/dev/build.sh --dev first: light sleep drops the JTAG link.
# Quit this (and any OpenOCD) before flashing: both use the same USB device.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/env.sh" >/dev/null
cd "$CACCAGOTCHI_ROOT/firmware"

OCD_CFG="board/esp32s3-builtin.cfg"
OCD_LOG="${TMPDIR:-/tmp}/caccagotchi-openocd.log"
mode="${1:-reset}"

if [ "$mode" = openocd ]; then
    exec openocd -f "$OCD_CFG"
fi

# Reuse an OpenOCD that is already serving :3333, else start one for this session.
# Ours is stopped with its own "resume; shutdown" commands on exit: killing it
# while the chip is halted can leave the board stuck until it is replugged.
stop_ocd() {
    printf 'resume\nshutdown\n' | nc localhost 4444 >/dev/null 2>&1 || true
    for _ in $(seq 20); do kill -0 "$OCD" 2>/dev/null || return 0; sleep 0.1; done
    kill "$OCD" 2>/dev/null || true
}
if ! nc -z localhost 3333 2>/dev/null; then
    openocd -f "$OCD_CFG" >"$OCD_LOG" 2>&1 &
    OCD=$!
    trap stop_ocd EXIT INT TERM
    for _ in $(seq 50); do
        grep -q "Listening on port 3333" "$OCD_LOG" && break
        kill -0 $OCD 2>/dev/null || { cat "$OCD_LOG"; exit 1; }
        sleep 0.2
    done
fi

INIT="${TMPDIR:-/tmp}/caccagotchi-gdbinit"
{
    echo "set pagination off"
    echo "set confirm off"
    echo "target extended-remote :3333"
    # Never leave the board halted when GDB exits
    echo "define hook-quit"
    echo "  delete"
    echo "  monitor resume"
    echo "end"
    case "$mode" in
        reset|"")
            echo "monitor reset halt"
            echo "maintenance flush register-cache"
            echo "thbreak app_main"
            echo "continue" ;;
        attach)
            echo "monitor halt"
            echo "maintenance flush register-cache"
            echo "info threads" ;;
        run) ;;
        *) echo "usage: $0 [attach | run FILE.gdb | openocd]" >&2; exit 2 ;;
    esac
} > "$INIT"

if [ "$mode" = run ]; then
    script="${2:?usage: $0 run FILE.gdb}"
    # On the way out (even after an error in the script): clear breakpoints, let the board run.
    xtensa-esp32s3-elf-gdb -q -batch -x "$INIT" -x "$script" \
        -ex "delete" -ex "monitor resume" -ex "detach" build/xiaozhi.elf
    exit 0
fi
xtensa-esp32s3-elf-gdb -q -x "$INIT" "${GDB_UI:--tui}" build/xiaozhi.elf
