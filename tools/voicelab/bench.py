"""Time each stage of a local Italian voice pipeline on this Mac, one stage per process.

    .venv/bin/python bench.py asr|llm|tts_pocket|tts_kokoro

Prints one JSON line per measurement and a summary with peak memory.
Times are after a warm-up run (models stay loaded in a real server).
"""
import json, os, resource, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
AUDIO = os.path.join(HERE, "audio")
RESULTS = os.path.join(HERE, "results")
os.makedirs(RESULTS, exist_ok=True)

# What the pet typically says first: short, then a longer sentence.
TTS_TEXTS = [
    "Sì, ho una fame da lupo!",
    "Grazie per la mela, era buonissima. Adesso però ho bisogno di andare in bagno.",
]
SYSTEM = ("Sei CaccaGotchi, un piccolo animale virtuale simpatico e un po' monello. "
          "Rispondi sempre in italiano, in una o due frasi brevi, senza emoji.")


def peak_rss_mb():
    return resource.getrusage(resource.RUSAGE_SELF).ru_maxrss / 1e6  # bytes on macOS


def mlx_peak_mb():
    try:
        import mlx.core as mx
        return mx.get_peak_memory() / 1e6
    except Exception:
        return None


def out(stage, rows, extra=None):
    summary = {"stage": stage, "peak_rss_mb": round(peak_rss_mb()),
               "mlx_peak_mb": round(mlx_peak_mb() or 0), **(extra or {})}
    for r in rows:
        print(json.dumps(r, ensure_ascii=False))
    print(json.dumps(summary, ensure_ascii=False))
    with open(os.path.join(RESULTS, f"{stage}.json"), "w") as f:
        json.dump({"rows": rows, "summary": summary}, f, ensure_ascii=False, indent=1)


def bench_asr():
    from parakeet_mlx import from_pretrained
    from parakeet_mlx.audio import get_logmel
    import mlx.core as mx, soundfile as sf
    t = time.perf_counter()
    model = from_pretrained("mlx-community/parakeet-tdt-0.6b-v3")
    load_s = time.perf_counter() - t
    refs = dict(l.strip().split("|", 1) for l in open(os.path.join(AUDIO, "refs.txt")))
    def transcribe(path):  # no ffmpeg: the server gets PCM from the device anyway
        pcm, sr = sf.read(path, dtype="float32")
        assert sr == model.preprocessor_config.sample_rate
        return model.generate(get_logmel(mx.array(pcm), model.preprocessor_config))[0]
    transcribe(os.path.join(AUDIO, "q1.wav"))  # warm-up
    rows = []
    for i, ref in refs.items():
        path = os.path.join(AUDIO, f"q{i}.wav")
        dur = sf.info(path).duration
        t = time.perf_counter()
        text = transcribe(path).text
        ms = (time.perf_counter() - t) * 1000
        rows.append({"clip": f"q{i}", "audio_s": round(dur, 2), "asr_ms": round(ms),
                     "ref": ref, "hyp": text.strip()})
    out("asr", rows, {"load_s": round(load_s, 1)})


def bench_llm(model_id="mlx-community/Qwen3.5-4B-MLX-4bit"):
    from mlx_lm import load, stream_generate
    t = time.perf_counter()
    model, tok = load(model_id)
    load_s = time.perf_counter() - t
    refs = [l.strip().split("|", 1)[1] for l in open(os.path.join(AUDIO, "refs.txt"))]

    def run(q):
        msgs = [{"role": "system", "content": SYSTEM}, {"role": "user", "content": q}]
        try:
            prompt = tok.apply_chat_template(msgs, add_generation_prompt=True,
                                             enable_thinking=False, tokenize=False)
        except TypeError:
            prompt = tok.apply_chat_template(msgs, add_generation_prompt=True, tokenize=False)
        t0 = time.perf_counter(); first = None; text = ""; last = None
        for r in stream_generate(model, tok, prompt, max_tokens=120):
            if first is None:
                first = time.perf_counter() - t0
            text += r.text; last = r
            # The pipeline speaks the first sentence as soon as it is complete.
        total = time.perf_counter() - t0
        return first, total, text, last

    run("Ciao!")  # warm-up
    rows = []
    for q in refs:
        first, total, text, last = run(q)
        cut = min([p for p in (text.find(". "), text.find("! "), text.find("? ")) if p >= 0] or [len(text)])
        rows.append({"q": q, "ttft_ms": round(first * 1000), "total_ms": round(total * 1000),
                     "gen_tps": round(last.generation_tps, 1), "answer": text.strip(),
                     "first_sentence_chars": cut + 1})
    out("llm", rows, {"model": model_id, "load_s": round(load_s, 1)})


def bench_tts_pocket(language="italian"):
    from pocket_tts import TTSModel
    t = time.perf_counter()
    model = TTSModel.load_model(language=language)
    state = model.get_state_for_audio_prompt("giovanni")
    load_s = time.perf_counter() - t
    sr = model.sample_rate
    list(model.generate_audio_stream(state, "Ciao."))  # warm-up
    rows = []
    for text in TTS_TEXTS:
        t0 = time.perf_counter(); first = None; samples = 0; chunks = []
        for chunk in model.generate_audio_stream(state, text):
            if first is None:
                first = time.perf_counter() - t0
            samples += chunk.shape[-1]; chunks.append(chunk)
        total = time.perf_counter() - t0
        audio_s = samples / sr
        rows.append({"text": text, "first_audio_ms": round(first * 1000), "total_ms": round(total * 1000),
                     "audio_s": round(audio_s, 2), "rtf": round(total / audio_s, 2)})
        import torch, scipy.io.wavfile
        wav = torch.cat(chunks, dim=-1).squeeze().numpy()
        scipy.io.wavfile.write(os.path.join(RESULTS, f"pocket_{language}_{len(rows)}.wav"), sr, wav)
    out(f"tts_pocket_{language}", rows, {"load_s": round(load_s, 1)})


def bench_tts_kokoro(voice="if_sara"):
    from mlx_audio.tts.utils import load_model
    import numpy as np, soundfile as sf
    t = time.perf_counter()
    model = load_model("mlx-community/Kokoro-82M-bf16")
    load_s = time.perf_counter() - t
    list(model.generate(text="Ciao.", voice=voice, lang_code="i"))  # warm-up
    rows = []
    for text in TTS_TEXTS:
        t0 = time.perf_counter(); first = None; parts = []; sr = 24000
        for r in model.generate(text=text, voice=voice, lang_code="i"):
            if first is None:
                first = time.perf_counter() - t0
            parts.append(np.array(r.audio)); sr = getattr(r, "sample_rate", sr)
        total = time.perf_counter() - t0
        wav = np.concatenate(parts)
        audio_s = len(wav) / sr
        rows.append({"text": text, "first_audio_ms": round(first * 1000), "total_ms": round(total * 1000),
                     "audio_s": round(audio_s, 2), "rtf": round(total / audio_s, 2)})
        sf.write(os.path.join(RESULTS, f"kokoro_{voice}_{len(rows)}.wav"), wav, sr)
    out(f"tts_kokoro_{voice}", rows, {"load_s": round(load_s, 1)})


if __name__ == "__main__":
    stage, *args = sys.argv[1:]
    {"asr": bench_asr, "llm": bench_llm, "tts_pocket": bench_tts_pocket,
     "tts_kokoro": bench_tts_kokoro}[stage](*args)
