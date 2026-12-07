#!/bin/bash
# CaccaGotchi wake word: train on your own Mac (Apple Silicon) instead of Colab.
#
#   curl -fsSL https://raw.githubusercontent.com/HomoHabilis/CaccaGotchi/main/wakeword/train_local.sh -o train_local.sh
#   bash train_local.sh
#
# Everything lives in ~/CaccaGotchi_wakeword (delete that folder to remove it
# all). Nothing is installed system-wide except `uv` (a Python installer, in
# ~/.local/bin). Run it again to resume after an interruption.
# Settings: edit ~/CaccaGotchi_wakeword/config.json (created on the first run).
set -euo pipefail

BRANCH="${CACCAWAKE_BRANCH:-main}"
RAW="${CACCAWAKE_RAW:-https://raw.githubusercontent.com/HomoHabilis/CaccaGotchi/$BRANCH/wakeword}"
DIR="$HOME/CaccaGotchi_wakeword"
mkdir -p "$DIR/my_recordings"
cd "$DIR"

say() { printf '\n\033[1m== %s\033[0m\n' "$*"; }

say "Keeping the Mac awake while this runs"
caffeinate -dims -w $$ &

if ! command -v uv >/dev/null 2>&1; then
  say "Installing uv (Python installer)"
  curl -LsSf https://astral.sh/uv/install.sh | sh
fi
export PATH="$HOME/.local/bin:$PATH"

say "Python and libraries (first run: a few minutes)"
[ -d venv ] || uv venv -q -p 3.12 venv
# shellcheck disable=SC1091
. venv/bin/activate
[ -n "${CACCAWAKE_SKIP_INSTALL:-}" ] || uv pip install -q piper-tts==1.9.0 edge-tts==7.4.2 audiomentations mmap_ninja pymicro-features \
  webrtcvad-wheels ai-edge-litert "tensorflow>=2.18" tensorboard datasets huggingface_hub \
  pyarrow soundfile scipy pyyaml imageio-ffmpeg \
  "audio-metadata @ https://github.com/whatsnowplaying/audio-metadata/archive/d4ebb238e6a401bb1a5aaaac60c9e2b3cb30929f.zip"
curl -fsSL "$RAW/caccawake.py" -o caccawake.py

# Your recordings: Google Drive for desktop's folder if it's there, else ~/CaccaGotchi_wakeword/my_recordings
REC="$DIR/my_recordings"
for d in "$HOME"/Library/CloudStorage/GoogleDrive-*/"My Drive"/CaccaGotchi_wakeword/my_recordings; do
  [ -d "$d" ] && REC="$d"
done
count=$(find "$REC" -type f ! -name '.*' | wc -l | tr -d ' ')
if [ "$count" = "0" ]; then
  echo
  echo "No recordings found in: $REC (opening it in Finder)"
  echo "Put your recording(s) there (e.g. download CiaoCaccaGotchi*.m4a from Google Drive),"
  printf "then press Enter. Or just press Enter to train without them: "
  open "$REC" 2>/dev/null || true
  read -r _ || true
  echo
  count=$(find "$REC" -type f ! -name '.*' | wc -l | tr -d ' ')
fi
echo "Recordings: $count file(s) in $REC"

if [ ! -f config.json ]; then
  python - "$DIR" <<'EOF'
import json, sys
d = sys.argv[1]
json.dump({"output_dir": d + "/output"}, open(d + "/config.json", "w"), indent=2)
EOF
fi
# The recordings folder can change between runs; keep it current.
python - "$DIR" "$REC" <<'EOF'
import json, sys
d, rec = sys.argv[1], sys.argv[2]
c = json.load(open(d + "/config.json"))
c["recordings_dir"] = rec
json.dump(c, open(d + "/config.json", "w"), indent=2, ensure_ascii=False)
EOF

export CACCAWAKE_WORK="$DIR/work" CACCAWAKE_MWW="$DIR/microWakeWord"
for step in setup samples augdata features train export; do
  say "Step: $step"
  python -u caccawake.py "$step" --config config.json
done

say "Done. Your model is in $DIR/output"
open "$DIR/output" 2>/dev/null || true
