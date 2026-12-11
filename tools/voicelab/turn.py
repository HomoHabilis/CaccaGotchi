"""One full local turn, all models loaded in one process, as a server would hold them:
speech recognition -> LLM (streamed) -> pieces of text -> Pocket TTS (streamed, own thread) -> audio.

    .venv/bin/python turn.py [--split sentence|clause] [--out NAME] [wav ...]

--split sentence: TTS gets whole sentences (cut at . ! ?).
--split clause:   TTS also gets clauses (cut at , ; : as well, or after 8 words), so the pet starts sooner.
With no wav files, runs the synthetic clips in audio/q*.wav.

Times start when the user's audio is complete (end-of-speech detection is not included).
The TTS runs in its own thread while the LLM keeps writing, as a server would. "Gaps" are
moments the speaker would run dry waiting for the next piece (beyond the piece boundary).
Each answer's audio is saved to results/<out>_<n>.wav so the joins can be listened to.
"""
import argparse, glob, json, os, queue, re, resource, subprocess, threading, time
import mlx.core as mx, numpy as np, soundfile as sf
from parakeet_mlx import from_pretrained
from parakeet_mlx.audio import get_logmel
from mlx_lm import load, stream_generate
from pocket_tts import TTSModel

HERE = os.path.dirname(os.path.abspath(__file__))
SYSTEM = ("Sei CaccaGotchi, un piccolo animale virtuale simpatico e un po' monello. "
          "Rispondi sempre in italiano, in una o due frasi brevi, senza emoji.")

ap = argparse.ArgumentParser()
ap.add_argument("--split", choices=["sentence", "clause"], default="clause")
ap.add_argument("--out", default=None)
ap.add_argument("--tools", action="store_true", help="give the LLM the pet's MCP tools (real pet logic, petsim/)")
ap.add_argument("--tool-rtt-ms", type=int, default=150, help="simulated round trip to the device per tool call")
ap.add_argument("wavs", nargs="*")
args = ap.parse_args()
out_name = args.out or f"turn_{args.split}"
wavs = args.wavs or sorted(glob.glob(os.path.join(HERE, "audio", "q*.wav")))

asr = from_pretrained("mlx-community/parakeet-tdt-0.6b-v3")
llm, tok = load("mlx-community/Qwen3.5-4B-MLX-4bit")
tts = TTSModel.load_model(language="italian")
voice = tts.get_state_for_audio_prompt("giovanni")
SR = tts.sample_rate
pet = None
if args.tools:
    from petsim import Pet
    pet = Pet(age_days=2)
    # Like a role prompt on xiaozhi.me: say when to use the tools (their descriptions are English).
    SYSTEM += (" Il tuo corpo e il tuo stato sono gli strumenti self_pet_*: quando ti chiedono come stai, "
               "se hai fame o sete, o quanti anni hai, chiama prima self_pet_get_status; quando ti danno da "
               "mangiare o bere, ti puliscono, ti portano in bagno o giocano con te, chiama lo strumento giusto "
               "(frutta e verdura sono food 1). Poi rispondi in base al risultato.")
    # XiaoZhi's server gives the LLM the date and time; do the same.
    import locale
    try:
        locale.setlocale(locale.LC_TIME, "it_IT.UTF-8")
    except locale.Error:
        pass
    SYSTEM += " Adesso è " + time.strftime("%A %d %B %Y, ore %H:%M") + "."
TOOL_CALL = re.compile(r"<tool_call>(.*?)</tool_call>", re.S)
FUNC = re.compile(r"<function=([\w.]+)>(.*?)</function>", re.S)
PARAM = re.compile(r"<parameter=(\w+)>\s*(.*?)\s*</parameter>", re.S)


# The prompt's fixed start (system prompt + tool definitions, ~1500 tokens) is read once and
# its cache copied for each turn, as a server would; otherwise every turn re-reads it.
import copy
from mlx_lm.models.cache import make_prompt_cache
MARK = "\uE000USER\uE000"


def prefix_cache():
    text = tok.apply_chat_template([{"role": "system", "content": SYSTEM}, {"role": "user", "content": MARK}],
                                   tools=pet.tools() if pet else None, add_generation_prompt=True,
                                   enable_thinking=False, tokenize=False)
    ids = tok.encode(text.split(MARK)[0], add_special_tokens=False)
    cache = make_prompt_cache(llm)
    for i in range(0, len(ids), 512):
        llm(mx.array(ids[i:i + 512])[None], cache=cache)
        mx.eval([c.state for c in cache])
    return ids, cache


def prompt_and_cache(msgs):
    text = tok.apply_chat_template(msgs, tools=pet.tools() if pet else None, add_generation_prompt=True,
                                   enable_thinking=False, tokenize=False)
    ids = tok.encode(text, add_special_tokens=False)
    assert ids[:len(PREFIX_IDS)] == PREFIX_IDS, "prompt start changed: rebuild the cache"
    return ids[len(PREFIX_IDS):], copy.deepcopy(PREFIX_CACHE)


def parse_calls(text):
    calls = []
    for block in TOOL_CALL.findall(text):
        for name, body in FUNC.findall(block):
            calls.append((name, {k: v for k, v in PARAM.findall(body)}))
    return calls

SENT_END = re.compile(r"[.!?…]+[\"'»)]?(?=\s)")
CLAUSE_END = re.compile(r"[,;:]+(?=\s)")


def cut(buf, split, first):
    """Return (piece, rest) if buf holds a piece ready for TTS, else None."""
    m = SENT_END.search(buf)
    if m:  # a whole sentence, even "Ciao!"
        return buf[:m.end()], buf[m.end():]
    if split == "clause":
        m = CLAUSE_END.search(buf)
        if m and len(buf[:m.end()].split()) >= 3:
            return buf[:m.end()], buf[m.end():]
        # Long run with no punctuation: cut before a conjunction, never after "di", "un", "la"...
        words = buf.split(" ")
        if len(words) > 13:
            for i in range(6, len(words) - 1):
                if words[i].lower() in CONJ and len(words[i - 1]) > 3:
                    return " ".join(words[:i]), " " + " ".join(words[i:])
    return None


CONJ = {"e", "ma", "che", "perché", "quando", "se", "però", "poi", "mentre", "così", "oppure", "o"}


def footprint_mb():
    out = subprocess.run(["footprint", "-p", str(os.getpid())], capture_output=True, text=True).stdout
    m = re.search(r"phys_footprint:\s*([\d.]+)\s*([KMG])B", out)
    return round(float(m.group(1)) * {"K": 1 / 1024, "M": 1, "G": 1024}[m.group(2)]) if m else None


def turn(wav, save_as=None):
    pcm, sr = sf.read(wav, dtype="float32")
    if pcm.ndim > 1:
        pcm = pcm.mean(axis=1)
    assert sr == 16000, f"{wav}: {sr} Hz, need 16 kHz mono"
    t0 = time.perf_counter()
    text = asr.generate(get_logmel(mx.array(pcm), asr.preprocessor_config))[0].text.strip()
    t_asr = time.perf_counter()

    # TTS worker: speaks pieces in order, records when each one's first audio exists.
    pieces = queue.Queue(); timeline = []; audio = []

    def speaker():
        while (p := pieces.get()) is not None:
            first = None; n = 0
            for chunk in tts.generate_audio_stream(voice, p):
                first = first or time.perf_counter()
                audio.append(chunk.squeeze().numpy()); n += chunk.shape[-1]
            timeline.append({"text": p.strip(), "ready": first, "dur": n / SR})

    worker = threading.Thread(target=speaker); worker.start()
    msgs = [{"role": "system", "content": SYSTEM}, {"role": "user", "content": text}]
    answer = ""; t_tok = None; t_first_piece = None; tool_log = []
    for _round in range(3):
        rest, cache = prompt_and_cache(msgs)
        buf = ""; out = ""
        for r in stream_generate(llm, tok, rest, max_tokens=200, prompt_cache=cache):
            t_tok = t_tok or time.perf_counter()
            out += r.text
            if "<" in out:  # a tool call is starting: speak only what came before it
                continue
            buf += r.text
            while (c := cut(buf, args.split, t_first_piece is None)):
                piece, buf = c
                if piece.strip():
                    pieces.put(piece); t_first_piece = t_first_piece or time.perf_counter()
        spoken = out.split("<", 1)[0]
        if buf.strip() and "<" not in buf:
            pieces.put(buf); t_first_piece = t_first_piece or time.perf_counter()
        answer += spoken
        calls = parse_calls(out)
        if not calls:
            break
        msgs.append({"role": "assistant", "content": spoken.strip(),
                     "tool_calls": [{"type": "function", "function": {"name": n, "arguments": a}} for n, a in calls]})
        for n, a in calls:
            time.sleep(args.tool_rtt_ms / 1000)  # to the device and back (MCP over the WebSocket)
            result = pet.call(n, a)
            tool_log.append({"tool": n, "args": a, "result": result})
            msgs.append({"role": "tool", "content": result})
    pieces.put(None); worker.join()

    # Playback timeline: each piece plays after the previous one ends, or when it is ready.
    play_end = None; gaps = []
    for p in timeline:
        start = p["ready"] if play_end is None else max(p["ready"], play_end)
        if play_end is not None and p["ready"] > play_end:
            gaps.append(round((p["ready"] - play_end) * 1000))
        play_end = start + p["dur"]
    if save_as:
        sf.write(save_as, np.concatenate(audio), SR)
    ms = lambda a, b: round((b - a) * 1000)
    if not timeline:
        return {"heard": text, "answer": answer.strip(), "tools": tool_log, "pieces": [],
                "total_to_first_audio_ms": None, "speaker_gaps_ms": []}
    return {"heard": text, "answer": answer.strip(), "tools": tool_log, "pieces": [p["text"] for p in timeline],
            "asr_ms": ms(t0, t_asr), "llm_first_token_ms": ms(t_asr, t_tok),
            "first_piece_ms": ms(t_asr, t_first_piece),
            "total_to_first_audio_ms": ms(t0, timeline[0]["ready"]),
            "speaker_gaps_ms": gaps}


t = time.perf_counter(); PREFIX_IDS, PREFIX_CACHE = prefix_cache()
print(f"prompt start: {len(PREFIX_IDS)} tokens, cached in {time.perf_counter() - t:.2f} s", flush=True)
turn(wavs[0])  # warm-up
rows = []
for i, w in enumerate(wavs, 1):
    r = {"clip": os.path.basename(w), **turn(w, os.path.join(HERE, "results", f"{out_name}_{i}.wav"))}
    rows.append(r); print(json.dumps(r, ensure_ascii=False), flush=True)
firsts = [r["total_to_first_audio_ms"] for r in rows if r["total_to_first_audio_ms"]]
summary = {"run": out_name, "split": args.split, "tools": args.tools,
           "turns_with_tool_calls": sum(bool(r.get("tools")) for r in rows), "median_first_audio_ms": int(np.median(firsts)),
           "max_first_audio_ms": max(firsts), "turns_with_gaps": sum(bool(r["speaker_gaps_ms"]) for r in rows),
           "footprint_mb": footprint_mb(), "mlx_peak_mb": round(mx.get_peak_memory() / 1e6)}
print(json.dumps(summary))
json.dump({"rows": rows, "summary": summary}, open(os.path.join(HERE, "results", f"{out_name}.json"), "w"),
          ensure_ascii=False, indent=1)
