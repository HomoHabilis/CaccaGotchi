# Echo cancellation: simulate, then check on the board

Since v0.6.0 `CONFIG_CACCAGOTCHI_AEC` is on by default (release, CI and
`tools/dev/build.sh`); the results below were taken with the experimental
`--aec` flag that turned it on before.

Goal: let the user talk over the pet (XiaoZhi's "realtime" listening mode),
which needs acoustic echo cancellation (AEC) of what the speaker plays.

## Why this board can do it

The ES8311 copies the data it plays into the right channel of what it
records: `esp_codec_dev` sets its REG44 to `0x58` ("ADCL + DACR") unless
`es8311_codec_cfg_t::no_dac_ref` is set, and XiaoZhi leaves it unset. XiaoZhi
reads the codec in mono, so that channel was thrown away. Reading it in stereo
gives the AFE `[microphone, playback]` from the same I2S frame: the reference
is aligned by hardware, with no software timing to get right.
`CONFIG_CACCAGOTCHI_AEC` does that (see `firmware/main/Kconfig.projbuild`).

## What runs where

| Piece | What it is |
| --- | --- |
| `emulator/aec_bench/` | ESP-IDF app: Espressif's AEC (esp-sr 2.4.7, the firmware's version), set up like `AfeAudioEngine`, run on audio stored in flash. Same binary in QEMU and on the board. |
| `make_scene.py` | Simulated scenes: the pet's voice (the firmware's own Italian prompts + espeak-ng) through a small-speaker model (no bass, sweepable soft clipping), case + room echo, codec delay, mic noise and clipping; the user saying "Ciao Caccagòcci" over it from ~1 m, and again in a quiet moment. |
| `run_bench.py` | Puts a 2-channel WAV (mic, reference) into the bench's flash, runs QEMU, reads the result back. |
| `score.py` | Echo left, echo reduction, the user's voice kept, the wake word (the project's microWakeWord model, firmware cutoff) before and after. `--recording` scores a board recording. |
| `sweep.py` | Runs the scenes in parallel and prints the table below. |

### QEMU caveats (what "simulated" means here)

- Needs Espressif QEMU **esp_develop 9.2.2 20261109** or newer: 20260417
  crashes (host segfault in `EE.FFT.CMUL.S16.ST.INCP`).
- QEMU lacks the FPU's `RECIP0.S` / `RSQRT0.S`: `main/qemu_fp_emu.c` traps
  them and computes the value (never runs on the chip).
- `main/selftest.c` checks the S3 vector FFT against plain C inside QEMU
  (agrees within 4 LSB) and the FPU seeds.
- **The AEC's `FD_LOW_COST` variant (XiaoZhi's default) does not run
  correctly in QEMU** (noise out, even with a silent reference: some int16
  vector instruction is emulated wrong). `FD_HIGH_PERF` does, so the bench and
  `CONFIG_CACCAGOTCHI_AEC_HIGH_PERF` (default y) use it.
- Cycle counts in QEMU are instruction counts (`-icount 0`), a lower bound
  on the chip's cycles.

## Results (simulated, FD_HIGH_PERF, 2026-12-08)

Pet at -6 dBFS RMS; echo at the mic -14 dBFS unless stated; user 12 dB
quieter than the echo unless stated. Before the AEC, 75% of the echo frames
and ~98% of the user's are above -40 dBFS. "Frames above -40 dBFS" is a rough proxy
for what the server's voice detector would take for the user talking.

| case | NLP | echo at mic | echo after | reduction | voice kept | echo frames > -40 dBFS after | user frames > -40 dBFS after | wake word over pet (after) | wake word quiet (after) |
|---|---|---|---|---|---|---|---|---|---|
| base (mild speaker distortion) | very aggr. (firmware) | -15.0 | -46.6 | 31.6 dB | -10 dB | 4% | 41% | no | yes |
| base | aggr. | -15.0 | -45.8 | 30.8 dB | -12 dB | 5% | 39% | no | yes |
| base | normal | -15.0 | -37.1 | 22.1 dB | -14 dB | 13% | 48% | no | yes |
| linear speaker | very aggr. | -15.3 | -47.9 | 32.6 dB | -10 dB | 3% | 41% | no | yes |
| strongly distorting speaker | very aggr. | -14.8 | -37.5 | 22.6 dB | -10 dB | 38% | 68% | no | yes |
| user 6 dB louder | very aggr. | -15.0 | -46.6 | 31.6 dB | -8 dB | 4% | 70% | no | yes |
| pet quieter (echo -23, user as loud) | very aggr. | -23.0 | -47.6 | 24.7 dB | -7 dB | 3% | 73% | no | yes |
| 4 ms codec delay | very aggr. | -15.0 | -46.5 | 31.5 dB | -10 dB | 4% | 45% | no | yes |
| loud, near clipping | very aggr. | -7.1 | -31.1 | 24.0 dB | -9 dB | 50% | 84% | no | yes |

Reading it:
- The echo drops by 22-33 dB. With a clean speaker, what is left is quiet
  enough that the user's voice clearly stands out: barge-in through the
  server should work.
- If the real speaker distorts a lot, or the mic is driven near clipping,
  a lot of echo is left (38-50% of frames above -40 dBFS): the server could
  hear the pet as "the user" and cut it off. **The board recording decides
  this** (next section).
- The wake word does not survive the AEC while the pet talks (the
  non-linear stage cuts 7-14 dB of the voice and chops it); it works as
  before when the pet is quiet. So the AEC does not help "wake word while
  speaking"; barge-in comes from the server's voice detection in realtime
  mode.

## Results on the board (V2, 2026-12-09)

Dev build `--dev --pcm --aec`, `rec 8 test` (popup, spoken digits, success
at the default volume), recording run through the bench in QEMU 20261109
(`FD_HIGH_PERF`, NLP very aggressive, same as the firmware):

- **The loopback works**: the right channel carries the playback (-19.6
  dBFS) and the echo reaches the mic 1.7 ms later (cross-correlation peak
  +41 samples at 24 kHz): causal and short, well inside the AEC's filter.
- Echo at the mic: -20.6 dBFS while playing, peaks at -1.4 dBFS (no
  sample clipped, but loud sounds come close).
- After the AEC: -52.9 dBFS, **32.3 dB of echo removed**. Frames above
  -40 dBFS: 67% before, **1% after** (the first ~0.5 s while the filter
  converges). Better than the simulated base case (4%): the real speaker
  distorts less than the model.
- So the server should not take the pet's own voice for the user; barge-in
  by talking is worth testing live (step 4 below).

### Live conversation (same build, 2026-12-09)

About 4 minutes of talking at the default volume (70), then at 100.

- **Barge-in works**: each time the user talked over a story, the pet
  stopped right away (the server's voice detection, realtime mode).
- **What the user says over the pet is recognised badly**: "Basta, dimmi
  che ore sono" became "Basta, unite ore solo" and "C'è uno di table".
  The non-linear stage cuts and chops the near voice, as simulated. Short
  phrases said once the pet stopped came through fine.
- **No false cut-off at volume 70**: a 22 s story played to the end in
  silence.
- **At volume 100, with Italian music playing in the room, false input**:
  twice the server heard "Grazie a tutti", which nobody said: once cutting
  a story short, once in silence 3.5 s after the pet stopped. The music's
  lyrics may explain it (the AEC only removes the pet's own voice), or the
  louder echo (simulation: 50% of frames above -40 dBFS near clipping).

### Volume 100 in a quiet room (2026-12-09)

- Of 8 requests for a long story, 2 were cut off with nobody talking
  (the server stopped the pet; no words came back). User interruptions
  ("Basta, che ore sono?") worked and were understood.
- `rec 8` during a story at 100, through the bench: the **mic clips**
  (1164 samples at full scale), the echo is -12.0 dBFS on average, and the
  AEC removes only **12.4 dB** (32.3 dB at 70): 55% of frames stay above
  -40 dBFS, up to -11 dBFS. A clipped echo is no longer a linear copy of
  the reference, so the filter can't cancel it.

### Cap the volume, or lower the mic gain while the pet speaks

The mic gain (`set_in_gain`, the ES8311's digital ADC scale REG16, 6 dB
steps, 30 dB here) can drop while the speaker plays: the wake word isn't
needed then, and the AEC only sees echo while it is lowered. `rec 8 test`
on the board, through the bench:

| volume, mode | mic peak | echo removed | frames > -40 dBFS after |
|---|---|---|---|
| 70, nothing | -1.4 dBFS | 32.3 dB | 1% |
| 100, nothing (story, live) | clipped | 12.4 dB | 55% |
| 100, mic -12 dB | -3.2 dBFS | 17.1 dB | 35% |
| 85 (cap) | 0.0 dBFS | 32.3 dB | 11% |
| 85 + mic -6 dB | 0.0 dBFS | **35.3 dB** | **1%** |

At 100 the speaker (or amplifier) itself distorts: without clipping the
AEC still removes only 17 dB, so a lower mic gain alone is not enough.
At 85 the echo is linear and the 6 dB drop gives the AEC headroom.

`CONFIG_CACCAGOTCHI_AEC_LOUD_*` picks the mode, default **both**: volume
capped at `CONFIG_CACCAGOTCHI_AEC_MAX_VOLUME` (85; the ES8311 curve is
0.5 dB per step) and the mic gain lowered while audible playback goes out
(`Es8311AudioCodec::DuckDb`: 0 up to volume 75, 6 dB up to 90, then 12 dB),
back 0.5 s after the last audible sample. Dev console: `aecloud
both|cap|duck|off [<dB>|auto]` switches it at runtime (RAM only; a cap
saves the capped volume). The lower mic gain also lowers the user's voice
while the pet talks: to check that talking over the pet still works.

### Live A/B, volume 85 (2026-12-09, `--dev --audio --aec`)

About 6 minutes, same script in each mode: long stories in silence, then
"Basta, che ore sono?" over a story.

| | both (cap + mic -6 dB) | cap only |
|---|---|---|
| silent stories that played to the end | 3 of 4 logged (the owner also saw 2 unexplained stops before logging started) | 3 of 5 |
| false stops identified in the log | none with a transcript | 2, each followed by "Grazie a tutti" that nobody said |
| "Basta, che ore sono?" over the pet | stopped every time; understood 2 of 3 ("basta che ho riso") | stopped every time; understood 2 of 3 ("A stagio risuono") |

- Speaker: 1 cut in the whole run (478 ms at 644.7 s): voice packets
  869 ms late over Wi-Fi during an e-paper refresh, not the AEC. CPU:
  core 0 26-31% idle while talking (5-9% with the `--pcm` recorder,
  which explains the cuts of the earlier run along with a server outage).
- Neither mode removes every false stop. "both" is the better of the two
  and stays the default. The remaining false stops come from the server's
  voice detection reacting to what is left of the echo (and turning it into
  "Grazie a tutti").

### Tried and dropped: muting the uplink unless the AFE's VAD hears a voice

While the pet spoke, chunks the AFE's WebRTC VAD (after the AEC, mode 0)
called silence were sent as silence, with 320 ms replayed when a voice
started. Live A/B at 85 in "both" mode (2026-12-09):

- The VAD fired 0.1-0.25 s into almost every answer with nobody talking (22
  openings in about 20 answers): the echo left while the AEC adapts to the
  mic gain drop. The gate let through what it was meant to block.
- Soft interruptions: with the gate, 3 of 3 stopped the pet but came out as
  "move it", "Grazie a tutti", "ah ciao"; without it, 2 of 2 were
  understood word for word. No unexplained stops in either round.
- Speaker: 4 cuts in 7 minutes, all voice packets arriving late.
- Its pre-roll (1024-byte blocks, under SPIRAM_MALLOC_ALWAYSINTERNAL) took
  internal RAM: lowest free 8.4 KB. Without it, 14.5 KB over three
  conversations (`--dev --audio --aec`).

Removed; "both" (cap at 85 + 6 dB lower mic gain while the pet speaks)
stays the setup. What the server recognises over the pet remains the weak
point: about half of the interruptions are understood word for word, though
each one stops the pet.

- CPU: `audio_input` (feed, where the AEC runs) went from 1% idle to
  11-18% of both cores during the conversation, i.e. ~25-35% of one core,
  in line with Espressif's figure. (The `--pcm` recorder's printing took
  another 13-29%: dev build only.)
- Internal RAM: lowest free 17.3 KB during conversations (20.6 KB before).
- Recordings of the mic during a real conversation were not taken.

## Cost

- CPU: Espressif's S3 figures for the AEC alone: `FD_HIGH_PERF` 8.1 ms per
  32 ms frame (25% of one core at 240 MHz), `FD_LOW_COST` 6.3 ms (20%).
  QEMU counts ~1.57 M instructions per frame for `FD_HIGH_PERF` (~6.5 ms at
  240 MHz, lower bound). The firmware runs it only during a conversation,
  when the CPU is already held at 240 MHz; never while idle listening for the
  wake word (40-80 MHz there).
- Memory (Espressif): `FD_HIGH_PERF` 20 KB internal RAM + 126 KB PSRAM
  (`FD_LOW_COST`: 31 KB + 90 KB).
- Battery: nothing extra while idle. During a conversation, ~25% more of one
  core plus Opus encoding of the mic while the pet speaks (realtime mode
  streams it): a rough estimate of 5-10% more current while talking, not
  measured. Conversations may also last longer in realtime mode.

## Checking on the board

1. Dev build with the PCM recorder (the AEC is on in every build since
   v0.6.0): `tools/dev/build.sh --dev --pcm`, then `tools/dev/flash_app.py`.
2. `tools/dev/epd_capture.py`, and at the board's console: `rec 8 test`
   (plays the prompts and records). The recording lands in
   `out/capture/pcm/` as a 2-channel 24 kHz WAV: left = mic, right = the
   reference. If the right channel is silent, the loopback is not working.
3. Run the real recording through the same AEC and score it:

   ```bash
   python3 tools/aec_sim/run_bench.py --build <aec_bench build dir> rec.wav out/rec
   python3 tools/aec_sim/score.py --recording out/rec_in16k.wav out/rec_raw.wav
   ```
4. Talk to it: with `CONFIG_CACCAGOTCHI_AEC` the listening mode is
   "realtime"; interrupt the pet by talking. Check the task stats
   (`--dev`) for the AFE task's CPU share.

Build the bench (needs ESP-IDF 6.1, the component manager fetches esp-sr):

```bash
cd emulator/aec_bench && idf.py set-target esp32s3 && idf.py build
QEMU=/path/to/qemu-system-xtensa python3 ../../tools/aec_sim/run_bench.py --build build scene.wav out/scene
```

Python needs `numpy scipy`, and for `score.py` also `ai-edge-litert
pymicro-features webrtcvad-wheels`; `make_scene.py` needs `ffmpeg` and
`espeak-ng`.
