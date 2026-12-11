#!/usr/bin/env bash
# Give the pet your own voice: the "User" voice (Settings > Voce, or "parla con la mia voce").
#
#   tools/voicelab/clone_voice.sh ~/Downloads/my-voice.m4a
#
# The recording: 10-20 s of one person speaking Italian, close to the mic, in a quiet room, in
# the tone the pet should have (the clone copies timbre, pace and mood). Only a voice you have
# the right to use: yours, or someone who agrees. Any format macOS reads (m4a, wav, mp3...).
#
# It stays on this Mac: copied to tools/voicelab/voices/user.wav, which git ignores.
# Needs Kyutai's voice-cloning weights, gated on Hugging Face (once): accept the terms at
# https://huggingface.co/kyutai/pocket-tts, then log in: tools/voicelab/.venv/bin/hf auth login
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
VENV="${VOICELAB_VENV:-$HERE/.venv}"
SRC="${1:-}"
OUT="$HERE/voices/user.wav"

die() { printf '\nError: %s\n' "$*" >&2; exit 1; }
[ -n "$SRC" ] || die "give the recording: tools/voicelab/clone_voice.sh <file>"
[ -f "$SRC" ] || die "no such file: $SRC"
[ -x "$VENV/bin/python" ] || die "run tools/voicelab/setup.sh first."

echo "== Converting to 24 kHz mono"
mkdir -p "$HERE/voices"
afconvert -f WAVE -d LEI16@24000 -c 1 "$SRC" "$OUT.new" || die "macOS can't read $SRC"
SECS=$(afinfo "$OUT.new" | awk '/estimated duration/ {print int($3)}')
if [ "${SECS:-0}" -lt 5 ]; then rm -f "$OUT.new"; die "only ${SECS}s: record 10-20 s."; fi
[ "$SECS" -gt 30 ] && echo "   ${SECS}s: only the first 30 s are used."

echo "== Checking access to the voice-cloning weights, cloning, making a sample"
cd "$HERE"
if ! "$VENV/bin/python" - "$OUT.new" <<'EOF'
import sys, numpy as np, soundfile as sf
from huggingface_hub import hf_hub_download
from huggingface_hub.utils import GatedRepoError, HfHubHTTPError
try:
    hf_hub_download("kyutai/pocket-tts", "languages/italian/model.safetensors",
                    revision="3e82814a68665eec246ff649b14c71331f955c06")
except (GatedRepoError, HfHubHTTPError) as e:
    print("\n   No access to kyutai/pocket-tts (the cloning weights):", type(e).__name__)
    print("   1. Accept the terms at https://huggingface.co/kyutai/pocket-tts (with your account)")
    print("   2. Log in on this Mac:  tools/voicelab/.venv/bin/hf auth login")
    sys.exit(1)
from pocket_tts import TTSModel
m = TTSModel.load_model(language="italian")
state = m.get_state_for_audio_prompt(sys.argv[1])
audio = np.concatenate([c.squeeze().numpy() for c in m.generate_audio_stream(
    state, "Ciao! Questa è la mia nuova voce. Ti piace? Adesso giochiamo insieme!")])
import os
os.makedirs("results/voices", exist_ok=True)
sf.write("results/voices/user_sample.wav", audio, m.sample_rate)
print("   sample: tools/voicelab/results/voices/user_sample.wav")
EOF
then
    rm -f "$OUT.new"; exit 1
fi
mv "$OUT.new" "$OUT"
afplay "$HERE/results/voices/user_sample.wav" 2>/dev/null || true

cat <<EOF

== Done: the "User" voice is $OUT
Restart the server so it loads it (Ctrl+C, then tools/voicelab/server.sh).
On the pet: Settings > Voce > User, or say "parla con la mia voce".
To change it, run this script again with another recording; to remove it, delete that file.
EOF
