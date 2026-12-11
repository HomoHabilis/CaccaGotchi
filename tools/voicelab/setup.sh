#!/usr/bin/env bash
# Set up the CaccaGotchi voice server on a Mac with Apple silicon (16 GB is enough).
#
#   tools/voicelab/setup.sh          # install everything, download the models (~4 GB, once)
#   tools/voicelab/setup.sh --run    # ... then start the server
#
# Afterwards, start it with:  tools/voicelab/server.sh
# Then on the pet: Stats -> Settings page -> "Server: XiaoZhi" -> PWR -> "Sì, Mac locale".
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
VENV="${VOICELAB_VENV:-$HERE/.venv}"

say() { printf '\n== %s\n' "$*"; }
die() { printf '\nError: %s\n' "$*" >&2; exit 1; }

[ "$(uname -s)" = Darwin ] || die "this needs macOS (it uses MLX and Bonjour)."
[ "$(uname -m)" = arm64 ] || die "this needs a Mac with Apple silicon (M1 or later)."
command -v dns-sd >/dev/null || die "dns-sd (Bonjour) is missing."

say "Homebrew and the Opus codec (the pet's audio format)"
command -v brew >/dev/null || die "install Homebrew first: https://brew.sh"
brew list opus >/dev/null 2>&1 || brew install opus

say "uv (Python installer)"
if ! command -v uv >/dev/null; then
    brew install uv
fi

say "Python 3.12 environment in $VENV"
[ -x "$VENV/bin/python" ] || uv venv -q -p 3.12 "$VENV"
export VIRTUAL_ENV="$VENV"
uv pip install -q parakeet-mlx mlx-lm pocket-tts aiohttp opuslib onnxruntime soundfile scipy \
    transformers huggingface_hub numpy
# Only the Silero VAD model file is used (through onnxruntime): skip its PyTorch extras.
uv pip install -q --no-deps silero-vad

say "Models (speech recognition, LLM, voices, turn detection): downloaded once"
DYLD_FALLBACK_LIBRARY_PATH=/opt/homebrew/lib "$VENV/bin/python" -I - <<'EOF'
import opuslib  # checks libopus is found
from huggingface_hub import hf_hub_download, snapshot_download
for repo in ("mlx-community/parakeet-tdt-0.6b-v3", "mlx-community/Qwen3.5-4B-MLX-4bit"):
    print("  ", repo); snapshot_download(repo)
print("   pipecat-ai/smart-turn-v3"); hf_hub_download("pipecat-ai/smart-turn-v3", "smart-turn-v3.2-cpu.onnx")
print("   Pocket TTS (Italian) and the pet's voices")
from pocket_tts import TTSModel
m = TTSModel.load_model(language="italian")
for v in ("giovanni", "javert", "cosette", "vera"):
    m.get_state_for_audio_prompt(v)
print("   done")
EOF

say "Ready"
cat <<EOF
Start the server (keep it running while you talk to the pet):
    tools/voicelab/server.sh
It answers as caccagotchi.local on this network. On the pet:
    Stats -> BOOT to the Settings page -> "Server: XiaoZhi" -> PWR -> "Sì, Mac locale"
If macOS asks whether Python may accept incoming connections, allow it.
EOF

if [ "${1:-}" = "--run" ]; then
    exec "$HERE/server.sh"
fi
