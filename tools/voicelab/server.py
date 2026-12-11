"""Local XiaoZhi-compatible voice server for CaccaGotchi, on the Mac (Italian pipeline).

    .venv/bin/python server.py [--port 8000] [--no-smart-turn]

Point the board at it: setup hotspot -> custom OTA URL = http://<this Mac's IP>:8000/xiaozhi/ota/
(printed at start). To go back to xiaozhi.me, clear that field.

What it does, per the device's protocol (firmware/docs/websocket.md, mcp-protocol.md, ota.md):
- POST /xiaozhi/ota/ answers with this server's WebSocket address (no firmware offer: the
  board takes its updates from its own manifest).
- WebSocket /xiaozhi/v1/: hello, Opus in (16 kHz) and out (24 kHz, 60 ms frames), MCP.
- After hello it lists the device's MCP tools (the pet's self.pet.*) and gives them to the LLM.
- Turn detection on the uplink: Silero VAD, then Smart Turn after 0.2 s of silence
  (fallback: 0.7 s of silence). Works in the device's realtime mode (echo cancellation on:
  the mic stays open while the pet speaks) and in auto/manual modes.
- When you start talking, it asks the device for self.pet.get_status, so the answer has the
  pet's state without a tool round. Actions (feed, clean...) are still tool calls.
- Parakeet (speech recognition) -> Qwen3.5-4B (streamed, tools) -> clauses -> Pocket TTS
  (Italian, streamed) -> Opus, sent at playback pace with a small lead, so an interruption
  stops the pet within ~0.4 s.
- Barge-in: speech while the pet talks stops its answer ("tts stop").
- Logs one JSON line per turn with timings to results/server_turns.jsonl.
"""
import argparse, asyncio, copy, json, locale, logging, os, re, socket, threading, time, uuid
from concurrent.futures import ThreadPoolExecutor

os.environ.setdefault("DYLD_FALLBACK_LIBRARY_PATH", "/opt/homebrew/lib")  # libopus from Homebrew
import numpy as np
import onnxruntime as ort
import opuslib
from aiohttp import web, WSMsgType
from intents import match as match_command, match_voice, status_line, VOICE_NAMES
from memory import Memory, match_memory

HERE = os.path.dirname(os.path.abspath(__file__))
log = logging.getLogger("voice")

ap = argparse.ArgumentParser()
ap.add_argument("--host", default="0.0.0.0")
ap.add_argument("--port", type=int, default=8000)
ap.add_argument("--no-smart-turn", action="store_true", help="end turns on silence only")
ap.add_argument("--silence-ms", type=int, default=700, help="silence that ends a turn without Smart Turn")
ap.add_argument("--lead-ms", type=int, default=400, help="how far ahead of playback audio is sent")
ap.add_argument("--prompt", help="text file with the system prompt (default: built in)")
ap.add_argument("--level-db", type=float, default=-12.0,
                help="speech loudness sent to the board (RMS dBFS); Pocket TTS alone is ~-20 to -26")
ap.add_argument("--name", default="caccagotchi", help="name advertised on the local network (<name>.local)")
ARGS = ap.parse_args() if __name__ == "__main__" else ap.parse_args([])

try:
    locale.setlocale(locale.LC_TIME, "it_IT.UTF-8")
except locale.Error:
    pass

SYSTEM = (
    "Sei CaccaGòcci, un piccolo animale virtuale simpatico e un po' monello che vive su uno schermo e-paper. "
    "Rispondi sempre in italiano, in una o due frasi brevi, senza emoji, senza elenchi. "
    "L'ora e la data in fondo al messaggio servono solo se te le chiedono: non dirle da solo. "
    "Il tuo corpo e il tuo stato sono gli strumenti self_pet_*: quando ti danno da mangiare o bere, "
    "ti puliscono, ti portano in bagno, ti curano o giocano con te, chiama lo strumento giusto "
    "e poi rispondi in base al risultato. Se il messaggio dice [Hai appena fatto: ...], l'azione è già fatta: "
    "non chiamare strumenti, reagisci al risultato con parole tue. "
    "Il messaggio dell'utente comincia con il tuo stato attuale tra parentesi quadre: usalo per dire come "
    "stai, se hai fame o sete o quanti anni hai, senza chiamare self_pet_get_status. "
    "Se il padrone ti chiede qualcosa su di lui (il suo nome, la sua frase preferita...) e non è tra le cose "
    "che ricordi, dillo e chiediglielo: non inventare. Non dire mai che ricorderai qualcosa: a ricordare "
    "pensa il sistema quando il padrone dice \"ricordati che...\".")
if ARGS.prompt:
    SYSTEM = open(ARGS.prompt).read().strip()

IN_SR, OUT_SR, FRAME_MS = 16000, 24000, 60

# The pet's voices, in the firmware's order (PET_VOICE_NAMES in pet/include/pet_ui.h):
# (name, Pocket TTS Italian voice, pitch shift in semitones).
VOICES = [("Marco", "giovanni", 0), ("Bruno", "javert", 0), ("Cucciolo", "cosette", 4), ("Giulia", "vera", 0),
          ("User", "voices/user.wav", 0)]  # the owner's own voice, cloned by clone_voice.sh (never in git)
FALLBACK_VOICE = "giovanni"  # for a recording that isn't there (no clone set up yet)
assert [v[0] for v in VOICES] == VOICE_NAMES


def soft_limit(x, knee=0.45, ceiling=0.63):  # ceiling -4 dBFS: Opus overshoots peaks by up to ~30% (clipped at -1 and -2 dB)
    """Leave the signal alone below `knee`, bend it smoothly toward `ceiling` above: no clipping."""
    a = np.abs(x)
    over = a > knee
    if over.any():
        x = x.copy()
        room = ceiling - knee
        x[over] = np.sign(x[over]) * (knee + room * np.tanh((a[over] - knee) / room))
    return x


class PitchUp:
    """Raise a voice by resampling as it streams (higher and a bit faster, like a cartoon):
    a low-pass first (no aliasing), then linear interpolation, both carrying their state
    across chunks, so it adds no delay and no clicks between chunks."""

    def __init__(self, semitones):
        import scipy.signal as ss
        self.r = 2 ** (semitones / 12)
        self.b = ss.firwin(31, 0.95 / self.r)
        self.zi = np.zeros(len(self.b) - 1)
        self.lfilter = ss.lfilter
        self.buf = np.zeros(0, np.float32); self.pos = 0.0

    def push(self, x):
        y, self.zi = self.lfilter(self.b, [1.0], x, zi=self.zi)
        self.buf = np.concatenate([self.buf, y.astype(np.float32)])
        last = len(self.buf) - 1
        if last < self.pos:
            return np.zeros(0, np.float32)
        n = int((last - self.pos) // self.r) + 1
        idx = self.pos + self.r * np.arange(n)
        out = np.interp(idx, np.arange(len(self.buf)), self.buf).astype(np.float32)
        self.pos += self.r * n
        drop = max(0, int(self.pos) - 1)
        self.buf = self.buf[drop:]; self.pos -= drop
        return out

SKIP_TOOLS = {"self.disp.network"}
FILLERS = {"mm", "mmm", "mh", "hmm", "eh", "ehm", "ah", "oh", "uh", "uhm", "ok", "boh", "si", "no", "grazie"} - {"si", "no", "grazie"}

# Kept on the server (memory.py), offered to the LLM next to the device's tools.
MEMORY_TOOLS = [
    {"type": "function", "function": {"name": "memoria_salva", "description":
     "Ricorda per sempre un fatto breve sul tuo padrone, quando te lo chiede (nome, gusti, frasi, date).",
     "parameters": {"type": "object", "properties": {"fatto": {"type": "string"}}, "required": ["fatto"]}}},
    {"type": "function", "function": {"name": "memoria_dimentica", "description":
     "Dimentica un fatto che ricordavi, quando il padrone te lo chiede (\"tutto\" per dimenticare tutto).",
     "parameters": {"type": "object", "properties": {"fatto": {"type": "string"}}, "required": ["fatto"]}}},
]

# ---------------------------------------------------------------------------- models

class Models:
    """Loaded once. MLX work (ASR, LLM) runs on one thread, TTS (PyTorch, CPU) on another."""

    def __init__(self):
        import mlx.core as mx
        from parakeet_mlx import from_pretrained
        from parakeet_mlx.audio import get_logmel
        from mlx_lm import load, stream_generate
        from mlx_lm.models.cache import make_prompt_cache
        from pocket_tts import TTSModel
        self.mx, self.get_logmel, self.stream_generate, self.make_prompt_cache = mx, get_logmel, stream_generate, make_prompt_cache
        self.mlx = ThreadPoolExecutor(1, thread_name_prefix="mlx")
        self.tts_pool = ThreadPoolExecutor(1, thread_name_prefix="tts")
        self.misc = ThreadPoolExecutor(2, thread_name_prefix="misc")
        t = time.time()
        self.asr = self.mlx.submit(lambda: from_pretrained("mlx-community/parakeet-tdt-0.6b-v3")).result()
        self.llm, self.tok = self.mlx.submit(lambda: load("mlx-community/Qwen3.5-4B-MLX-4bit")).result()
        self.tts = TTSModel.load_model(language="italian")
        # A built-in Pocket TTS voice name, or a recording to clone (voices/*.wav, not in git;
        # cloning needs the gated kyutai/pocket-tts weights: accept their terms, hf auth login).
        self.voices = [self._voice(v) for v in VOICES]
        self.gains = [self._calibrate(i) for i in range(len(VOICES))]
        assert self.tts.sample_rate == OUT_SR, self.tts.sample_rate
        self.prefix = {}  # system + tools -> (ids, cache)
        self.anchor = {}  # tools -> (ids, cache) up to the end of SYSTEM (before the memory)
        from mlx_lm.sample_utils import make_logits_processors
        self.no_loops = make_logits_processors(repetition_penalty=1.1, repetition_context_size=64)
        self.last_prefill = 0
        # Warm-ups
        self.mlx.submit(self._asr, np.zeros(IN_SR, np.float32)).result()
        # The first generation also sets up GPU kernels (~0.4 s): do it now, not on the first turn.
        self.mlx.submit(lambda: list(self.stream_generate(self.llm, self.tok, "Ciao", max_tokens=2))).result()
        for v in self.voices:
            list(self.tts.generate_audio_stream(v, "Ciao."))
        log.info("models loaded in %.1f s", time.time() - t)

    def _calibrate(self, i):
        """Each voice's gain to reach ARGS.level_db (RMS of the speech, silences left out): Pocket TTS
        voices come out 4-10 dB quieter than cloud TTS, and up to 6 dB apart from each other."""
        shift = PitchUp(VOICES[i][2]) if VOICES[i][2] else None
        out = []
        for text in ("Ciao! Oggi mi sento proprio bene, e tu come stai?",  # two sentences: one varies by ~3 dB
                     "Ho un po' di fame. Mi dai una mela, per favore? Poi giochiamo insieme!"):
            for c in self.tts.generate_audio_stream(self.voices[i], text):
                a = c.squeeze().numpy().astype(np.float32)
                out.append(shift.push(a) if shift else a)
        a = np.concatenate(out); v = a[np.abs(a) > 0.01]
        rms_db = 20 * np.log10(np.sqrt((v ** 2).mean()) + 1e-9) if len(v) else ARGS.level_db
        gain_db = min(14.0, max(-6.0, ARGS.level_db - rms_db))
        log.info("voice %s: %.1f dBFS, gain %+.1f dB", VOICES[i][0], rms_db, gain_db)
        return 10 ** (gain_db / 20)

    def _voice(self, v):
        name, src, _ = v
        if not src.endswith((".wav", ".mp3", ".flac")):
            return self.tts.get_state_for_audio_prompt(src)
        path = os.path.join(HERE, src)
        if not os.path.exists(path):
            log.info("voice %s: no recording at %s (clone_voice.sh sets it up): %s's voice until then",
                     name, src, FALLBACK_VOICE)
            return self.tts.get_state_for_audio_prompt(FALLBACK_VOICE)
        try:
            state = self.tts.get_state_for_audio_prompt(path)
            log.info("voice %s: cloned from %s", name, src)
            return state
        except Exception as e:  # noqa: BLE001  (no access to the cloning weights, unreadable file...)
            log.warning("voice %s: can't clone %s (%s): %s's voice instead", name, src, e, FALLBACK_VOICE)
            return self.tts.get_state_for_audio_prompt(FALLBACK_VOICE)

    # --- speech recognition
    def _asr(self, pcm):
        return self.asr.generate(self.get_logmel(self.mx.array(pcm), self.asr.preprocessor_config))[0].text.strip()

    async def transcribe(self, pcm):
        loop = asyncio.get_running_loop()
        text = await loop.run_in_executor(self.mlx, self._asr, pcm)
        if "<unk>" in text:
            # Seen once: Parakeet returned a run of <unk> for a clip it reads fine on its own.
            log.warning("recognition glitch (<unk>), retrying once")
            text = await loop.run_in_executor(self.mlx, self._asr, pcm)
        return re.sub(r"\s*<unk>\s*", " ", text).strip()

    # --- LLM with a cached prompt start (system prompt + tool definitions)
    def _render(self, msgs, tools, gen=True):
        return self.tok.apply_chat_template(msgs, tools=tools or None, add_generation_prompt=gen,
                                            enable_thinking=False, tokenize=False)

    def _fill(self, ids, start=None):
        """A KV cache for ids, starting from (start_ids, start_cache) when given."""
        if start is not None:
            cache = copy.deepcopy(start[1]); todo = ids[len(start[0]):]
        else:
            cache = self.make_prompt_cache(self.llm); todo = ids
        for i in range(0, len(todo), 512):
            self.llm(self.mx.array(todo[i:i + 512])[None], cache=cache)
            self.mx.eval([c.state for c in cache])
        return cache, len(todo)

    def _prefix(self, tools, system=SYSTEM):
        """The cached prompt start for (system, tools). The memory is appended to SYSTEM, so the
        part up to the end of SYSTEM (the "anchor": tools + instructions) is cached once per
        tool set; a new memory then reads only its own lines (~0.3 s instead of ~3 s)."""
        key = system + json.dumps(tools, sort_keys=True)
        if key not in self.prefix:
            t = time.time(); mark = "\uE000USER\uE000"; cut = "\uE001"
            akey = json.dumps(tools, sort_keys=True)
            if akey not in self.anchor:
                atext = self._render([{"role": "system", "content": SYSTEM + cut}, {"role": "user", "content": mark}], tools)
                aids = self.tok.encode(atext.split(cut)[0], add_special_tokens=False)
                self.anchor[akey] = (aids, self._fill(aids)[0])
            text = self._render([{"role": "system", "content": system}, {"role": "user", "content": mark}], tools)
            ids = self.tok.encode(text.split(mark)[0], add_special_tokens=False)
            anchor = self.anchor[akey]
            ok = ids[:len(anchor[0])] == anchor[0]
            cache, n = self._fill(ids, anchor if ok else None)
            self.prefix[key] = (ids, cache)
            while len(self.prefix) > 6:  # old system prompts (memory changed)
                self.prefix.pop(next(iter(self.prefix)))
            log.info("prompt start cached: %d tokens (%d read), %d tools, %.2f s", len(ids), n, len(tools), time.time() - t)
        return self.prefix[key]

    async def warm_prefix(self, tools, system):
        await asyncio.get_running_loop().run_in_executor(self.mlx, self._prefix, tools, system)

    def _generate(self, msgs, tools, emit, cancel, snaps, no_tools=False):
        """Generate, reading only what no earlier snapshot of this conversation covers.

        snaps: this conversation's KV-cache snapshots, each taken at the end of a message (before
        the "assistant" generation prompt). The next turn, or round 2 of a tool turn, starts
        from the longest one that is a prefix of the new prompt."""
        full = self.tok.encode(self._render(msgs, tools), add_special_tokens=False)
        base = self.tok.encode(self._render(msgs, tools, gen=False), add_special_tokens=False)
        if full[:len(base)] != base:
            base = []
        best = self._prefix(tools, msgs[0]["content"])
        for ids, c in snaps:
            if len(ids) > len(best[0]) and base[:len(ids)] == ids:
                best = (ids, c)
        if base[:len(best[0])] != best[0]:
            best = ([], None)
        cache = copy.deepcopy(best[1]) if best[1] is not None else self.make_prompt_cache(self.llm)
        todo = base[len(best[0]):]
        for i in range(0, len(todo), 512):
            self.llm(self.mx.array(todo[i:i + 512])[None], cache=cache)
            self.mx.eval([c.state for c in cache])
        if base:
            snaps.append((base, copy.deepcopy(cache)))
            del snaps[:-4]
        self.last_prefill = len(todo)
        procs = list(self.no_loops)
        if no_tools:  # the action was already done (intents.py): it may only talk
            ban = self.tok.convert_tokens_to_ids("<tool_call>")

            def no_call(tokens, logits):
                logits[:, ban] = -float("inf")
                return logits
            procs.append(no_call)
        for r in self.stream_generate(self.llm, self.tok, full[len(base):], max_tokens=120, prompt_cache=cache,
                                      logits_processors=procs):
            if cancel.is_set():
                break
            emit(r.text)
        emit(None)

    def _warm(self, msgs, tools, snaps):
        """Between turns: cache the conversation up to its last user message, so the next turn
        reads only the new tokens even after the history was trimmed."""
        base = self.tok.encode(self._render(msgs, tools, gen=False), add_special_tokens=False)
        best = self._prefix(tools, msgs[0]["content"])
        for ids, c in snaps:
            if len(ids) > len(best[0]) and base[:len(ids)] == ids:
                best = (ids, c)
        if base[:len(best[0])] != best[0] or len(base) - len(best[0]) < 8:
            return
        cache = copy.deepcopy(best[1]); todo = base[len(best[0]):]
        for i in range(0, len(todo), 512):
            self.llm(self.mx.array(todo[i:i + 512])[None], cache=cache)
            self.mx.eval([c.state for c in cache])
        snaps.append((base, cache)); del snaps[:-4]
        log.info("history cached between turns: %d tokens", len(todo))

    def warm(self, msgs, tools, snaps):
        asyncio.get_running_loop().run_in_executor(self.mlx, self._warm, msgs, tools, snaps)

    def generate(self, msgs, tools, cancel, snaps, no_tools=False):
        """Async iterator of text pieces from the LLM."""
        loop = asyncio.get_running_loop(); q = asyncio.Queue()
        emit = lambda x: loop.call_soon_threadsafe(q.put_nowait, x)
        loop.run_in_executor(self.mlx, self._generate, msgs, tools, emit, cancel, snaps, no_tools)

        async def it():
            while (x := await q.get()) is not None:
                yield x
        return it()

    # --- TTS
    def _speak(self, text, emit, cancel, voice):
        v = voice if 0 <= voice < len(VOICES) else 0
        shift = PitchUp(VOICES[v][2]) if VOICES[v][2] else None
        for chunk in self.tts.generate_audio_stream(self.voices[v], text):
            if cancel.is_set():
                break
            a = chunk.squeeze().numpy().astype(np.float32)
            a = shift.push(a) if shift else a
            emit(soft_limit(a * self.gains[v]))
        emit(None)

    def speak(self, text, cancel, voice=0):
        loop = asyncio.get_running_loop(); q = asyncio.Queue()
        emit = lambda x: loop.call_soon_threadsafe(q.put_nowait, x)
        loop.run_in_executor(self.tts_pool, self._speak, text, emit, cancel, voice)

        async def it():
            while (x := await q.get()) is not None:
                yield x
        return it()


class Silero:
    """Silero VAD v5 (ONNX, CPU): speech probability per 512-sample window at 16 kHz."""

    def __init__(self):
        import silero_vad
        path = os.path.join(os.path.dirname(silero_vad.__file__), "data", "silero_vad.onnx")
        so = ort.SessionOptions(); so.inter_op_num_threads = 1; so.intra_op_num_threads = 1
        self.sess = ort.InferenceSession(path, sess_options=so, providers=["CPUExecutionProvider"])

    def new_state(self):
        return {"state": np.zeros((2, 1, 128), np.float32), "ctx": np.zeros((1, 64), np.float32)}

    def prob(self, st, window):
        x = np.concatenate([st["ctx"], window.reshape(1, -1)], axis=1).astype(np.float32)
        out, st["state"] = self.sess.run(None, {"input": x, "state": st["state"], "sr": np.array(16000, np.int64)})
        st["ctx"] = x[:, -64:]
        return float(out.reshape(-1)[0])


class SmartTurn:
    """Pipecat's end-of-turn model: has the speaker finished? (Whisper-tiny encoder, 8M, CPU)."""

    def __init__(self):
        from huggingface_hub import hf_hub_download
        from transformers import WhisperFeatureExtractor
        path = hf_hub_download("pipecat-ai/smart-turn-v3", "smart-turn-v3.2-cpu.onnx")
        so = ort.SessionOptions(); so.inter_op_num_threads = 1; so.intra_op_num_threads = 1
        self.sess = ort.InferenceSession(path, sess_options=so, providers=["CPUExecutionProvider"])
        self.fe = WhisperFeatureExtractor(chunk_length=8)

    def p_complete(self, pcm):
        a = pcm[-8 * IN_SR:]
        a = np.pad(a, (8 * IN_SR - len(a), 0))
        x = self.fe(a, sampling_rate=IN_SR, return_tensors="np", padding="max_length", max_length=8 * IN_SR,
                    truncation=True, do_normalize=True).input_features.astype(np.float32)
        return float(self.sess.run(None, {"input_features": x})[0].reshape(-1)[0])


# ---------------------------------------------------------------------------- text helpers

SENT_END = re.compile(r"[.!?…]+[\"'»)]?(?=\s)")
CLAUSE_END = re.compile(r"[,;:]+(?=\s)")
CONJ = {"e", "ma", "che", "perché", "quando", "se", "però", "poi", "mentre", "così", "oppure", "o"}
TOOL_CALL = re.compile(r"<tool_call>(.*?)</tool_call>", re.S)
FUNC = re.compile(r"<function=([\w.]+)>(.*?)</function>", re.S)
PARAM = re.compile(r"<parameter=(\w+)>\s*(.*?)\s*</parameter>", re.S)


def cut(buf):
    """A piece ready for TTS: a sentence (even "Ciao!"), or a clause of 3+ words."""
    m = SENT_END.search(buf)
    if m:
        return buf[:m.end()], buf[m.end():]
    m = CLAUSE_END.search(buf)
    if m and len(buf[:m.end()].split()) >= 3:
        return buf[:m.end()], buf[m.end():]
    words = buf.split(" ")
    if len(words) > 13:
        for i in range(6, len(words) - 1):
            if words[i].lower() in CONJ and len(words[i - 1]) > 3:
                return " ".join(words[:i]), " " + " ".join(words[i:])
    return None


def parse_calls(text):
    calls = []
    for block in TOOL_CALL.findall(text):
        for name, body in FUNC.findall(block):
            args = {}
            for k, v in PARAM.findall(body):
                try:
                    args[k] = json.loads(v)
                except ValueError:
                    args[k] = v
            calls.append((name, args))
    return calls


# The name: written CaccaGotchi, said "CaccaGòcci" in Italian. As in the XiaoZhi role prompt,
# the LLM and the TTS use the spoken spelling; the firmware shows "CaccaGotchi" on screen
# (pet_display.cc, kSpoken). What recognition makes of it ("Kakagoci", "cacaguci"...) is
# written back as CaccaGotchi for the screen and the LLM.
SAID_NAME = re.compile(r"\bcacca\s?g[oò]tchi\b", re.I)
HEARD_NAME = re.compile(r"\b[ck]a[ckg]?[ct]?[ck]?a\s?[gk][oòu][ct]?(?:cc|c|ch|tch)i\b", re.I)


def clean_for_tts(text):
    text = SAID_NAME.sub("CaccaGòcci", text)
    return re.sub(r"[*_#`~]|\s+", lambda m: " " if m.group(0).isspace() else "", text).strip()


# ---------------------------------------------------------------------------- one device connection

class Session:
    WINDOW = 512  # Silero window, 32 ms

    def __init__(self, ws, models, vad, smart, peer, device_id):
        self.ws, self.m, self.vad, self.smart, self.peer = ws, models, vad, smart, peer
        self.memory = Memory(device_id)  # memory/<MAC>.json
        self.voice = 0  # index in VOICES; the board keeps it (Settings, self.voice.set), read from its status
        self.system = SYSTEM + self.memory.prompt_block(); self.memory_changed = False
        self.system_in_use = self.system  # changes between turns only, so caches stay valid
        self.session_id = str(uuid.uuid4())
        self.dec = opuslib.Decoder(IN_SR, 1)
        self.enc = opuslib.Encoder(OUT_SR, 1, opuslib.APPLICATION_VOIP)
        self.mode = "auto"
        self.history = []  # past user/assistant turns, as sent (so the cached tokens match)
        self.snaps = []  # KV-cache snapshots of this conversation (Models._generate)
        self.tools = []  # LLM-facing schemas
        self.tool_names = {}  # LLM name -> device name
        self.mcp_id = 100; self.mcp_wait = {}
        # Uplink state
        self.vst = vad.new_state(); self.pending = np.zeros(0, np.float32)
        self.preroll = []; self.utt = []; self.in_speech = False
        self.speech_run = 0; self.silence_ms = 0; self.checked_smart = False; self.t_last_voice = 0.0
        self.status_task = None
        # Downlink state
        self.turn_task = None; self.cancel = threading.Event(); self.speaking = False
        self.turn_audio = None  # the audio of the turn being answered, until the pet speaks

    # --- sending
    async def send(self, obj):
        obj.setdefault("session_id", self.session_id)
        await self.ws.send_str(json.dumps(obj, ensure_ascii=False))

    # --- MCP (the device is the MCP server)
    async def mcp(self, method, params=None, timeout=4.0):
        self.mcp_id += 1; i = self.mcp_id
        fut = asyncio.get_running_loop().create_future(); self.mcp_wait[i] = fut
        payload = {"jsonrpc": "2.0", "id": i, "method": method}
        if params is not None:
            payload["params"] = params
        await self.send({"type": "mcp", "payload": payload})
        try:
            return await asyncio.wait_for(fut, timeout)
        finally:
            self.mcp_wait.pop(i, None)

    async def mcp_setup(self):
        try:
            await self.mcp("initialize", {"protocolVersion": "2024-11-05", "capabilities": {},
                                          "clientInfo": {"name": "caccagotchi-voicelab", "version": "1"}})
            await self.send({"type": "mcp", "payload": {"jsonrpc": "2.0", "method": "notifications/initialized"}})
            tools, cursor = [], None
            while True:
                res = await self.mcp("tools/list", {"cursor": cursor} if cursor else {})
                r = res.get("result", {})
                tools += r.get("tools", [])
                cursor = r.get("nextCursor")
                if not cursor:
                    break
        except Exception as e:  # noqa: BLE001
            log.warning("MCP setup failed (%s): no tools", e); tools = []
        self.tools, self.tool_names = [], {}
        # Not for a voice chat: self.disp.network forgets the Wi-Fi and reopens the setup hotspot.
        tools = [t for t in tools if t.get("name") not in SKIP_TOOLS]
        for t in tools:
            name = re.sub(r"[^\w]", "_", t["name"])
            self.tool_names[name] = t["name"]
            self.tools.append({"type": "function", "function": {
                "name": name, "description": t.get("description", ""),
                "parameters": t.get("inputSchema", {"type": "object", "properties": {}})}})
        log.info("%s: %d device tools: %s", self.peer, len(self.tools), ", ".join(t["name"] for t in tools))
        self.tools += MEMORY_TOOLS
        if "self_pet_get_status" in self.tool_names:  # the voice chosen on the board
            self.read_voice(await self.call_tool("self_pet_get_status", {}))
        await self.m.warm_prefix(self.tools, self.system)

    def remember(self, op, what, kind=None):
        """Change the pet's memory; the new system prompt applies from the next turn."""
        if op == "save":
            changed = self.memory.add(what, kind); result = "salvato" if changed else "lo sapevi già"
        else:
            n = self.memory.forget(what); changed = n > 0; result = f"dimenticate {n} cose"
        if changed:
            self.system = SYSTEM + self.memory.prompt_block()
            self.memory_changed = True
        return json.dumps({"ok": True, "result": result, "fact": what}, ensure_ascii=False)

    async def call_tool(self, llm_name, args):
        if llm_name == "memoria_salva":
            return self.remember("save", str(args.get("fatto", "")))
        if llm_name == "memoria_dimentica":
            return self.remember("forget", str(args.get("fatto", "")))
        name = self.tool_names.get(llm_name)
        if not name:
            return json.dumps({"error": f"unknown tool {llm_name}"})
        if llm_name == "self_voice_set" and isinstance(args.get("voice"), int) and 0 <= args["voice"] < len(VOICES):
            self.voice = args["voice"]  # from the next sentence on
        try:
            res = await self.mcp("tools/call", {"name": name, "arguments": args})
        except asyncio.TimeoutError:
            return json.dumps({"error": "the device did not answer"})
        r = res.get("result") or {}
        if "error" in res:
            return json.dumps({"error": res["error"].get("message", "error")})
        return " ".join(c.get("text", "") for c in r.get("content", []) if c.get("type") == "text") or json.dumps(r)

    def read_voice(self, status):
        try:
            v = json.loads(status).get("voice")
        except (ValueError, TypeError, AttributeError):
            return
        if isinstance(v, int) and 0 <= v < len(VOICES):
            self.voice = v

    def prefetch_status(self):
        if "self_pet_get_status" in self.tool_names and (self.status_task is None or self.status_task.done()):
            self.status_task = asyncio.ensure_future(self.call_tool("self_pet_get_status", {}))

    # --- incoming
    async def on_text(self, msg):
        t = msg.get("type")
        if t == "hello":
            await self.send({"type": "hello", "transport": "websocket", "session_id": self.session_id,
                             "audio_params": {"format": "opus", "sample_rate": OUT_SR, "channels": 1,
                                              "frame_duration": FRAME_MS}})
            asyncio.ensure_future(self.mcp_setup())
        elif t == "mcp":
            p = msg.get("payload", {})
            fut = self.mcp_wait.get(p.get("id"))
            if fut and not fut.done():
                fut.set_result(p)
        elif t == "listen":
            state = msg.get("state")
            if state == "start":
                self.mode = msg.get("mode", "auto"); self.reset_uplink()
            elif state == "stop" and self.utt:  # manual mode: the user released the button
                self.end_turn("listen stop")
            elif state == "detect":  # wake word, or a menu reaction (TextInvoke)
                text = msg.get("text", "")
                await self.barge_in("detect")
                self.prefetch_status()
                self.start_turn(text=text, why="detect")
        elif t == "abort":
            await self.barge_in("abort from device")

    def reset_uplink(self):
        self.vst = self.vad.new_state(); self.pending = np.zeros(0, np.float32)
        self.preroll, self.utt, self.in_speech = [], [], False
        self.speech_run = self.silence_ms = 0; self.checked_smart = False

    async def on_audio(self, packet):
        try:
            pcm = np.frombuffer(self.dec.decode(packet, IN_SR * FRAME_MS // 1000), np.int16).astype(np.float32) / 32768
        except opuslib.OpusError:
            return
        self.pending = np.concatenate([self.pending, pcm])
        while len(self.pending) >= self.WINDOW:
            w, self.pending = self.pending[:self.WINDOW], self.pending[self.WINDOW:]
            await self.on_window(w)

    async def on_window(self, w):
        p = self.vad.prob(self.vst, w)
        # While the pet speaks, what's left of its echo after the device's AEC must not count
        # as the user: ask for clearer and longer speech to interrupt it.
        thr, need = (0.85, 8) if self.speaking else (0.5, 3)  # 8 x 32 ms = 256 ms
        voiced = p > thr
        if not self.in_speech:
            self.preroll = (self.preroll + [w])[-10:]  # 320 ms before the speech start
            self.speech_run = self.speech_run + 1 if voiced else 0
            if self.speech_run >= need:
                self.in_speech = True; self.utt = list(self.preroll); self.silence_ms = 0
                self.checked_smart = False; self.t_last_voice = time.time()
                busy = self.turn_task and not self.turn_task.done()
                if busy and not self.speaking and self.turn_audio is not None:
                    # The turn ended too early (you only paused) and the pet hasn't spoken yet:
                    # answer the whole thing instead.
                    self.utt = [self.turn_audio] + self.utt
                    log.info("%s: you kept talking: merging with the previous part", self.peer)
                if self.speaking or busy:
                    await self.barge_in("user speech")
                self.prefetch_status()
            return
        self.utt.append(w)
        if p > 0.5:
            self.silence_ms = 0; self.checked_smart = False; self.t_last_voice = time.time()
            return
        self.silence_ms += 32
        if not ARGS.no_smart_turn and self.silence_ms >= 200 and not self.checked_smart:
            self.checked_smart = True
            audio = np.concatenate(self.utt)
            pc = await asyncio.get_running_loop().run_in_executor(self.m.misc, self.smart.p_complete, audio)
            if pc > 0.5 and self.in_speech and self.silence_ms < ARGS.silence_ms:
                self.end_turn(f"smart turn {pc:.2f}")
                return
        if self.in_speech and self.silence_ms >= ARGS.silence_ms:
            self.end_turn(f"silence {ARGS.silence_ms} ms")

    def end_turn(self, why):
        audio = np.concatenate(self.utt) if self.utt else np.zeros(0, np.float32)
        t_voice = self.t_last_voice
        self.reset_uplink()
        if len(audio) < IN_SR * 0.35:
            return
        self.start_turn(pcm=audio, why=why, t_voice_end=t_voice)

    # --- a turn: recognition -> LLM (+tools) -> TTS -> device
    def start_turn(self, pcm=None, text=None, why="", t_voice_end=None):
        self.cancel = threading.Event()
        self.turn_audio = pcm
        self.turn_task = asyncio.ensure_future(self.run_turn(pcm, text, why, t_voice_end or time.time(), self.cancel))

    async def barge_in(self, why):
        if self.turn_task and not self.turn_task.done():
            self.cancel.set()
            log.info("%s: interrupted (%s)", self.peer, why)
        if self.speaking:
            self.speaking = False
            await self.send({"type": "tts", "state": "stop"})

    async def run_turn(self, pcm, text, why, t0, cancel):
        T = {"why": why, "end_of_speech_to_decision_ms": round((time.time() - t0) * 1000)}
        t_dec = time.time()
        if pcm is not None:
            T["audio_s"] = round(len(pcm) / IN_SR, 2); T["audio_peak"] = round(float(np.abs(pcm).max()), 3)
            T["audio_nan"] = bool(np.isnan(pcm).any())
            text = HEARD_NAME.sub("CaccaGotchi", await self.m.transcribe(pcm))
            T["asr_ms"] = round((time.time() - t_dec) * 1000)
            if not text or cancel.is_set():
                return
            # Not a request: a filler ("Mm.", "Eh"), or a short quiet snippet (the pet's own echo
            # leftover, a noise). Seen on the board right after a greeting.
            words = re.findall(r"\w+", text.lower())
            if not words or (len(words) <= 1 and (words[0] in FILLERS or len(words[0]) <= 2)) or \
                    (T["audio_s"] < 0.8 and T["audio_peak"] < 0.1):
                log.info("%s: ignored %r (%.2f s, peak %.3f)", self.peer, text, T["audio_s"], T["audio_peak"])
                return
            await self.send({"type": "stt", "text": text})
        T["heard"] = text
        done = None  # a clear command, run before the LLM (memory.py, intents.py)
        vc = match_voice(text, self.voice)
        mem = None if vc is not None else match_memory(text)
        cmd = None if (mem or vc is not None) else match_command(text)
        if vc is not None:
            if "self_voice_set" in self.tool_names:  # the board keeps it, so its menu shows it
                res = await self.call_tool("self_voice_set", {"voice": vc})
            else:
                res = json.dumps({"ok": True, "voice": vc, "name": VOICES[vc][0]})
            self.voice = vc  # this answer already speaks with the new voice
            done = ("self_voice_set", {"voice": vc, "nome": VOICES[vc][0]}, res)
            T["voice"] = VOICES[vc][0]
        elif mem:
            res = self.remember(mem[0], mem[1], mem[2])
            done = ("memoria_salva" if mem[0] == "save" else "memoria_dimentica", {"fatto": mem[1]}, res)
            T["memory"] = {"op": mem[0], "fact": mem[1], "result": res}
        elif cmd and re.sub(r"[^\w]", "_", cmd[0]) in self.tool_names:
            t = time.time()
            res = await self.call_tool(re.sub(r"[^\w]", "_", cmd[0]), cmd[1])
            done = (re.sub(r"[^\w]", "_", cmd[0]), cmd[1], res)
            T["command"] = {"tool": cmd[0], "args": cmd[1], "result": res[:200], "ms": round((time.time() - t) * 1000)}
            self.status_task = None  # the status changed: don't use the one fetched before the action
        status = None
        if self.status_task:
            try:
                status = await asyncio.wait_for(asyncio.shield(self.status_task), 0.5)
            except (asyncio.TimeoutError, Exception):  # noqa: BLE001
                status = None
            self.status_task = None  # never reuse it for a later turn
            self.read_voice(status)
        user = (f"[Il tuo stato adesso: {status_line(status)}]\n" if status else "") + \
               ("[Hai appena cambiato la TUA voce: ora parli con la voce del tuo padrone, copiata da una sua "
                "registrazione]\n" if done and done[0] == "self_voice_set" and done[1]["nome"] == "User" else
                f"[Hai appena cambiato la TUA voce: ora parli con la voce \"{done[1]['nome']}\" (è il nome della voce, "
                f"non del padrone)]\n" if done and done[0] == "self_voice_set" else
                f"[Hai appena fatto: {done[0]} {json.dumps(done[1], ensure_ascii=False)} -> {done[2]}]\n" if done else "") + \
               text + f"\n(Ora: {time.strftime('%H:%M, %A %d %B %Y')})"
        msgs = [{"role": "system", "content": self.system_in_use}] + self.history + [{"role": "user", "content": user}]
        spoken_all, tools_used = "", []
        speech_q = asyncio.Queue()
        sender = asyncio.ensure_future(self.sender(speech_q, cancel, T, t0))
        t_llm = time.time()
        for _ in range(3):
            buf = out = ""
            async for piece in self.m.generate(msgs, self.tools, cancel, self.snaps, no_tools=done is not None):
                if "llm_first_token_ms" not in T:
                    T["llm_first_token_ms"] = round((time.time() - t_llm) * 1000)
                    T["prefill_tokens"] = self.m.last_prefill
                out += piece
                if "<" in out:
                    continue
                buf += piece
                while (c := cut(buf)):
                    p, buf = c
                    if p.strip():
                        await speech_q.put(p)
            spoken = out.split("<", 1)[0]
            if buf.strip() and "<" not in buf:
                await speech_q.put(buf)
            spoken_all += spoken
            calls = parse_calls(out)
            if not calls or cancel.is_set():
                break
            msgs.append({"role": "assistant", "content": spoken.strip(),
                         "tool_calls": [{"type": "function", "function": {"name": n, "arguments": a}} for n, a in calls]})
            for n, a in calls:
                if done and n == done[0]:  # already done by the command matcher: don't do it twice
                    msgs.append({"role": "tool", "content": done[2]}); continue
                t = time.time(); res = await self.call_tool(n, a)
                tools_used.append({"tool": n, "args": a, "result": res[:200], "ms": round((time.time() - t) * 1000)})
                msgs.append({"role": "tool", "content": res})
        await speech_q.put(None)
        if self.memory_changed:  # the new memory's prompt start, cached while the pet speaks
            asyncio.ensure_future(self.m.warm_prefix(self.tools, self.system))
        await sender
        T["tools"] = tools_used; T["said"] = spoken_all.strip(); T["interrupted"] = cancel.is_set()
        if cancel.is_set() and T.get("memory", {}).get("op") == "save" and not spoken_all.strip():
            # Merged with what came next before the pet said anything: the next turn saves it whole.
            if self.memory.remove_exact(T["memory"]["fact"]):
                self.system = SYSTEM + self.memory.prompt_block()
                T["memory"]["undone"] = True
        if spoken_all.strip():
            self.history += [{"role": "user", "content": user}, {"role": "assistant", "content": spoken_all.strip()}]
            if len(self.history) > 16:
                del self.history[:-8]  # trim in one go, rarely; the cache is rebuilt below
            # The conversation up to its last user message is a prefix of the next prompt.
            if self.memory_changed:
                # From the next turn on, the system prompt has the new memory: cache it now, between turns.
                self.memory_changed = False; self.system_in_use = self.system
            self.m.warm([{"role": "system", "content": self.system_in_use}] + self.history[:-1], self.tools, self.snaps)
        log.info("%s: turn %s", self.peer, json.dumps(T, ensure_ascii=False))
        with open(os.path.join(HERE, "results", "server_turns.jsonl"), "a") as f:
            f.write(json.dumps({"t": time.strftime("%Y-%m-%d %H:%M:%S"), **T}, ensure_ascii=False) + "\n")

    async def sender(self, q, cancel, T, t0):
        """Speak the pieces in order: TTS -> 60 ms Opus frames, sent at playback pace + lead."""
        n = OUT_SR * FRAME_MS // 1000
        t_start = None; sent_s = 0.0; rest = np.zeros(0, np.float32)
        while (text := await q.get()) is not None:
            text = clean_for_tts(text)
            if not text or cancel.is_set():
                continue
            first_chunk = True
            async for chunk in self.m.speak(text, cancel, self.voice):
                if cancel.is_set():
                    break
                if t_start is None:
                    self.speaking = True; self.turn_audio = None
                    await self.send({"type": "tts", "state": "start"})
                    t_start = time.time()
                    T["first_audio_ms"] = round((t_start - t0) * 1000)
                if first_chunk:
                    await self.send({"type": "tts", "state": "sentence_start", "text": text}); first_chunk = False
                rest = np.concatenate([rest, chunk])
                while len(rest) >= n and not cancel.is_set():
                    frame, rest = rest[:n], rest[n:]
                    ahead = sent_s - (time.time() - t_start)
                    if ahead > ARGS.lead_ms / 1000:
                        await asyncio.sleep(ahead - ARGS.lead_ms / 1000)
                    pcm16 = (np.clip(frame, -1, 1) * 32767).astype(np.int16).tobytes()
                    await self.ws.send_bytes(self.enc.encode(pcm16, n))
                    sent_s += FRAME_MS / 1000
        if t_start is not None and not cancel.is_set():
            if len(rest):
                frame = np.pad(rest, (0, n - len(rest)))
                await self.ws.send_bytes(self.enc.encode((frame * 32767).astype(np.int16).tobytes(), n))
                sent_s += FRAME_MS / 1000
            # Let the device play what it has, then go back to listening.
            await asyncio.sleep(max(0.0, sent_s - (time.time() - t_start)))
            if self.speaking and not cancel.is_set():
                self.speaking = False
                await self.send({"type": "tts", "state": "stop"})
        T["spoken_s"] = round(sent_s, 2)


# ---------------------------------------------------------------------------- HTTP

def lan_ip():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("10.255.255.255", 1)); return s.getsockname()[0]
    except OSError:
        return "127.0.0.1"
    finally:
        s.close()


async def ota(request):
    # The board asked by name (caccagotchi.local) or by IP: hand it this Mac's IP on the interface
    # it reached, so the conversation connects without another name lookup.
    sock = request.transport.get_extra_info("sockname") if request.transport else None
    host = sock[0] if sock and sock[0] not in ("0.0.0.0", "::") else lan_ip()
    tz = -time.timezone // 60 if not time.localtime().tm_isdst else -time.altzone // 60
    body = {"websocket": {"url": f"ws://{host}:{ARGS.port}/xiaozhi/v1/", "token": "voicelab", "version": 1},
            "server_time": {"timestamp": int(time.time() * 1000), "timezone_offset": tz}}
    log.info("OTA query from %s (%s)", request.remote, request.headers.get("User-Agent", "?"))
    return web.json_response(body)


async def ota_activate(request):
    return web.json_response({})


async def ws_handler(request):
    ws = web.WebSocketResponse(heartbeat=30, max_msg_size=1 << 20)
    await ws.prepare(request)
    peer = f"{request.remote} {request.headers.get('Device-Id', '?')}"
    log.info("%s: connected (protocol %s)", peer, request.headers.get("Protocol-Version", "1"))
    s = Session(ws, request.app["models"], request.app["vad"], request.app["smart"], peer,
                request.headers.get("Device-Id", "unknown"))
    try:
        async for msg in ws:
            if msg.type == WSMsgType.TEXT:
                try:
                    await s.on_text(json.loads(msg.data))
                except ValueError:
                    pass
            elif msg.type == WSMsgType.BINARY:
                await s.on_audio(msg.data)
    finally:
        s.cancel.set()
        log.info("%s: disconnected", peer)
    return ws


async def advertise(app):
    """<name>.local -> this Mac, via macOS's own Bonjour (dns-sd), re-registered if the IP changes."""
    async def loop():
        proc, ip = None, None
        while True:
            now = lan_ip()
            if now != ip:
                if proc:
                    proc.terminate()
                ip = now
                proc = await asyncio.create_subprocess_exec(
                    "dns-sd", "-P", "CaccaGotchi voice server", "_http._tcp", "local", str(ARGS.port),
                    f"{ARGS.name}.local", ip, "path=/xiaozhi/ota/",
                    stdout=asyncio.subprocess.DEVNULL, stderr=asyncio.subprocess.DEVNULL)
                app["dns_sd"] = proc
                log.info("advertised %s.local -> %s", ARGS.name, ip)
            await asyncio.sleep(30)
    app["advertise"] = asyncio.ensure_future(loop())
    yield
    app["advertise"].cancel()
    if app.get("dns_sd"):
        app["dns_sd"].terminate()


def main():
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(message)s", datefmt="%H:%M:%S")
    os.makedirs(os.path.join(HERE, "results"), exist_ok=True)
    app = web.Application()
    app["models"] = Models(); app["vad"] = Silero(); app["smart"] = SmartTurn()
    app.router.add_post("/xiaozhi/ota/", ota)
    app.router.add_post("/xiaozhi/ota/activate", ota_activate)
    app.router.add_get("/xiaozhi/v1/", ws_handler)
    app.cleanup_ctx.append(advertise)
    log.info("ready. OTA URL for the board: http://%s.local:%d/xiaozhi/ota/ (or http://%s:%d/xiaozhi/ota/)",
             ARGS.name, ARGS.port, lan_ip(), ARGS.port)
    web.run_app(app, host=ARGS.host, port=ARGS.port, print=None)


if __name__ == "__main__":
    main()
