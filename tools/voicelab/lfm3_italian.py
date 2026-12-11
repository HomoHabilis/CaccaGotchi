"""LFM3-Audio-2B on Italian speech, Italian text out, with and without the pet tools: .venv/bin/python lfm3_italian.py"""
import glob, json, sys, time, re
import mlx.core as mx, numpy as np, soundfile as sf
HERE = __import__("os").path.dirname(__import__("os").path.abspath(__file__))
sys.path.insert(0, HERE)
from bench_s2s import TOOLS
from mlx_audio.sts import load
model = load("LiquidAI/LFM3-Audio-2B-MLX-4bit"); cfg = model.config; tok = model.processor.tokenizer
SYS = ("Sei CaccaGotchi, un piccolo animale virtuale simpatico e un po' monello. "
       "Rispondi sempre in italiano, in una o due frasi brevi, senza emoji.")
def run(pcm, tools):
    msgs = [{"role": "system", "content": SYS}, {"role": "user", "content": [{"type": "audio", "audio": pcm}]}]
    inputs = model.processor.prepare(msgs, sample_rate=16000, tools=tools)
    t0 = time.perf_counter(); toks = []; t1 = tc = None
    for t, codes in model.stream_slots(**inputs, max_tokens=120, generation_mode="text", temperature=0.0, top_k=0, top_p=1.0, repetition_penalty=1.0):
        toks.append(t); t1 = t1 or time.perf_counter()
        txt = tok.decode(toks, skip_special_tokens=True)
        if tc is None and re.search(r"[,;:.!?](\s|$)", txt) and len(txt.split()) >= 1: tc = time.perf_counter()
    txt = tok.decode(toks, skip_special_tokens=False)
    return round((t1 - t0) * 1000), round(((tc or time.perf_counter()) - t0) * 1000), re.sub(r"<\|[^|]+\|>", "", txt).strip()
files = sorted(glob.glob(HERE + "/results/xiaozhi_q*.wav"))
pcm = lambda f: sf.read(f, dtype="float32")[0]
run(pcm(files[0]), None)
out = []
for f in files:
    a = run(pcm(f), None); b = run(pcm(f), TOOLS)
    r = {"clip": f.split("/")[-1], "first_token_ms": a[0], "first_clause_ms": a[1], "answer": a[2][:140], "with_tools": b[2][:140]}
    out.append(r); print(json.dumps(r, ensure_ascii=False), flush=True)
json.dump(out, open(HERE + "/results/lfm3_italian_text.json", "w"), ensure_ascii=False, indent=1)
