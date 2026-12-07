#!/usr/bin/env bash
# Build the board firmware (V2, like CI and releases).
#   tools/dev/build.sh          release configuration
#   tools/dev/build.sh --dev    + tools/dev/sdkconfig.dev (timings, screen dump, CPU stats, JTAG-friendly)
#   tools/dev/build.sh --dev --fast   rebuild only, keep the current configuration
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/env.sh"
cd "$CACCAGOTCHI_ROOT/firmware"

dev=0; fast=0
for a in "$@"; do
    case "$a" in
        --dev) dev=1 ;;
        --fast) fast=1 ;;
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
        python3 "$HERE/apply_overlay.py" apply "$HERE/sdkconfig.dev"
        idf.py reconfigure >/dev/null
        python3 "$HERE/apply_overlay.py" check "$HERE/sdkconfig.dev" || true
        idf.py build
        idf.py merge-bin >/dev/null
    fi
else
    idf.py build
    idf.py merge-bin >/dev/null
fi
idf.py size | tail -12
