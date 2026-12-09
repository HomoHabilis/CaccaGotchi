#!/usr/bin/env python3
"""Scores the echo canceller on a scene from make_scene.py.

  python3 tools/aec_sim/score.py scenes/base out/base_afe.wav

Reports, for the microphone before and after echo cancellation:
  - echo while only the pet talks: level, reduction (ERLE), and how much of
    it a voice detector takes for speech (what would make the server think
    the user is talking over the pet: self-interruption);
  - the user's voice while the pet talks: how much of it survives;
  - wake word ("Ciao CaccaGotchi", the project's microWakeWord model, same
    cutoff and window as the firmware): detected or not, during the pet's
    speech and in a quiet moment.
"""
import argparse, json, sys
from pathlib import Path

import numpy as np
from scipy.io import wavfile

SR = 16000
MODEL = Path("/mnt/project-files/wakeword/ciao_caccagotchi.tflite")


def read(path):
    _, x = wavfile.read(path)
    return x.astype(np.float64) / 32768


def db(x):
    return 10 * np.log10(np.mean(np.square(x)) + 1e-12)


def seg(x, a, b):
    return x[int(a * SR):int(b * SR)]


def lag_of(out, ref, a, b, max_lag=2048):
    """Output delay vs. the input, from the user's voice in a quiet moment."""
    o = seg(out, a, b + max_lag / SR)
    r = seg(ref, a, b)
    c = np.correlate(o, r, "valid")
    return int(np.argmax(np.abs(c)))


class WakeWord:
    def __init__(self, model=MODEL, cutoff=0.97, window=5):
        from ai_edge_litert.interpreter import Interpreter
        self.model, self.cutoff, self.window = str(model), cutoff, window
        self.Interpreter = Interpreter

    def detect(self, x):
        """Times (s) where the firmware's detector would fire."""
        from pymicro_features import MicroFrontend
        it = self.Interpreter(model_path=self.model)
        it.allocate_tensors()
        inp, out = it.get_input_details()[0], it.get_output_details()[0]
        scale, zp = inp["quantization"]
        fe = MicroFrontend()
        pcm = np.clip(np.round(x * 32768), -32768, 32767).astype(np.int16).tobytes()
        feats, probs, hits = [], [], []
        refractory = 0
        for i in range(0, len(pcm) - 320, 320):
            r = fe.process_samples(pcm[i:i + 320])
            if not r.features:
                continue
            feats.append(r.features)
            if len(feats) < 3:
                continue
            q = np.clip(np.round(np.array(feats[-3:]) / scale + zp), -128, 127).astype(np.int8)
            feats = []
            it.set_tensor(inp["index"], q[None])
            it.invoke()
            p = it.get_tensor(out["index"])[0][0] / 255.0
            probs.append(p)
            t = (i + 320) / 2 / SR
            if refractory > 0:
                refractory -= 1
            elif len(probs) >= self.window and np.mean(probs[-self.window:]) > self.cutoff:
                hits.append(round(t, 2))
                refractory = 50  # ~1.5 s
        return hits


def vad_fraction(x):
    import webrtcvad
    v = webrtcvad.Vad(2)
    pcm = np.clip(np.round(x * 32768), -32768, 32767).astype(np.int16)
    n = 480  # 30 ms
    frames = [pcm[i:i + n] for i in range(0, len(pcm) - n, n)]
    if not frames:
        return 0.0
    return float(np.mean([v.is_speech(f.tobytes(), SR) for f in frames]))


def score(scene, out_wav, ww=None):
    meta = json.loads(Path(scene + ".json").read_text())
    _, st = wavfile.read(scene + ".wav")
    mic = st[:, 0].astype(np.float64) / 32768
    near = read(scene + "_near.wav")
    out = read(out_wav)
    users = meta["user"]
    quiet = [u for u in users if u.get("quiet")]
    lag = lag_of(out, near, quiet[0]["start"], quiet[0]["end"]) if quiet else 0
    out = np.concatenate([out[lag:], np.zeros(lag)])
    res = {"output_delay_ms": round(lag / SR * 1000, 1)}

    # Pet talking, user silent (skip the first 1.5 s: the canceller converges).
    busy = [(a, b) for a, b in meta["pet_spans"]]
    talk = [u for u in users if not u.get("quiet")]
    def user_free(a, b):
        return all(b <= u["start"] - 0.2 or a >= u["end"] + 0.5 for u in talk)
    echo_only = [(max(a, 1.5), b) for a, b in busy if user_free(max(a, 1.5), b) and b > max(a, 1.5) + 0.3]
    m = np.concatenate([seg(mic, a, b) for a, b in echo_only])
    o = np.concatenate([seg(out, a, b) for a, b in echo_only])
    res["echo_only"] = {"seconds": round(len(m) / SR, 1), "mic_dbfs": round(db(m), 1), "out_dbfs": round(db(o), 1),
                        "erle_db": round(db(m) - db(o), 1),
                        "vad_speech_pct_mic": round(100 * vad_fraction(m), 1),
                        "vad_speech_pct_out": round(100 * vad_fraction(o), 1)}
    for u in talk:
        a, b = u["start"], u["end"]
        n_seg, o_seg, m_seg = seg(near, a, b), seg(out, a, b), seg(mic, a, b)
        g = np.dot(o_seg, n_seg) / (np.dot(n_seg, n_seg) + 1e-12)  # how much of the voice is in the output
        resid = o_seg - g * n_seg
        res["double_talk"] = {"voice_to_rest_mic_db": round(db(n_seg) - db(m_seg - n_seg), 1),
                              "voice_to_rest_out_db": round(db(g * n_seg) - db(resid), 1),
                              "voice_gain_db": round(20 * np.log10(abs(g) + 1e-9), 1)}
    if ww:
        res["wake_word"] = {}
        for name, x in [("clean_voice", near), ("mic", mic), ("out", out)]:
            hits = ww.detect(x)
            res["wake_word"][name] = {
                u.get("quiet") and "quiet" or "over_pet": any(u["start"] - 0.2 <= h <= u["end"] + 1.0 for h in hits)
                for u in users}
            res["wake_word"][name]["false"] = [h for h in hits
                                               if not any(u["start"] - 0.2 <= h <= u["end"] + 1.0 for u in users)]
    return res


AEC_DELAY = 512  # the echo canceller's output lags its input by one 32 ms frame


def score_recording(in_wav, out_wav):
    """A board recording ("rec 8 test" on an AEC build, as resampled by
    run_bench.py: <out>_in16k.wav) has no separate user voice: report the echo
    while the reference plays, and how often 30 ms frames of what is left
    would still be loud enough to pass for speech."""
    _, st = wavfile.read(in_wav)
    mic, ref = st[:, 0] / 32768, st[:, 1] / 32768
    out = read(out_wav)
    out = np.concatenate([out[AEC_DELAY:], np.zeros(AEC_DELAY)])
    n = 480
    frames = range(SR, len(mic) - n, n)  # skip the first second (convergence)
    active = [i for i in frames if db(ref[i:i + n]) > -50]
    if not active:
        return {"error": "the reference channel is silent: was the build made with CONFIG_CACCAGOTCHI_AEC?"}
    m = np.concatenate([mic[i:i + n] for i in active])
    o = np.concatenate([out[i:i + n] for i in active])
    od = np.array([db(out[i:i + n]) for i in active])
    md = np.array([db(mic[i:i + n]) for i in active])
    return {"seconds_playing": round(len(active) * n / SR, 1), "mic_dbfs": round(db(m), 1),
            "out_dbfs": round(db(o), 1), "erle_db": round(db(m) - db(o), 1),
            "mic_peak_dbfs": round(20 * np.log10(np.max(np.abs(mic)) + 1e-9), 1),
            "frames_above": {f"{t} dBFS": {"mic_pct": round(100 * np.mean(md > t)), "out_pct": round(100 * np.mean(od > t))}
                             for t in (-45, -40, -35)}}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("scene", help="scene prefix from make_scene.py, or with --recording the _in16k.wav")
    ap.add_argument("out_wav")
    ap.add_argument("--no-wake-word", action="store_true")
    ap.add_argument("--recording", action="store_true", help="score a board recording (no user voice)")
    a = ap.parse_args()
    if a.recording:
        print(json.dumps(score_recording(a.scene, a.out_wav), indent=1))
        return
    ww = None if a.no_wake_word or not MODEL.exists() else WakeWord()
    print(json.dumps(score(a.scene, a.out_wav, ww), indent=1))


if __name__ == "__main__":
    main()
