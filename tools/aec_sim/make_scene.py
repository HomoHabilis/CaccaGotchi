#!/usr/bin/env python3
"""Simulated CaccaGotchi audio scenes for the echo canceller bench.

Writes a 2-channel 16 kHz WAV: left = what the microphone hears, right = the
playback reference (exactly what the ES8311 loops back digitally when its
REG44 = 0x58, which esp_codec_dev sets by default), plus the clean near-end
voice (for scoring) and a JSON of where things are.

Echo path, from the board's parts (ES8311 codec, small 8-ohm speaker in a
~5 cm plastic case, microphone a few cm away on the same PCB):
  reference -> codec delay (DAC + ADC filters, ~1 ms, not in the loopback)
            -> small speaker: no bass (2nd-order high-pass), soft clipping
               (sweepable: the part a linear echo canceller can't undo)
            -> case resonance + room reverb
            -> microphone gain, noise, ADC clipping at full scale.
The user's voice comes from ~1 m: quieter than the echo, with room reverb.

Pet voice: the firmware's own Italian prompts (same OGG files the board
plays) plus espeak-ng sentences. User voice: espeak-ng with another voice.
"""
import argparse, json, os, subprocess, tempfile
from pathlib import Path

import numpy as np
from scipy.io import wavfile
from scipy.signal import butter, lfilter, resample_poly

SR = 16000
REPO = Path(__file__).resolve().parents[2]
OGG_DIR = REPO / "firmware" / "main" / "assets" / "locales" / "it-IT"


def load_audio(path):
    with tempfile.TemporaryDirectory() as td:
        out = Path(td) / "a.wav"
        subprocess.run(["ffmpeg", "-loglevel", "error", "-y", "-i", str(path), "-ac", "1", "-ar", str(SR), str(out)],
                       check=True)
        _, x = wavfile.read(out)
    return x.astype(np.float64) / 32768


def tts(text, voice="it", speed=150, pitch=50):
    with tempfile.TemporaryDirectory() as td:
        out = Path(td) / "t.wav"
        subprocess.run(["espeak-ng", "-v", voice, "-s", str(speed), "-p", str(pitch), "-w", str(out), text], check=True)
        rate, x = wavfile.read(out)
    x = x.astype(np.float64) / 32768
    return resample_poly(x, SR, rate) if rate != SR else x


def rms_db(x):
    return 10 * np.log10(np.mean(x ** 2) + 1e-20)


def set_level(x, db):
    active = x[np.abs(x) > 1e-3 * np.max(np.abs(x))]
    return x * 10 ** ((db - rms_db(active)) / 20)


def decaying_noise(rng, t60, length_s, sr=SR):
    n = int(length_s * sr)
    t = np.arange(n) / sr
    return rng.standard_normal(n) * 10 ** (-3 * t / t60)


def echo_ir(rng, case_db=-8, room_db=-22, room_t60=0.4):
    h = np.zeros(int(0.5 * SR))
    h[3] = 1.0  # direct path, ~7 cm
    case = decaying_noise(rng, 0.04, 0.08)
    case *= 10 ** (case_db / 20) / np.sqrt(np.sum(case ** 2))
    h[5:5 + len(case)] += case
    room = decaying_noise(rng, room_t60, 0.45)
    room *= 10 ** (room_db / 20) / np.sqrt(np.sum(room ** 2))
    h[160:160 + len(room)] += room[: len(h) - 160]
    return h


def room_ir(rng, t60=0.4, drr_db=3):
    h = np.zeros(int(0.5 * SR))
    h[0] = 1.0
    tail = decaying_noise(rng, t60, 0.45)
    tail *= 10 ** (-drr_db / 20) / np.sqrt(np.sum(tail ** 2))
    h[80:80 + len(tail)] += tail[: len(h) - 80]
    return h


def speaker(x, drive):
    b, a = butter(2, 350 / (SR / 2), "highpass")
    y = lfilter(b, a, x)
    b, a = butter(2, 6500 / (SR / 2), "lowpass")
    y = lfilter(b, a, y)
    if drive > 0:  # soft clipping, same small-signal gain
        y = np.tanh(drive * y) / drive
    return y


def place(track, clip, at_s):
    i = int(at_s * SR)
    track[i:i + len(clip)] += clip[: max(0, len(track) - i)]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("out", help="output prefix")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--echo-db", type=float, default=-14, help="echo level at the mic while the pet talks (dBFS RMS)")
    ap.add_argument("--ser-db", type=float, default=-12, help="user voice level relative to the echo (dB)")
    ap.add_argument("--drive", type=float, default=2.0, help="speaker soft clipping: 0 = linear, 2 = mild, 6 = strong")
    ap.add_argument("--delay-ms", type=float, default=1.0, help="codec delay missing from the loopback reference")
    ap.add_argument("--user", default="ciao", choices=["none", "ciao", "basta"])
    ap.add_argument("--volume-db", type=float, default=-6, help="pet voice level as played (dBFS RMS)")
    a = ap.parse_args()
    rng = np.random.default_rng(a.seed)

    # The pet talks for ~14 s: firmware prompts, then sentences.
    pet = [load_audio(OGG_DIR / f) for f in ["welcome.ogg", "1.ogg", "2.ogg", "3.ogg"]]
    pet += [tts("Ciao! Sono il tuo CaccaGotchi. Oggi ho mangiato tantissimo, e adesso devo proprio andare in bagno.", "it", 160, 60),
            tts("Lo sapevi che una cacca sana deve essere morbida come una banana? Raccontami della tua giornata.", "it", 160, 60)]
    total = 0.5 + sum(len(c) / SR + 0.25 for c in pet) + 3.5
    ref = np.zeros(int(total * SR))
    t = 0.5
    spans = []
    for clip in pet:
        clip = set_level(clip, a.volume_db)
        place(ref, clip, t)
        spans.append((t, t + len(clip) / SR))
        t += len(clip) / SR + 0.25
    ref = np.clip(ref, -1, 32767 / 32768)
    ref = np.round(ref * 32768) / 32768  # what the codec gets (int16)

    # Echo at the microphone.
    d = int(round(a.delay_ms * SR / 1000))
    delayed = np.concatenate([np.zeros(d), ref])[: len(ref)]
    echo = np.convolve(speaker(delayed, a.drive), echo_ir(rng))[: len(ref)]
    echo = set_level(echo, a.echo_db) if a.echo_db is not None else echo

    # The user talks over the pet.
    near = np.zeros_like(ref)
    events = []
    if a.user != "none":
        text = "Ciao Caccagòcci" if a.user == "ciao" else "Basta, fermati!"
        v = tts(text, "it+m3", 140, 40)
        v = np.convolve(v, room_ir(rng))[: len(v) + 4000]
        v = set_level(v, a.echo_db + a.ser_db)
        at = 6.0
        place(near, v, at)
        events.append({"text": text, "start": at, "end": at + len(v) / SR})
        # The same phrase again in a quiet moment after the pet stopped.
        quiet_at = spans[-1][1] + 0.6
        if quiet_at + len(v) / SR < total:
            place(near, v, quiet_at)
            events.append({"text": text, "start": quiet_at, "end": quiet_at + len(v) / SR, "quiet": True})

    noise = rng.standard_normal(len(ref)) * 10 ** (-62 / 20)
    mic = np.clip(echo + near + noise, -1, 32767 / 32768)

    out = Path(a.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    st = np.stack([mic, ref], 1)
    wavfile.write(str(out) + ".wav", SR, np.round(st * 32768).astype(np.int16))
    wavfile.write(str(out) + "_near.wav", SR, np.round(np.clip(near, -1, 1) * 32767).astype(np.int16))
    wavfile.write(str(out) + "_echo.wav", SR, np.round(np.clip(echo, -1, 1) * 32767).astype(np.int16))
    meta = {"args": vars(a), "pet_spans": spans, "user": events, "seconds": total,
            "mic_clipped_pct": float(np.mean(np.abs(echo + near) >= 1) * 100)}
    Path(str(out) + ".json").write_text(json.dumps(meta, indent=1))
    print(json.dumps(meta))


if __name__ == "__main__":
    main()
