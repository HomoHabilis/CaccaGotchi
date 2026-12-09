#!/usr/bin/env bash
# Build the board firmware (V2, like CI and releases).
#   tools/dev/build.sh          release configuration
#   tools/dev/build.sh --dev    + tools/dev/sdkconfig.dev (timings, screen dump, CPU stats, JTAG-friendly)
#   tools/dev/build.sh --dev --audio  + tools/dev/sdkconfig.audio (voice-cut tracing, no screen dump)
#   tools/dev/build.sh --dev --power  + tools/dev/sdkconfig.power (battery: power trace, release power settings)
#   tools/dev/build.sh --dev --pcm    + tools/dev/sdkconfig.pcm (record what the speaker is sent; combines)
#   tools/dev/build.sh --dev --fast   rebuild only, keep the current configuration
#   tools/dev/build.sh --battery      release + tools/dev/sdkconfig.battery (battery test, tools/battery/)
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/env.sh"
cd "$CACCAGOTCHI_ROOT/firmware"

dev=0; fast=0; audio=0; power=0; pcm=0; battery=0
for a in "$@"; do
    case "$a" in
        --dev) dev=1 ;;
        --fast) fast=1 ;;
        --audio) audio=1; dev=1 ;;
        --power) power=1; dev=1 ;;
        --pcm) pcm=1; dev=1 ;;
        --battery) battery=1; dev=1 ;;
        *) echo "unknown option $a" >&2; exit 2 ;;
    esac
done

# Dev builds report a version above any release, so the board's own updater
# (CONFIG_CACCAGOTCHI_OWN_UPDATES) never replaces them with the published one.
if [ "$dev" = 1 ]; then
    export CACCAGOTCHI_PROJECT_VER="${CACCAGOTCHI_PROJECT_VER:-99.0.0}"
fi

if [ "$fast" = 0 ]; then
    # Same command as .github/workflows/firmware.yml
    python scripts/build.py --language en-US --wake-word wn9_hijason_tts2 \
        --name esp32-s3-epaper-1.54-v2 waveshare/esp32-s3-epaper-1.54
    if [ "$dev" = 1 ]; then
        # Overlay: drop the keys we set, append ours, let Kconfig resolve the rest.
        overlays=("$HERE/sdkconfig.dev")
        # The battery test measures the release configuration: no dev overlay.
        [ "$battery" = 1 ] && overlays=("$HERE/sdkconfig.battery")
        [ "$audio" = 1 ] && overlays+=("$HERE/sdkconfig.audio")
        [ "$power" = 1 ] && overlays+=("$HERE/sdkconfig.power")
        [ "$pcm" = 1 ] && overlays+=("$HERE/sdkconfig.pcm")
        for o in "${overlays[@]}"; do python3 "$HERE/apply_overlay.py" apply "$o"; done
        idf.py reconfigure >/dev/null
        python3 "$HERE/apply_overlay.py" check "${overlays[@]}" || true
        idf.py build
        idf.py merge-bin >/dev/null
    fi
else
    # New Kconfig options are only picked up by a reconfigure
    if [ main/Kconfig.projbuild -nt sdkconfig ]; then idf.py reconfigure >/dev/null; fi
    idf.py build
    idf.py merge-bin >/dev/null
fi
# Safety: secure boot or flash encryption would make the bootloader burn eFuses
# (one-time) on first boot. Never let such a configuration out of a dev build.
if grep -qE '^CONFIG_(SECURE_BOOT|SECURE_FLASH_ENC_ENABLED|SECURE_BOOT_V[12]_ENABLED)=y' sdkconfig; then
    echo "REFUSED: sdkconfig enables secure boot / flash encryption (burns eFuses). Not flashing this." >&2
    rm -f build/xiaozhi.bin build/merged-binary.bin
    exit 1
fi
idf.py size | tail -12
