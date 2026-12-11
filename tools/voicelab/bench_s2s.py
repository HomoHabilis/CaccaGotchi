"""Single speech-to-speech models (English), timed like turn.py: from the end of the user's audio.

    .venv/bin/python bench_s2s.py lfm3 [LiquidAI/LFM3-Audio-2B-MLX-4bit] [wav ...]
    .venv/bin/python bench_s2s.py voicechat [mlx-community/NemotronLabs-VoiceChat-11B-4bit] [wav ...]

lfm3:      turn-based, interleaved text + speech, tool calling. Its codec has no streaming
           decoder in mlx-audio, so "first audio" = time to the first FIRST_MS of speech frames
           + decoding them (what a server decoding in chunks would do).
voicechat: full duplex. The user's audio is pushed in 80 ms chunks at real-time pace, then
           silence; "first audio" = first assistant audio event after the user's audio ends.
           Also reports the real-time factor (compute per 80 ms frame / 80 ms): above 1 the
           model can't keep up live.
"""
import glob, json, os, re, subprocess, sys, time
import mlx.core as mx, numpy as np, soundfile as sf

HERE = os.path.dirname(os.path.abspath(__file__))
RESULTS = os.path.join(HERE, "results")
PERSONA = ("You are CaccaGotchi, a cheeky little virtual pet that lives on an e-paper screen. "
           "Answer in one or two short sentences.")
TOOLS = [  # like the firmware's self.pet.* MCP tools
    {"type": "function", "function": {"name": "self_pet_feed", "description": "Feed the pet.",
     "parameters": {"type": "object", "properties": {"food": {"type": "string", "enum": ["apple", "broccoli", "candy"]}},
                    "required": ["food"]}}},
    {"type": "function", "function": {"name": "self_pet_clean", "description": "Clean up the pet's poop.",
     "parameters": {"type": "object", "properties": {}}}},
    {"type": "function", "function": {"name": "self_pet_get_state", "description": "Read the pet's hunger, mood, age and health.",
     "parameters": {"type": "object", "properties": {}}}},
]
FIRST_MS = 240


def footprint_mb():
    out = subprocess.run(["footprint", "-p", str(os.getpid())], capture_output=True, text=True).stdout
    m = re.search(r"phys_footprint:\s*([\d.]+)\s*([KMG])B", out)
    return round(float(m.group(1)) * {"K": 1 / 1024, "M": 1, "G": 1024}[m.group(2)]) if m else None


def read16k(path):
    pcm, sr = sf.read(path, dtype="float32")
    if pcm.ndim > 1:
        pcm = pcm.mean(axis=1)
    assert sr == 16000, path
    return pcm


def lfm3(model_id, wavs):
    from mlx_audio.sts import load
    t = time.perf_counter(); model = load(model_id); load_s = time.perf_counter() - t
    codec = model.codec(); cfg = model.config
    # Speech frames per second, measured: decode one second's worth of a known length.
    def run(pcm, tools=None):
        msgs = [{"role": "system", "content": "Respond with interleaved text and audio. " + PERSONA},
                {"role": "user", "content": [{"type": "audio", "audio": pcm}]}]
        inputs = model.processor.prepare(msgs, sample_rate=16000, tools=tools)
        t0 = time.perf_counter(); t_text = t_frame = None; frames = []; toks = []; first_audio = None
        for tok, codes in model.stream_slots(**inputs, max_tokens=600, temperature=0.0, top_k=0, top_p=1.0,
                                             repetition_penalty=1.0, audio_temperature=1.0, audio_top_k=128,
                                             audio_repetition_penalty=1.1, audio_repetition_window=4096,
                                             text_repetition_window=32):
            toks.append(tok)
            if codes is None:
                t_text = t_text or time.perf_counter()
                continue
            if codes[0].item() == cfg.audio_eos_code:
                continue
            frames.append(codes); t_frame = t_frame or time.perf_counter()
            if first_audio is None and len(frames) == n_first:
                wav = codec.decode(mx.stack(frames, axis=-1)); mx.eval(wav)
                first_audio = time.perf_counter()
        gen_s = time.perf_counter() - t0
        text = model.processor.tokenizer.decode([x for x in toks if x != cfg.audio_out_token_id],
                                                skip_special_tokens=False)
        wav = np.array(codec.decode(mx.stack(frames, axis=-1))).reshape(-1) if frames else np.zeros(1)
        ms = lambda x: round((x - t0) * 1000) if x else None
        return {"first_text_ms": ms(t_text), "first_frame_ms": ms(t_frame), "first_audio_ms": ms(first_audio),
                "gen_s": round(gen_s, 2), "audio_s": round(len(wav) / model.sample_rate, 2),
                "text": re.sub(r"<\|[^|]+\|>", "", text).strip()}, wav

    global n_first
    n_first = 10 ** 9
    run(read16k(wavs[0]))  # warm-up
    # Speech per frame: decode one frame and measure its length.
    one = np.array(codec.decode(mx.zeros((cfg.num_codebooks, 1), mx.int32))).reshape(-1)
    frame_ms = 1000 * len(one) / model.sample_rate
    n_first = max(1, round(FIRST_MS / frame_ms))
    rows = []
    for w in wavs:
        r, wav = run(read16k(w))
        rows.append({"clip": os.path.basename(w), **r})
        sf.write(os.path.join(RESULTS, f"lfm3_{os.path.basename(w)}"), wav, model.sample_rate)
        print(json.dumps(rows[-1], ensure_ascii=False), flush=True)
    # Tool calling: the requests that should call a pet tool.
    tool_rows = []
    for w in wavs:
        r, _ = run(read16k(w), tools=TOOLS)
        tool_rows.append({"clip": os.path.basename(w), "first_text_ms": r["first_text_ms"], "text": r["text"][:200]})
        print(json.dumps(tool_rows[-1], ensure_ascii=False), flush=True)
    firsts = [r["first_audio_ms"] for r in rows if r["first_audio_ms"]]
    summary = {"model": model_id, "load_s": round(load_s, 1), "frame_ms": round(frame_ms, 1),
               "first_audio_counts_ms_of_speech": round(n_first * frame_ms),
               "median_first_audio_ms": int(np.median(firsts)) if firsts else None, "max_first_audio_ms": max(firsts, default=None),
               "footprint_mb": footprint_mb(), "mlx_peak_mb": round(mx.get_peak_memory() / 1e6)}
    print(json.dumps(summary))
    name = "lfm3_" + model_id.split("-")[-1]
    json.dump({"rows": rows, "tools": tool_rows, "summary": summary},
              open(os.path.join(RESULTS, f"{name}.json"), "w"), ensure_ascii=False, indent=1)


def voicechat(model_id, wavs):
    from mlx_audio.sts import load
    t = time.perf_counter(); model = load(model_id); load_s = time.perf_counter() - t
    CH = 1280  # 80 ms at 16 kHz

    def run(pcm, tail_s=6.0, live=True):
        s = model.create_duplex_session()
        audio = np.concatenate([pcm, np.zeros(int(tail_s * 16000), np.float32)])
        n_user = len(pcm); t_user_end = None; first_audio = None; text = ""; fn = ""
        compute = []; out = []; sr_out = 22050; start = time.perf_counter()
        for i in range(0, len(audio), CH):
            if live:  # feed at the pace audio would arrive from the device
                due = start + i / 16000
                if (d := due - time.perf_counter()) > 0:
                    time.sleep(d)
            c0 = time.perf_counter()
            events = s.push_audio(audio[i:i + CH], sample_rate=16000)
            compute.append(time.perf_counter() - c0)
            if i + CH >= n_user and t_user_end is None:
                t_user_end = start + n_user / 16000 if live else time.perf_counter()
            for e in events:
                if e.kind == "assistant_text_delta":
                    text += e.delta
                elif e.kind == "function_delta":
                    fn += e.delta
                elif e.kind == "audio" and np.abs(np.asarray(e.samples)).max() > 0.01:
                    out.append(np.asarray(e.samples).reshape(-1)); sr_out = e.sample_rate
                    if first_audio is None and t_user_end is not None:
                        first_audio = time.perf_counter()
        s.flush()
        rtf = float(np.median(compute)) / 0.08
        return {"first_audio_after_user_ms": round((first_audio - t_user_end) * 1000) if first_audio else None,
                "rtf_median": round(rtf, 2), "rtf_p90": round(float(np.percentile(compute, 90)) / 0.08, 2),
                "late_frames_pct": round(100 * float(np.mean(np.array(compute) > 0.08)), 1),
                "text": text.strip(), "function": fn.strip()}, (np.concatenate(out) if out else np.zeros(1)), sr_out

    run(read16k(wavs[0]), tail_s=2.0, live=False)  # warm-up
    rows = []
    for w in wavs:
        r, wav, sr = run(read16k(w))
        rows.append({"clip": os.path.basename(w), **r})
        sf.write(os.path.join(RESULTS, f"voicechat_{os.path.basename(w)}"), wav, sr)
        print(json.dumps(rows[-1], ensure_ascii=False), flush=True)
    firsts = [r["first_audio_after_user_ms"] for r in rows if r["first_audio_after_user_ms"] is not None]
    summary = {"model": model_id, "load_s": round(load_s, 1),
               "median_first_audio_ms": int(np.median(firsts)) if firsts else None,
               "answered": f"{len(firsts)}/{len(rows)}", "rtf_median": float(np.median([r["rtf_median"] for r in rows])),
               "footprint_mb": footprint_mb(), "mlx_peak_mb": round(mx.get_peak_memory() / 1e6)}
    print(json.dumps(summary))
    json.dump({"rows": rows, "summary": summary}, open(os.path.join(RESULTS, "voicechat.json"), "w"),
              ensure_ascii=False, indent=1)


if __name__ == "__main__":
    kind = sys.argv[1]
    rest = sys.argv[2:]
    model_id = rest.pop(0) if rest and not rest[0].endswith(".wav") else None
    wavs = rest or sorted(glob.glob(os.path.join(HERE, "audio", "en*.wav")))
    if kind == "lfm3":
        lfm3(model_id or "LiquidAI/LFM3-Audio-2B-MLX-4bit", wavs)
    else:
        voicechat(model_id or "mlx-community/NemotronLabs-VoiceChat-11B-4bit", wavs)
