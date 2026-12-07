# Wake word ("Ciao CaccaGotchi")

A custom Italian wake word model for [microWakeWord](https://github.com/kahrendt/microWakeWord),
trained in Google Colab with no setup.

[![Open in Colab](https://colab.research.google.com/assets/colab-badge.svg)](https://colab.research.google.com/github/HomoHabilis/CaccaGotchi/blob/main/wakeword/train_wake_word.ipynb)

1. Open the notebook with the badge above (a free T4 GPU is enough).
2. **Runtime → Run all**, allow Google Drive, wait about 1 to 1½ hours.
3. You get `ciao_caccagotchi.tflite` + `ciao_caccagotchi.json` (zipped), downloaded
   and also saved in `MyDrive/CaccaGotchi_wakeword/`.

### Or on a Mac (Apple Silicon)

Same result, no Colab. In Terminal:

```sh
curl -fsSL https://raw.githubusercontent.com/HomoHabilis/CaccaGotchi/main/wakeword/train_local.sh -o train_local.sh
bash train_local.sh
```

It installs everything into `~/CaccaGotchi_wakeword` (Python via `uv`, no Xcode
or Homebrew needed), keeps the Mac awake, and puts the model in
`~/CaccaGotchi_wakeword/output`. Recordings are read from Google Drive for
desktop's `CaccaGotchi_wakeword/my_recordings` if it's installed, otherwise
from `~/CaccaGotchi_wakeword/my_recordings`. Settings: `~/CaccaGotchi_wakeword/config.json`.
Run it again to resume after an interruption.

Optional: put recordings of real people saying the wake word in
`MyDrive/CaccaGotchi_wakeword/my_recordings/` and run it again. About 20 takes
per person, any audio format; one long file with pauses between takes is fine.

## What it does

- **Voices:** every Italian Piper voice, the 904-speaker English LibriTTS Piper
  voice fed with *Italian* phonemes (for speaker variety), and Microsoft's
  online Italian and multilingual voices (edge-tts, skipped if unavailable).
  Speed, pitch and voice noise vary per clip.
- **Spelling:** Italian TTS reads "Gotchi" as "gotki", so the voices are given
  "Caccagòcci" and a few variants (setting `SPELLINGS`).
- **Negatives:** kahrendt's pre-computed speech/noise features, plus Italian
  sound-alikes ("ciao", "ciao cacca", "Tamagotchi", "gocce", …) and everyday
  Italian sentences, so normal conversation doesn't wake the pet.
- **Augmentation:** AudioSet noise, FMA music, MIT room echoes, EQ, pitch and gain.
- **Model:** microWakeWord mixednet (~60 KB, int8, streaming), with the window
  sized from the generated clips (1.3–2 s).
- **Threshold:** picked from the streaming test of the quantized model: the
  highest cutoff that keeps false wakes under the target (0.5 per hour of
  background talk) without missing noticeably more wake words.
- **Free Colab fits:** each step runs in its own process (no "restart
  session"), and the long evaluation audio is trimmed to what fits in RAM.

## Files

- `train_wake_word.ipynb`: the Colab notebook (generated, don't edit by hand)
- `caccawake.py`: all the steps (`setup`, `samples`, `augdata`, `features`, `train`, `export`)
- `train_local.sh`: the same steps on a Mac, from Terminal
- `build_notebook.py`: rebuilds the notebook from `caccawake.py`; `--check` verifies it is current

Data used for augmentation and negatives has mixed licenses, so treat the
trained model as for personal, non-commercial use (same as upstream microWakeWord).
