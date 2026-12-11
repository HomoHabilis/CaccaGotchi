#!/usr/bin/env bash
# Start the CaccaGotchi voice server (after setup.sh). Ctrl+C stops it.
# Options are passed to server.py, e.g. --port 8000, --no-smart-turn.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
VENV="${VOICELAB_VENV:-$HERE/.venv}"
[ -x "$VENV/bin/python" ] || { echo "Run tools/voicelab/setup.sh first." >&2; exit 1; }
cd "$HERE"
exec "$VENV/bin/python" server.py "$@"
