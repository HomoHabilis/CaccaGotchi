#!/usr/bin/env python3
"""Builds train_wake_word.ipynb from the cells below and caccawake.py.

The notebook embeds caccawake.py so it runs from Colab with nothing else to
fetch from this repo. After editing caccawake.py or this file, run:

    python3 wakeword/build_notebook.py          # rewrite the notebook
    python3 wakeword/build_notebook.py --check  # fail if it is out of date
"""

import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
NB = os.path.join(HERE, "train_wake_word.ipynb")


def md(text):
    return {"cell_type": "markdown", "metadata": {}, "source": text.strip("\n")}


def code(text, form=False):
    meta = {"cellView": "form"} if form else {}
    return {"cell_type": "code", "metadata": meta, "execution_count": None, "outputs": [],
            "source": text.strip("\n")}


INTRO = """
# 💩 CaccaGotchi: train the Italian wake word

This notebook makes the wake word model for CaccaGotchi with
[microWakeWord](https://github.com/kahrendt/microWakeWord). It runs by itself
from start to finish:

1. Italian computer voices say the wake word thousands of times, in different voices and speeds.
2. They also say sound-alike phrases ("ciao", "ciao cacca", "Tamagotchi", …) and everyday Italian sentences, which must **not** wake the pet.
3. Noise, music and room echo are mixed in, so the model works in a real house.
4. The model trains on the GPU and is tested on clips it never saw.
5. You get `ciao_caccagotchi.tflite` + `ciao_caccagotchi.json` (in a `.zip`), downloaded and saved in Google Drive.

## How to run it

1. **Runtime → Change runtime type → T4 GPU → Save.**
2. **Runtime → Run all.**
3. Allow Google Drive access when asked. That's where the result is saved, and where your own recordings can go (optional, see below).
4. Wait about **1 to 1½ hours**. Keep this tab open; Colab may stop a session that nobody looks at for a long time.

### Optional, but it helps a lot: your own voice

Record yourself (and anyone else who will use the pet) saying the wake word
**about 20 times**, with a short pause between each. Use any recorder app on
your phone. Put the file(s) in Google Drive, in the folder
**`CaccaGotchi_wakeword/my_recordings`** (the notebook creates it on the first
run), then run the notebook again. Any audio format works, and one long
recording with many takes is fine: the notebook cuts it into single takes.
"""

SETTINGS = """
#@title ⚙️ Settings (the defaults are fine)
#@markdown The name the pet answers to, as it's written:
WAKE_WORD = "Ciao CaccaGotchi"  #@param {type:"string"}
#@markdown How the voices should **say** it, written the Italian way. Separate variants with `;`.
#@markdown (Italian voices read "Gotchi" as "gotki", so it's spelled "gòcci" here.)
SPELLINGS = "Ciao Caccagòcci; Ciao, Caccagòcci!; Ciao Cacca gòcci; ciao caccagòcci?"  #@param {type:"string"}
#@markdown File name for the model:
MODEL_NAME = "ciao_caccagotchi"  #@param {type:"string"}
#@markdown More words that must NOT wake the pet (optional, separated by `;`):
EXTRA_SOUND_ALIKES = ""  #@param {type:"string"}
#@markdown How many wake word clips to generate (more = better but slower):
POSITIVE_SAMPLES = 6000  #@param {type:"integer"}
#@markdown Training steps (15000 ≈ 35 min on a T4):
TRAINING_STEPS = 15000  #@param {type:"integer"}
#@markdown Allowed false wake-ups per hour of background talk, when choosing the threshold:
TARGET_FALSE_WAKES_PER_HOUR = 0.5  #@param {type:"number"}
#@markdown Also use Microsoft's free online Italian voices (more voice variety):
USE_EDGE_TTS = True  #@param {type:"boolean"}
#@markdown Save results and read your recordings from Google Drive:
USE_GOOGLE_DRIVE = True  #@param {type:"boolean"}
"""

DRIVE = """
#@title 📁 Google Drive and settings file
import json, os

DRIVE_DIR = ""
if USE_GOOGLE_DRIVE:
    try:
        from google.colab import drive
        drive.mount("/content/drive")
        DRIVE_DIR = "/content/drive/MyDrive/CaccaGotchi_wakeword"
        os.makedirs(os.path.join(DRIVE_DIR, "my_recordings"), exist_ok=True)
        recs = [f for f in os.listdir(os.path.join(DRIVE_DIR, "my_recordings")) if not f.startswith(".")]
        print(f"Drive folder: MyDrive/CaccaGotchi_wakeword ({len(recs)} file(s) in my_recordings)")
    except Exception as e:
        print("Google Drive not available, continuing without it:", e)
        DRIVE_DIR = ""
"""

INSTALL = """
#@title 📦 Install (about 2 minutes)
import subprocess, sys

def sh(cmd):
    r = subprocess.run(cmd, shell=True, text=True, capture_output=True)
    if r.returncode:
        print(r.stdout[-3000:], r.stderr[-3000:])
        raise RuntimeError(f"failed: {cmd}")

sh("pip install -q piper-tts==1.9.0 edge-tts==7.4.2 audiomentations mmap_ninja pymicro-features "
   "webrtcvad-wheels ai-edge-litert 'tensorflow>=2.18' tensorboard datasets huggingface_hub "
   "pyarrow soundfile scipy pyyaml "
   "'audio-metadata @ https://github.com/whatsnowplaying/audio-metadata/archive/d4ebb238e6a401bb1a5aaaac60c9e2b3cb30929f.zip'")
sh("which ffmpeg || (apt-get -qq update && apt-get -qq install -y ffmpeg)")

def run(step):
    \"\"\"Run one step of caccawake.py in its own process, showing its log.\"\"\"
    p = subprocess.Popen([sys.executable, "-u", "/content/caccawake.py", step, "--config", "/content/config.json"],
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1)
    for line in p.stdout:
        print(line, end="")
    if p.wait() != 0:
        raise RuntimeError(f"Step '{step}' failed: see the messages above.")

print("Installed.")
"""

CONFIG = """
#@title 📝 Write the settings
import json, os
from caccawake import DEFAULT_CONFUSABLES
split = lambda s: [x.strip() for x in s.split(";") if x.strip()]
config = {
    "wake_word": WAKE_WORD.strip(),
    "model_name": MODEL_NAME.strip() or "wake_word",
    "spellings": split(SPELLINGS) or [WAKE_WORD.strip()],
    "confusables": DEFAULT_CONFUSABLES + split(EXTRA_SOUND_ALIKES),
    "positive_samples": int(POSITIVE_SAMPLES),
    "confusable_samples": max(1000, int(POSITIVE_SAMPLES) // 2),
    "sentence_samples": max(500, int(POSITIVE_SAMPLES) // 5),
    "training_steps": int(TRAINING_STEPS),
    "target_false_accepts_per_hour": float(TARGET_FALSE_WAKES_PER_HOUR),
    "use_edge_tts": bool(USE_EDGE_TTS),
    "recordings_dir": os.path.join(DRIVE_DIR, "my_recordings") if DRIVE_DIR else "",
    "output_dir": "/content/output",
}
with open("/content/config.json", "w") as f:
    json.dump(config, f, indent=2, ensure_ascii=False)
print(json.dumps({k: v for k, v in config.items() if k != "confusables"}, indent=2, ensure_ascii=False))
print(f"+ {len(config['confusables'])} sound-alike phrases")
run("setup")
"""

SAMPLES = """
#@title 🗣️ 1. Generate the voices (10 to 20 minutes)
run("samples")

# Listen to a few (they play in the browser; nothing needs to be done here).
import glob, random
from IPython.display import Audio, display, Markdown
for title, pattern, n in [("Wake word", "positive/*.wav", 5), ("Sound-alikes (must NOT wake)", "confusable/*.wav", 3),
                          ("Your recordings", "recordings/*.wav", 2)]:
    files = sorted(glob.glob("/content/work/samples/" + pattern))
    if files:
        display(Markdown(f"**{title}**"))
        for f in random.Random(1).sample(files, min(n, len(files))):
            display(Audio(filename=f))
"""

AUGDATA = """
#@title 🌧️ 2. Download noise, music, room echo and negative examples (5 to 15 minutes)
run("augdata")
"""

FEATURES = """
#@title 🎛️ 3. Mix in the noise and compute spectrograms (10 to 20 minutes)
run("features")
"""

TRAIN = """
#@title 🧠 4. Train (about 35 minutes on a T4)
#@markdown A line appears every 500 steps. "recall" is the share of wake words it catches.
run("train")
"""

EXPORT = """
#@title 📦 5. Save the model
import os, shutil, json
run("export")
name = json.load(open("/content/config.json"))["model_name"]
out = "/content/output"
if DRIVE_DIR:
    for f in os.listdir(out):
        shutil.copy2(os.path.join(out, f), os.path.join(DRIVE_DIR, f))
    print(f"\\nSaved in Google Drive: MyDrive/CaccaGotchi_wakeword/{name}.zip")
try:
    from google.colab import files
    files.download(os.path.join(out, name + ".zip"))
except Exception as e:
    print("Download it from the Files panel on the left: output/" + name + ".zip", e)
"""

OUTRO = """
## Done 🎉

Send the `.zip` (or just the `.tflite` and `.json`) to Claude in the CaccaGotchi project. The next step is putting it in the firmware.

**If it wakes up too easily or not easily enough** on the real device,
change `probability_cutoff` in the `.json` (higher = harder to wake). No
retraining is needed for that. To make the model itself better, add your own
recordings (see the top), or raise `POSITIVE_SAMPLES` and `TRAINING_STEPS`,
then run everything again.

**If a step fails**, run **Runtime → Run all** again: finished work is kept
while the session lasts, so it picks up where it stopped.
"""


def build():
    lib = open(os.path.join(HERE, "caccawake.py")).read()
    assert "'''" not in lib, "caccawake.py must not contain triple single quotes"
    # The library goes into the notebook as a hidden cell that writes it to disk.
    write_lib = (
        "#@title (code used by the steps below: no need to open)\n"
        "LIB = r'''" + lib + "'''\n"
        "open('/content/caccawake.py', 'w').write(LIB)\n"
        "import sys, importlib\n"
        "sys.path.insert(0, '/content')\n"
        "importlib.invalidate_caches()\n"
        "print('caccawake.py ready')"
    )
    cells = [
        md(INTRO),
        code(SETTINGS, form=True),
        code(write_lib, form=True),
        code(DRIVE, form=True),
        code(INSTALL, form=True),
        code(CONFIG, form=True),
        code(SAMPLES, form=True),
        code(AUGDATA, form=True),
        code(FEATURES, form=True),
        code(TRAIN, form=True),
        code(EXPORT, form=True),
        md(OUTRO),
    ]
    for c in cells:  # notebook JSON stores source as a list of lines
        src = c["source"]
        c["source"] = [line + "\n" for line in src.split("\n")]
        c["source"][-1] = c["source"][-1].rstrip("\n")
    nb = {
        "nbformat": 4,
        "nbformat_minor": 0,
        "metadata": {
            "colab": {"provenance": [], "gpuType": "T4", "toc_visible": False},
            "kernelspec": {"name": "python3", "display_name": "Python 3"},
            "language_info": {"name": "python"},
            "accelerator": "GPU",
        },
        "cells": cells,
    }
    return json.dumps(nb, indent=1, ensure_ascii=False) + "\n"


if __name__ == "__main__":
    text = build()
    if "--check" in sys.argv:
        current = open(NB).read() if os.path.exists(NB) else ""
        if current != text:
            sys.exit("train_wake_word.ipynb is out of date: run python3 wakeword/build_notebook.py")
        print("notebook up to date")
    else:
        open(NB, "w").write(text)
        print("wrote", NB)
