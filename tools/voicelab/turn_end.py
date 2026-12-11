"""Semantic end-of-turn detection (Smart Turn v3.2, Pipecat): can the end-of-speech wait be shorter?

    .venv/bin/python turn_end.py results/xiaozhi_q*.wav audio/en*.wav

A plain voice detector waits for a fixed silence (~0.5-0.8 s) before deciding you are done.
Pipecat's policy: a short silence (0.2 s) triggers Smart Turn on the audio so far; if it says
"complete", answer now; if not, keep listening (fallback: the long silence).
For each clip: Smart Turn's probability at the real end (0.2 s of silence added), and at cuts
inside the sentence, where it should say "not finished". Also its CPU time.
"""
import json, os, sys, time
import numpy as np, onnxruntime as ort, soundfile as sf
from huggingface_hub import hf_hub_download
from transformers import WhisperFeatureExtractor

MODEL = hf_hub_download("pipecat-ai/smart-turn-v3", "smart-turn-v3.2-cpu.onnx")
so = ort.SessionOptions(); so.inter_op_num_threads = 1; so.intra_op_num_threads = 1
sess = ort.InferenceSession(MODEL, sess_options=so, providers=["CPUExecutionProvider"])
fe = WhisperFeatureExtractor(chunk_length=8)
SR = 16000


def p_complete(audio):
    audio = audio[-8 * SR:]
    audio = np.pad(audio, (8 * SR - len(audio), 0))  # zeros before, as the reference does
    x = fe(audio, sampling_rate=SR, return_tensors="np", padding="max_length", max_length=8 * SR,
           truncation=True, do_normalize=True).input_features.astype(np.float32)
    t = time.perf_counter()
    p = float(sess.run(None, {"input_features": x})[0].reshape(-1)[0])
    return p, (time.perf_counter() - t) * 1000


def speech_bounds(pcm):
    hop = 160
    db = 10 * np.log10((pcm[: len(pcm) // hop * hop].reshape(-1, hop) ** 2).mean(1) + 1e-10)
    loud = np.nonzero(db > min(np.percentile(db, 15), -60) + 12)[0]
    return loud[0] * hop, (loud[-1] + 1) * hop


rows = []
p_complete(np.zeros(SR, np.float32))  # warm-up
for w in sys.argv[1:]:
    pcm, sr = sf.read(w, dtype="float32")
    pcm = pcm.mean(1) if pcm.ndim > 1 else pcm
    s, e = speech_bounds(pcm)
    end_p, ms = p_complete(np.concatenate([pcm[:e], np.zeros(int(0.2 * SR), np.float32)]))
    # Cuts inside the sentence (40% and 70% of the speech), each followed by 0.2 s of silence:
    # what Smart Turn sees if you pause mid-sentence.
    mids = [round(p_complete(np.concatenate([pcm[:s + int(f * (e - s))], np.zeros(int(0.2 * SR), np.float32)]))[0], 2)
            for f in (0.4, 0.7)]
    rows.append({"clip": os.path.basename(w), "p_end": round(end_p, 2), "p_mid": mids, "cpu_ms": round(ms, 1)})
    print(json.dumps(rows[-1]))

ok_end = sum(r["p_end"] > 0.5 for r in rows)
false_mid = sum(p > 0.5 for r in rows for p in r["p_mid"])
print(json.dumps({"ends_detected": f"{ok_end}/{len(rows)}", "mid_sentence_false_ends": f"{false_mid}/{2 * len(rows)}",
                  "cpu_ms_median": float(np.median([r["cpu_ms"] for r in rows]))}))
