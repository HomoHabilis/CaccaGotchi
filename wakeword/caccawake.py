#!/usr/bin/env python3
"""CaccaGotchi wake word trainer (microWakeWord, Italian).

Every heavy step runs as its own process ("python caccawake.py <step>"), so
pip upgrades never need a Colab "restart session" and "Run all" just works.

Steps, in order:
  samples   Italian TTS clips: the wake word, sound-alike phrases, everyday
            Italian sentences, plus your own recordings if you added any
  augdata   room echoes (MIT RIR), noise (AudioSet) and music (FMA) for
            augmentation, and kahrendt's ready-made negative features
  features  augmented spectrograms for every clip set
  train     trains the model (mixednet) and tests the quantized streaming model
  export    picks the probability cutoff, writes <name>.tflite + <name>.json

Settings come from config.json (written by the notebook's first cells).
The CaccaGotchi notebook embeds this file; edit it here, then run
wakeword/build_notebook.py to refresh the notebook.
"""

import argparse
import asyncio
import concurrent.futures as cf
import glob
import json
import math
import os
import random
import re
import shutil
import subprocess
import sys
import tarfile
import time
import urllib.request
import wave
import zipfile

WORK = os.environ.get("CACCAWAKE_WORK", "/content/work")
MWW_DIR = os.environ.get("CACCAWAKE_MWW", "/content/microWakeWord")
MWW_COMMIT = "4665173cd35f1cff9a61e06fc427f124766c488e"
HF = "https://huggingface.co"
SR = 16000

# Default settings; config.json overrides any of them.
DEFAULTS = {
    "wake_word": "Ciao CaccaGotchi",
    "model_name": "ciao_caccagotchi",
    # How the TTS voices should say it. Italian reads "Gotchi" as "gotki",
    # so the spellings write the sound instead.
    "spellings": ["Ciao Caccagòcci", "Ciao, Caccagòcci!", "Ciao Cacca gòcci", "ciao caccagòcci?"],
    "confusables": [],
    "sentences": [],
    "positive_samples": 6000,
    "confusable_samples": 3000,
    "sentence_samples": 1200,
    "training_steps": 15000,
    "negative_class_weight": 25,
    "target_false_accepts_per_hour": 0.5,
    "use_edge_tts": True,
    "use_english_multispeaker": True,
    "recordings_dir": "",
    "output_dir": "/content/output",
    "author": "CaccaGotchi",
    "seed": 1234,
}

# Words and phrases that sound close but must NOT wake the pet.
DEFAULT_CONFUSABLES = [
    "ciao", "ciao ciao", "ciao a tutti", "ciao cacca", "ciao bella", "ciao bello",
    "ciao mamma", "ciao papà", "ciao ragazzi", "ciao amore", "ciao Carlotta",
    "ciao Gucci", "ciao gnocchi", "ciao Tamagotchi", "Tamagotchi", "cacca",
    "che schifo la cacca", "hai fatto la cacca?", "caccia", "a caccia di gocce",
    "goccia", "gocce", "gocci", "biscotti", "giocattolo", "pacca", "vacca",
    "Cacciari", "caccole", "ciao Nicola", "ciao Lucia", "ciao Jacopo",
    "ciao come stai", "ciao a dopo", "ok Google", "Alexa", "ehi Siri",
    "cappuccino", "tocca a te", "gatto", "ciao gatto", "ciao Kakà",
]

# Everyday Italian speech the pet will hear around the house.
DEFAULT_SENTENCES = [
    "Buongiorno, hai dormito bene stanotte?",
    "Passami il sale per favore.",
    "Stasera mangiamo la pizza con gli amici.",
    "Dove hai messo le chiavi della macchina?",
    "Domani piove, prendi l'ombrello.",
    "Ciao, ci vediamo dopo al bar.",
    "Il gatto dorme sul divano da tutto il pomeriggio.",
    "Hai visto la partita ieri sera?",
    "Devo comprare il latte e il pane.",
    "Che ore sono adesso?",
    "Accendi la luce in cucina, per favore.",
    "Non trovo più il telefono, mi chiami?",
    "Mettiamo un po' di musica.",
    "La riunione è stata spostata a giovedì.",
    "Facciamo una passeggiata al parco?",
    "Ho fame, cosa c'è per cena?",
    "Il bambino deve fare la cacca, dov'è il bagno?",
    "Ciao nonna, come stai oggi?",
    "Questa settimana sono molto stanco.",
    "Apri la finestra, fa caldo qui dentro.",
    "Il treno è in ritardo di venti minuti.",
    "Mi piace molto questo film.",
    "Hai fatto i compiti di matematica?",
    "Ci vediamo domenica a pranzo dalla mamma.",
    "Il caffè è pronto, lo vuoi con lo zucchero?",
    "Ciao ragazzi, che cosa state facendo?",
    "Spegni la televisione, è tardi.",
    "Quanto costa questo vestito?",
    "Andiamo al mare quest'estate?",
    "Ho dimenticato di chiamare il dottore.",
    "Il cane vuole uscire, lo porti tu?",
    "Oggi il cielo è proprio sereno.",
    "Scusa, puoi ripetere per favore?",
    "Che bello, è arrivato il pacco!",
    "Ti ho comprato un regalo per il compleanno.",
    "Dobbiamo pulire la casa prima che arrivino gli ospiti.",
    "La pasta è quasi cotta, apparecchia la tavola.",
    "Sono arrivato, ti aspetto sotto casa.",
    "Hai sentito che bel rumore fa la pioggia?",
    "Questa canzone mi ricorda le vacanze.",
    "Il giocattolo nuovo è sul tavolo.",
    "Prendi le gocce per la tosse prima di dormire.",
    "Ciao, sono io, mi apri la porta?",
    "Domani mattina mi sveglio alle sette.",
    "Che schifo, il cane ha fatto la cacca sul tappeto!",
    "Vuoi un biscotto o un pezzo di torta?",
    "Mamma mia, che traffico stamattina.",
    "Ho letto un libro bellissimo.",
    "Dai, sbrigati, siamo in ritardo!",
    "Buonanotte, sogni d'oro.",
]

PIPER_VERSION = "1.9.0"
EDGE_TTS_VERSION = "7.4.2"


# --------------------------------------------------------------------------
# helpers
# --------------------------------------------------------------------------

def log(*a):
    print(time.strftime("[%H:%M:%S]"), *a, flush=True)


def load_config(path):
    cfg = dict(DEFAULTS)
    if path and os.path.exists(path):
        with open(path) as f:
            cfg.update({k: v for k, v in json.load(f).items() if v is not None})
    if not cfg["confusables"]:
        cfg["confusables"] = DEFAULT_CONFUSABLES
    if not cfg["sentences"]:
        cfg["sentences"] = DEFAULT_SENTENCES
    return cfg


def download(url, dest, tries=4):
    if os.path.exists(dest) and os.path.getsize(dest) > 0:
        return dest
    os.makedirs(os.path.dirname(dest) or ".", exist_ok=True)
    tmp = dest + ".part"
    for i in range(tries):
        try:
            log("download", url)
            req = urllib.request.Request(url, headers={"User-Agent": "caccawake/1"})
            with urllib.request.urlopen(req, timeout=120) as r, open(tmp, "wb") as f:
                shutil.copyfileobj(r, f, 1 << 20)
            os.replace(tmp, dest)
            return dest
        except Exception as e:  # noqa: BLE001
            log(f"  failed ({e}); retry {i + 1}/{tries}")
            time.sleep(5 * (i + 1))
    raise RuntimeError(f"could not download {url}")


def write_wav(path, audio):
    """audio: float array in [-1, 1] at 16 kHz."""
    import numpy as np

    pcm = (np.clip(audio, -1.0, 1.0) * 32767).astype(np.int16)
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(SR)
        w.writeframes(pcm.tobytes())


def to_16k(audio, sr):
    import numpy as np
    from scipy.signal import resample_poly

    audio = np.asarray(audio, dtype=np.float32)
    if audio.ndim > 1:
        audio = audio.mean(axis=1)
    if sr != SR:
        g = math.gcd(int(sr), SR)
        audio = resample_poly(audio, SR // g, int(sr) // g).astype(np.float32)
    return audio


def trim_silence(audio, rel_db=-40.0, pad_s=0.04):
    """Cut leading/trailing silence (relative to the clip's peak)."""
    import numpy as np

    if audio.size == 0:
        return audio
    frame = int(0.01 * SR)
    n = audio.size // frame
    if n == 0:
        return audio
    energy = np.sqrt((audio[: n * frame].reshape(n, frame) ** 2).mean(axis=1) + 1e-12)
    thresh = energy.max() * (10 ** (rel_db / 20))
    voiced = np.where(energy > thresh)[0]
    if voiced.size == 0:
        return audio[:0]
    pad = int(pad_s * SR)
    start = max(0, voiced[0] * frame - pad)
    end = min(audio.size, (voiced[-1] + 1) * frame + pad)
    return audio[start:end]


def normalize(audio, peak=0.9):
    import numpy as np

    m = float(np.abs(audio).max()) if audio.size else 0.0
    return audio * (peak / m) if m > 1e-4 else audio


_FFMPEG = None


def ffmpeg_bin():
    """System ffmpeg, else the one bundled with the imageio-ffmpeg package (Mac)."""
    global _FFMPEG
    if _FFMPEG is None:
        _FFMPEG = shutil.which("ffmpeg")
        if not _FFMPEG:
            import imageio_ffmpeg

            _FFMPEG = imageio_ffmpeg.get_ffmpeg_exe()
    return _FFMPEG


def ffmpeg_decode(path_or_bytes):
    """Decode any audio file (or bytes) to 16 kHz mono float32 with ffmpeg."""
    import numpy as np

    if isinstance(path_or_bytes, (bytes, bytearray)):
        src, data = "pipe:0", bytes(path_or_bytes)
    else:
        src, data = path_or_bytes, None
    p = subprocess.run(
        [ffmpeg_bin(), "-nostdin", "-loglevel", "error", "-i", src, "-ac", "1", "-ar", str(SR),
         "-f", "s16le", "pipe:1"],
        input=data, capture_output=True, check=True,
    )
    return np.frombuffer(p.stdout, dtype=np.int16).astype(np.float32) / 32768.0


def count_wavs(d):
    return len(glob.glob(os.path.join(d, "*.wav")))


def ram_bytes():
    try:
        return os.sysconf("SC_PAGE_SIZE") * os.sysconf("SC_PHYS_PAGES")
    except (ValueError, OSError):
        return 12 * 1024**3


# --------------------------------------------------------------------------
# step: samples (text-to-speech)
# --------------------------------------------------------------------------

def piper_voice_list(lang="it_IT"):
    """Return [(name, onnx_url, json_url, num_speakers)] for a language."""
    path = download(f"{HF}/rhasspy/piper-voices/resolve/main/voices.json",
                    os.path.join(WORK, "piper", "voices.json"))
    with open(path) as f:
        voices = json.load(f)
    out = []
    for key, info in voices.items():
        code = info.get("language", {}).get("code", "")
        if code != lang:
            continue
        files = [p for p in info.get("files", {}) if p.endswith(".onnx")]
        if not files:
            continue
        url = f"{HF}/rhasspy/piper-voices/resolve/main/{files[0]}"
        out.append((key, url, url + ".json", int(info.get("num_speakers", 1))))
    return sorted(out)


def fetch_piper_voice(name, url, json_url):
    d = os.path.join(WORK, "piper")
    onnx = download(url, os.path.join(d, name + ".onnx"))
    download(json_url, onnx + ".json")
    return onnx


_PIPER = {}


def _piper_job(args):
    """Worker: synthesize one clip. args = (voice_path, num_speakers, text, phoneme_lang, out, seed)."""
    import numpy as np

    voice_path, num_speakers, text, lang, out, seed = args
    try:
        from piper_tts import PiperVoice, SynthesisConfig
        from piper_tts.phonemize_espeak import EspeakPhonemizer
    except ImportError:  # older piper-tts
        from piper import PiperVoice, SynthesisConfig
        from piper.phonemize_espeak import EspeakPhonemizer

    rng = random.Random(seed)
    if voice_path not in _PIPER:
        voice = PiperVoice.load(voice_path)
        try:  # one thread per worker: the pool already uses every core
            import onnxruntime as ort

            so = ort.SessionOptions()
            so.intra_op_num_threads = 1
            so.inter_op_num_threads = 1
            object.__setattr__(voice, "session", ort.InferenceSession(
                str(voice_path), sess_options=so, providers=["CPUExecutionProvider"]))
        except Exception:  # noqa: BLE001
            pass
        _PIPER[voice_path] = voice
    if "_espeak" not in _PIPER:
        _PIPER["_espeak"] = EspeakPhonemizer()
    voice = _PIPER[voice_path]
    syn = SynthesisConfig(
        speaker_id=rng.randrange(num_speakers) if num_speakers > 1 else None,
        length_scale=rng.uniform(0.8, 1.25),
        noise_scale=rng.uniform(0.45, 0.95),
        noise_w_scale=rng.uniform(0.5, 1.1),
        normalize_audio=True,
    )
    # Always phonemize as Italian, even for the English multi-speaker model:
    # it then speaks Italian sounds with hundreds of different voices.
    chunks = []
    for phonemes in _PIPER["_espeak"].phonemize(lang, text):
        if not phonemes:
            continue
        ids = voice.phonemes_to_ids(phonemes)
        audio = voice.phoneme_ids_to_audio(ids, syn)
        if isinstance(audio, tuple):
            audio = audio[0]
        chunks.append(np.asarray(audio, dtype=np.float32).reshape(-1))
    if not chunks:
        return 0
    audio = to_16k(np.concatenate(chunks), voice.config.sample_rate)
    audio = normalize(trim_silence(audio), rng.uniform(0.5, 0.95))
    if audio.size < 0.25 * SR:
        return 0
    write_wav(out, audio)
    return 1


def gen_piper(jobs, desc):
    """jobs: list of (voice_path, num_speakers, text, lang, out, seed)."""
    jobs = [j for j in jobs if not os.path.exists(j[4])]
    if not jobs:
        return
    workers = max(1, os.cpu_count() or 1)
    log(f"{desc}: {len(jobs)} clips with {workers} processes")
    done, t0 = 0, time.time()
    import multiprocessing as mp

    # macOS can't safely fork after native libraries start threads: spawn there.
    ctx = mp.get_context(os.environ.get("CACCAWAKE_MP") or ("spawn" if sys.platform == "darwin" else "fork"))
    with ctx.Pool(workers) as pool:
        for i, _ in enumerate(pool.imap_unordered(_piper_job, jobs, chunksize=8), 1):
            done += 1
            if i % 500 == 0 or i == len(jobs):
                rate = i / max(1e-6, time.time() - t0)
                log(f"  {i}/{len(jobs)} ({rate:.1f}/s)")


async def _edge_main(jobs, concurrency=8):
    import edge_tts

    sem = asyncio.Semaphore(concurrency)
    ok = 0
    failures = 0

    async def one(job):
        nonlocal ok, failures
        voice, text, rate, pitch, out, seed = job
        async with sem:
            for attempt in range(3):
                try:
                    buf = bytearray()
                    comm = edge_tts.Communicate(text, voice, rate=rate, pitch=pitch)

                    async def fetch():
                        async for chunk in comm.stream():
                            if chunk.get("type") == "audio":
                                buf.extend(chunk["data"])

                    # A request that hangs must not stall the whole run.
                    await asyncio.wait_for(fetch(), timeout=20)
                    if not buf:
                        raise RuntimeError("no audio")
                    audio = await asyncio.to_thread(ffmpeg_decode, bytes(buf))
                    rng = random.Random(seed)
                    audio = normalize(trim_silence(audio), rng.uniform(0.5, 0.95))
                    if audio.size >= 0.25 * SR:
                        write_wav(out, audio)
                        ok += 1
                    return
                except Exception:  # noqa: BLE001
                    await asyncio.sleep(1 + attempt * 2)
            failures += 1

    for i in range(0, len(jobs), 100):
        t0 = time.time()
        await asyncio.gather(*(one(j) for j in jobs[i:i + 100]))
        log(f"  edge-tts {min(i + 100, len(jobs))}/{len(jobs)} (ok {ok}, failed {failures})")
        if (i >= 200 and ok == 0) or failures > max(50, ok):
            log("  edge-tts is not answering well; skipping it")
            break
        if time.time() - t0 > 240:
            log("  edge-tts is too slow right now; continuing with the clips made so far")
            break
    return ok


def edge_voices():
    import edge_tts

    async def _list():
        return await edge_tts.list_voices()

    voices = asyncio.run(_list())
    ita = [v["ShortName"] for v in voices if v.get("Locale", "").startswith("it-")]
    multi = [v["ShortName"] for v in voices if "Multilingual" in v.get("ShortName", "")]
    return ita, multi


def gen_edge(texts, n, outdir, prefix, seed):
    if n <= 0:
        return 0
    try:
        ita, multi = edge_voices()
    except Exception as e:  # noqa: BLE001
        log(f"edge-tts unavailable ({e}); skipping")
        return 0
    voices = ita * 3 + multi  # native Italian voices get more weight
    if not voices:
        log("edge-tts lists no Italian voices; skipping")
        return 0
    log(f"edge-tts voices: {len(ita)} Italian + {len(multi)} multilingual")
    rng = random.Random(seed)
    jobs = []
    for i in range(n):
        out = os.path.join(outdir, f"{prefix}_{i:05d}.wav")
        if os.path.exists(out):
            continue
        rate = f"{rng.randint(-20, 25):+d}%"
        pitch = f"{rng.randint(-12, 12):+d}Hz"
        jobs.append((rng.choice(voices), rng.choice(texts), rate, pitch, out, rng.randrange(1 << 30)))
    if not jobs:
        return 0
    return asyncio.run(_edge_main(jobs))


def split_recording(audio, min_s=0.4, max_s=3.0):
    """Split a recording with several takes into one clip per take."""
    import numpy as np

    frame = int(0.02 * SR)
    n = audio.size // frame
    if n == 0:
        return []
    e = np.sqrt((audio[: n * frame].reshape(n, frame) ** 2).mean(axis=1) + 1e-12)
    floor = np.percentile(e, 20)
    thresh = max(floor * 4, e.max() * 0.05)
    voiced = e > thresh
    segs, start, gap = [], None, 0
    for i, v in enumerate(voiced):
        if v:
            if start is None:
                start = i
            gap = 0
        elif start is not None:
            gap += 1
            if gap >= 15:  # 300 ms of silence ends a take
                segs.append((start, i - gap + 1))
                start, gap = None, 0
    if start is not None:
        segs.append((start, n))
    clips = []
    for s, e_ in segs:
        a = audio[max(0, s * frame - 1600): min(audio.size, e_ * frame + 1600)]
        if min_s * SR <= a.size <= max_s * SR:
            clips.append(a)
    return clips


def import_recordings(src, outdir):
    if not src or not os.path.isdir(src):
        return 0
    files = [p for p in glob.glob(os.path.join(src, "**", "*"), recursive=True) if os.path.isfile(p)]
    n = 0
    for p in sorted(files):
        try:
            audio = ffmpeg_decode(p)
        except Exception:  # noqa: BLE001
            log(f"  skip {os.path.basename(p)} (not audio)")
            continue
        takes = [audio] if audio.size <= 2.5 * SR else split_recording(audio)
        for t in takes:
            t = normalize(trim_silence(t), 0.8)
            if t.size >= 0.3 * SR:
                write_wav(os.path.join(outdir, f"rec_{n:04d}.wav"), t)
                n += 1
    log(f"your recordings: {n} takes from {len(files)} files")
    return n


def step_samples(cfg):
    rng = random.Random(cfg["seed"])
    pos = os.path.join(WORK, "samples", "positive")
    conf = os.path.join(WORK, "samples", "confusable")
    sent = os.path.join(WORK, "samples", "sentences")
    rec = os.path.join(WORK, "samples", "recordings")
    for d in (pos, conf, sent, rec):
        os.makedirs(d, exist_ok=True)

    # Voices: every Italian Piper voice + (optionally) the 904-speaker English
    # LibriTTS voice driven with Italian phonemes for speaker variety.
    voices = []
    for name, url, jurl, spk in piper_voice_list("it_IT"):
        voices.append((fetch_piper_voice(name, url, jurl), spk, name))
    log("Italian Piper voices:", [v[2] for v in voices])
    if not voices:
        raise RuntimeError("no Italian Piper voices found")
    multi = []
    if cfg["use_english_multispeaker"]:
        try:
            for name, url, jurl, spk in piper_voice_list("en_US"):
                if "libritts_r" in name and spk > 1:
                    multi.append((fetch_piper_voice(name, url, jurl), spk, name))
                    break
        except Exception as e:  # noqa: BLE001
            log(f"multi-speaker voice unavailable ({e})")

    def plan(texts, n, outdir, prefix, use_edge):
        """Share n clips between Piper Italian, Piper multi-speaker and edge-tts."""
        n_edge = int(n * 0.25) if (use_edge and cfg["use_edge_tts"]) else 0
        n_multi = int(n * 0.45) if multi else 0
        n_piper = n - n_edge - n_multi
        jobs = []
        for i in range(n_piper):
            v = rng.choice(voices)
            jobs.append((v[0], v[1], rng.choice(texts), "it",
                         os.path.join(outdir, f"{prefix}_it_{i:05d}.wav"), rng.randrange(1 << 30)))
        for i in range(n_multi):
            v = multi[0]
            jobs.append((v[0], v[1], rng.choice(texts), "it",
                         os.path.join(outdir, f"{prefix}_mx_{i:05d}.wav"), rng.randrange(1 << 30)))
        return jobs, n_edge

    j1, e1 = plan(cfg["spellings"], cfg["positive_samples"], pos, "pos", True)
    j2, e2 = plan(cfg["confusables"], cfg["confusable_samples"], conf, "conf", True)
    j3, e3 = plan(cfg["sentences"], cfg["sentence_samples"], sent, "sent", True)
    gen_piper(j1, "wake word (Piper)")
    gen_piper(j2, "sound-alikes (Piper)")
    gen_piper(j3, "Italian sentences (Piper)")
    if e1 or e2 or e3:
        log("edge-tts: wake word")
        gen_edge(cfg["spellings"], e1, pos, "pos_edge", cfg["seed"] + 1)
        log("edge-tts: sound-alikes")
        gen_edge(cfg["confusables"], e2, conf, "conf_edge", cfg["seed"] + 2)
        log("edge-tts: sentences")
        gen_edge(cfg["sentences"], e3, sent, "sent_edge", cfg["seed"] + 3)

    import_recordings(cfg.get("recordings_dir"), rec)

    durations = clip_durations(pos)
    log(f"clips: wake word {count_wavs(pos)}, sound-alikes {count_wavs(conf)}, "
        f"sentences {count_wavs(sent)}, your recordings {count_wavs(rec)}")
    if durations:
        durations.sort()
        p50 = durations[len(durations) // 2]
        p95 = durations[int(len(durations) * 0.95)]
        log(f"wake word length: median {p50:.2f} s, 95% under {p95:.2f} s")
    if count_wavs(pos) < 500:
        raise RuntimeError("too few wake word clips were generated; see the log above")


def clip_durations(d):
    out = []
    for p in glob.glob(os.path.join(d, "*.wav")):
        try:
            with wave.open(p) as w:
                out.append(w.getnframes() / w.getframerate())
        except Exception:  # noqa: BLE001
            pass
    return out


# --------------------------------------------------------------------------
# step: augdata (noise, echoes, negative features)
# --------------------------------------------------------------------------

def _convert_many(paths, outdir, max_s=None):
    os.makedirs(outdir, exist_ok=True)

    def one(p):
        out = os.path.join(outdir, os.path.splitext(os.path.basename(p))[0] + ".wav")
        if os.path.exists(out):
            return 1
        try:
            a = ffmpeg_decode(p)
            if max_s:
                a = a[: int(max_s * SR)]
            if a.size > 0.1 * SR:
                write_wav(out, a)
                return 1
        except Exception:  # noqa: BLE001
            pass
        return 0

    with cf.ThreadPoolExecutor(max(2, (os.cpu_count() or 2) * 2)) as ex:
        n = sum(ex.map(one, paths))
    return n


def parquet_audio_to_wavs(pq_path, outdir, prefix, max_s=None):
    """Decode the audio column of a Hugging Face parquet file into 16 kHz wavs."""
    import pyarrow.parquet as pqm

    os.makedirs(outdir, exist_ok=True)
    f = pqm.ParquetFile(pq_path)
    col = next((c for c in f.schema_arrow.names if c.lower() == "audio"), None)
    if col is None:
        return 0
    n = 0

    def one(item):
        i, row = item
        data = row.get("bytes") if isinstance(row, dict) else None
        if not data:
            return 0
        out = os.path.join(outdir, f"{prefix}_{i:06d}.wav")
        if os.path.exists(out):
            return 1
        try:
            a = ffmpeg_decode(data)
            if max_s:
                a = a[: int(max_s * SR)]
            if a.size > 0.1 * SR:
                write_wav(out, a)
                return 1
        except Exception:  # noqa: BLE001
            pass
        return 0

    i = 0
    with cf.ThreadPoolExecutor(max(2, (os.cpu_count() or 2) * 2)) as ex:
        for batch in f.iter_batches(batch_size=256, columns=[col]):
            rows = batch.column(0).to_pylist()
            n += sum(ex.map(one, enumerate(rows, start=i)))
            i += len(rows)
    return n


def get_rirs():
    out = os.path.join(WORK, "aug", "mit_rirs")
    if os.path.isdir(out) and count_wavs(out) > 100:
        return
    os.makedirs(out, exist_ok=True)
    from huggingface_hub import snapshot_download

    d = snapshot_download("davidscripka/MIT_environmental_impulse_responses", repo_type="dataset",
                          local_dir=os.path.join(WORK, "aug", "mit_rirs_src"))
    audio_files = [p for p in glob.glob(os.path.join(d, "**", "*"), recursive=True)
                   if p.lower().endswith((".wav", ".flac", ".mp3", ".ogg"))]
    n = _convert_many(audio_files, out) if audio_files else 0
    # Some dataset revisions store audio inside parquet files.
    for k, pq in enumerate(sorted(glob.glob(os.path.join(d, "**", "*.parquet"), recursive=True))):
        n += parquet_audio_to_wavs(pq, out, f"rir{k}")
    log(f"room echoes: {count_wavs(out)} impulse responses")


def get_audioset():
    out = os.path.join(WORK, "aug", "audioset_16k")
    if os.path.isdir(out) and count_wavs(out) > 100:
        return
    # One ~700 MB shard of AudioSet's balanced set (~500 ten-second clips of
    # everyday sounds). The dataset is stored as parquet since 2025.
    pq = download(f"{HF}/datasets/agkphysics/AudioSet/resolve/main/data/bal_train/09.parquet",
                  os.path.join(WORK, "aug", "audioset_bal_train_09.parquet"))
    n = parquet_audio_to_wavs(pq, out, "audioset")
    log(f"noise: {n} AudioSet clips")
    os.remove(pq)


def get_fma():
    out = os.path.join(WORK, "aug", "fma_16k")
    if os.path.isdir(out) and count_wavs(out) > 100:
        return
    z = download(f"{HF}/datasets/mchl914/fma_xsmall/resolve/main/fma_xs.zip",
                 os.path.join(WORK, "aug", "fma_xs.zip"))
    src = os.path.join(WORK, "aug", "fma_src")
    with zipfile.ZipFile(z) as f:
        f.extractall(src)
    files = glob.glob(os.path.join(src, "**", "*.mp3"), recursive=True)
    n = _convert_many(files, out)
    log(f"music: {n} FMA clips")
    shutil.rmtree(src, ignore_errors=True)
    os.remove(z)


def get_negatives():
    root = os.path.join(WORK, "negative_datasets")
    os.makedirs(root, exist_ok=True)
    for name in ["dinner_party", "dinner_party_eval", "no_speech", "speech"]:
        if os.path.isdir(os.path.join(root, name)):
            continue
        z = download(f"{HF}/datasets/kahrendt/microwakeword/resolve/main/{name}.zip",
                     os.path.join(root, name + ".zip"))
        with zipfile.ZipFile(z) as f:
            f.extractall(root)
        os.remove(z)
        log(f"negative features: {name} ready")


def step_augdata(cfg):
    jobs = [get_rirs, get_audioset, get_fma, get_negatives]
    # Noise and music are nice to have; echoes and negatives are required.
    optional = {"get_audioset", "get_fma"}
    errors = []
    with cf.ThreadPoolExecutor(len(jobs)) as ex:
        futs = {ex.submit(j): j.__name__ for j in jobs}
        for f in cf.as_completed(futs):
            name = futs[f]
            try:
                f.result()
                log(f"{name} done")
            except Exception as e:  # noqa: BLE001
                if name in optional:
                    log(f"{name} failed ({e}); continuing without it")
                else:
                    errors.append(f"{name}: {e}")
    if errors:
        raise RuntimeError("; ".join(errors))


# --------------------------------------------------------------------------
# step: features
# --------------------------------------------------------------------------

class FileClips:
    """Drop-in for microwakeword.audio.clips.Clips that reads 16 kHz wav files
    directly (no `datasets` audio decoding, which needs torchcodec on Colab)."""

    def __init__(self, paths, seed=10, split_count=0.1, all_splits=False):
        paths = sorted(paths)
        random.Random(seed).shuffle(paths)
        k = max(1, int(len(paths) * split_count)) if len(paths) >= 20 else 0
        if all_splits or k == 0:
            self.split = {"train": paths, "validation": paths, "test": paths}
        else:
            self.split = {"test": paths[:k], "validation": paths[k:2 * k], "train": paths[2 * k:]}
        self.paths = paths

    @staticmethod
    def _load(p):
        import numpy as np
        import soundfile as sf

        a, sr = sf.read(p, dtype="float32", always_2d=False)
        return to_16k(a, sr) if sr != SR or np.ndim(a) > 1 else a

    def audio_generator(self, split=None, repeat=1):
        lst = self.paths if split is None else self.split[split]
        for _ in range(repeat):
            for p in lst:
                yield self._load(p)

    def get_random_clip(self):
        return self._load(random.choice(self.paths))

    def random_audio_generator(self, max_clips=math.inf):
        while max_clips > 0:
            max_clips -= 1
            yield self.get_random_clip()


def make_augmenter():
    from microwakeword.audio.augmentation import Augmentation

    aug = os.path.join(WORK, "aug")
    backgrounds = [p for p in (os.path.join(aug, "fma_16k"), os.path.join(aug, "audioset_16k")) if count_wavs(p)]
    rirs = [p for p in (os.path.join(aug, "mit_rirs"),) if count_wavs(p)]
    return Augmentation(
        augmentation_duration_s=3.2,
        augmentation_probabilities={
            "SevenBandParametricEQ": 0.15,
            "TanhDistortion": 0.1,
            "PitchShift": 0.2,
            "BandStopFilter": 0.1,
            "AddColorNoise": 0.2,
            "AddBackgroundNoise": 0.8,
            "Gain": 1.0,
            "GainTransition": 0.2,
            "RIR": 0.5,
        },
        impulse_paths=rirs,
        background_paths=backgrounds,
        background_min_snr_db=-5,
        background_max_snr_db=15,
        min_jitter_s=0.195,
        max_jitter_s=0.205,
    )


def write_features(clips, augmenter, out_root, reps):
    """reps: {"training": n, "validation": n, "testing": n}"""
    from mmap_ninja.ragged import RaggedMmap
    from microwakeword.audio.spectrograms import SpectrogramGeneration

    names = {"training": "train", "validation": "validation", "testing": "test"}
    for split, rep in reps.items():
        out = os.path.join(out_root, split, "wakeword_mmap")
        if os.path.isdir(out) and os.listdir(out):
            continue
        shutil.rmtree(out, ignore_errors=True)
        os.makedirs(os.path.dirname(out), exist_ok=True)
        gen = SpectrogramGeneration(clips=clips, augmenter=augmenter, step_ms=10,
                                    slide_frames=1 if split == "testing" else 10)
        log(f"  {out_root.split('/')[-1]}/{split}")
        RaggedMmap.from_generator(out_dir=out, batch_size=100, verbose=False,
                                  sample_generator=gen.spectrogram_generator(split=names[split], repeat=rep))


def shrink_ambient(cfg):
    """Keep only as much of the long 'dinner party' evaluation audio as fits in
    RAM: microWakeWord loads it whole, which crashes a free 12 GB Colab."""
    from mmap_ninja.ragged import RaggedMmap

    src_root = os.path.join(WORK, "negative_datasets", "dinner_party_eval")
    dst_root = os.path.join(WORK, "features", "ambient_eval")
    if os.path.isdir(dst_root):
        return
    budget = ram_bytes() * 0.12
    clip_frames = int(choose_clip_duration(cfg) / 10) + 60
    for split in ("validation_ambient", "testing_ambient"):
        for mm in sorted(glob.glob(os.path.join(src_root, split, "*mmap"))):
            src = RaggedMmap(mm)
            keep, used, total_frames = [], 0.0, 0
            for i in range(len(src)):
                frames = src[i].shape[0]
                total_frames += frames
                # sliding windows every 30 frames, float32, ~3 copies in memory
                cost = (frames / 30.0) * clip_frames * 40 * 4 * 3
                if used + cost > budget and keep:
                    continue
                keep.append(i)
                used += cost
            kept_frames = sum(src[i].shape[0] for i in keep)
            dst = os.path.join(dst_root, split, os.path.basename(mm))
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            RaggedMmap.from_generator(out_dir=dst, batch_size=16, verbose=False,
                                      sample_generator=(src[i] for i in keep))
            log(f"  {split}: keeping {kept_frames / 360000:.2f} h of {total_frames / 360000:.2f} h "
                f"(RAM {ram_bytes() / 1024**3:.0f} GB)")


def step_features(cfg):
    sys.path.insert(0, MWW_DIR)
    random.seed(cfg["seed"])
    import numpy as np

    np.random.seed(cfg["seed"])
    augmenter = make_augmenter()
    feat = os.path.join(WORK, "features")
    s = os.path.join(WORK, "samples")
    log("features: wake word")
    write_features(FileClips(glob.glob(os.path.join(s, "positive", "*.wav"))), augmenter,
                   os.path.join(feat, "positive"), {"training": 2, "validation": 1, "testing": 1})
    recs = glob.glob(os.path.join(s, "recordings", "*.wav"))
    if recs:
        log(f"features: your {len(recs)} recordings")
        # Few clips: reuse them many times with different noise/echo each time.
        rep = max(2, min(40, 2000 // len(recs)))
        write_features(FileClips(recs, all_splits=True), augmenter, os.path.join(feat, "recordings"),
                       {"training": rep, "validation": 1, "testing": 1})
    log("features: sound-alikes")
    write_features(FileClips(glob.glob(os.path.join(s, "confusable", "*.wav"))), augmenter,
                   os.path.join(feat, "confusable"), {"training": 2, "validation": 1, "testing": 1})
    log("features: Italian sentences")
    write_features(FileClips(glob.glob(os.path.join(s, "sentences", "*.wav"))), augmenter,
                   os.path.join(feat, "sentences"), {"training": 1, "validation": 1, "testing": 1})
    log("features: evaluation audio")
    shrink_ambient(cfg)


# --------------------------------------------------------------------------
# step: train
# --------------------------------------------------------------------------

def choose_clip_duration(cfg):
    if cfg.get("clip_duration_ms"):
        return int(cfg["clip_duration_ms"])
    d = sorted(clip_durations(os.path.join(WORK, "samples", "positive")))
    if not d:
        return 1500
    p90 = d[int(len(d) * 0.9)]
    # The model must see the whole phrase; 1.5 s suits most wake words.
    ms = int(math.ceil((p90 + 0.25) * 10)) * 100
    return max(1300, min(2000, ms))


def step_train(cfg):
    import yaml

    cfg["clip_duration_ms"] = choose_clip_duration(cfg)
    log(f"model window: {cfg['clip_duration_ms']} ms")
    feat = os.path.join(WORK, "features")
    neg = os.path.join(WORK, "negative_datasets")
    w = cfg["negative_class_weight"]

    def fs(path, sampling, penalty, truth, trunc):
        return {"features_dir": path, "sampling_weight": sampling, "penalty_weight": penalty,
                "truth": truth, "truncation_strategy": trunc, "type": "mmap"}

    features = [
        fs(os.path.join(feat, "positive"), 2.0, 1.0, True, "truncate_start"),
        fs(os.path.join(neg, "speech"), 10.0, 1.0, False, "random"),
        fs(os.path.join(neg, "dinner_party"), 10.0, 1.0, False, "random"),
        fs(os.path.join(neg, "no_speech"), 5.0, 1.0, False, "random"),
        fs(os.path.join(feat, "confusable"), 4.0, 2.0, False, "truncate_start"),
        fs(os.path.join(feat, "sentences"), 3.0, 1.0, False, "random"),
        fs(os.path.join(feat, "ambient_eval"), 0.0, 1.0, False, "split"),
    ]
    if os.path.isdir(os.path.join(feat, "recordings")):
        features.append(fs(os.path.join(feat, "recordings"), 1.0, 1.0, True, "truncate_start"))

    steps = int(cfg["training_steps"])
    s1 = int(steps * 0.8)
    train_dir = os.path.join(WORK, "trained_models", cfg["model_name"])
    config = {
        "window_step_ms": 10,
        "train_dir": train_dir,
        "features": features,
        "training_steps": [s1, steps - s1],
        "positive_class_weight": [1, 1],
        "negative_class_weight": [w, w],
        "learning_rates": [0.001, 0.0002],
        "batch_size": 128,
        "time_mask_max_size": [5, 5],
        "time_mask_count": [1, 1],
        "freq_mask_max_size": [3, 3],
        "freq_mask_count": [1, 1],
        "eval_step_interval": int(cfg.get("eval_step_interval", 500)),
        "clip_duration_ms": cfg["clip_duration_ms"],
        # Keep the checkpoint with the best recall averaged over 0-2 false
        # wakes per hour (it already accounts for false wakes at every
        # cutoff). A hard false-wake target at cutoff 0.5 can lock in an
        # early, half-trained checkpoint.
        "target_minimization": 0.9,
        "minimization_metric": None,
        "maximization_metric": "average_viable_recall",
    }
    yml = os.path.join(WORK, "training_parameters.yaml")
    with open(yml, "w") as f:
        yaml.dump(config, f)
    with open(os.path.join(WORK, "clip_duration_ms"), "w") as f:
        f.write(str(cfg["clip_duration_ms"]))

    env = dict(os.environ)
    env["PYTHONPATH"] = MWW_DIR + os.pathsep + env.get("PYTHONPATH", "")
    env.setdefault("TF_CPP_MIN_LOG_LEVEL", "2")
    train_flag = "0" if cfg.get("retest") else "1"
    cmd = [sys.executable, "-u", "-m", "microwakeword.model_train_eval",
           "--training_config", yml,
           "--train", train_flag, "--restore_checkpoint", "1",
           "--test_tf_nonstreaming", "0", "--test_tflite_nonstreaming", "0",
           "--test_tflite_nonstreaming_quantized", "0", "--test_tflite_streaming", "0",
           "--test_tflite_streaming_quantized", "1",
           "--use_weights", cfg.get("use_weights", "best_weights"),
           "mixednet",
           "--pointwise_filters", "64,64,64,64",
           "--repeat_in_block", "1, 1, 1, 1",
           "--mixconv_kernel_sizes", "[5], [7,11], [9,15], [23]",
           "--residual_connection", "0,0,0,0",
           "--first_conv_filters", "32",
           "--first_conv_kernel_size", "5",
           "--stride", "3"]
    log("training (progress every few minutes; Colab may look idle in between)")
    p = subprocess.Popen(cmd, env=env, cwd=WORK, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         text=True, bufsize=1)
    # Keep the full log on disk; show only the progress lines.
    log_path = os.path.join(WORK, "train.log")
    show = re.compile(r"INFO:absl:(Step|So far|Saving|Converting|Testing|AUC|Cutoff|Restor|Loading|Final)")
    tail = []
    with open(log_path, "a") as full:
        for line in p.stdout:
            full.write(line)
            tail = (tail + [line])[-80:]
            if show.search(line) or "Traceback" in line or "Error" in line:
                print(line.replace("INFO:absl:", "  "), end="", flush=True)
    if p.wait() != 0:
        print("".join(tail))
        raise RuntimeError("training failed; see the log above")


# --------------------------------------------------------------------------
# step: export
# --------------------------------------------------------------------------

def parse_roc(path):
    rows = []
    with open(path) as f:
        for line in f:
            m = re.match(r"Cutoff ([\d.]+): frr=([\d.]+); faph=([\d.]+)", line.strip())
            if m:
                rows.append(tuple(float(x) for x in m.groups()))
    return rows


def pick_cutoff(rows, target_faph):
    ok = [r for r in rows if r[2] <= target_faph]
    if ok:
        # Among cutoffs that meet the false-wake target, take the highest one
        # that misses at most 2 points more wake words than the best: a
        # margin against the real room being noisier than the test audio.
        best_frr = min(r[1] for r in ok)
        best = max((r for r in ok if r[1] <= best_frr + 0.02), key=lambda r: r[0])
    elif rows:
        best = max(rows, key=lambda r: r[0])
    else:
        return 0.9, None, None
    return max(0.5, min(0.97, best[0])), best[1], best[2]


def step_export(cfg):
    train_dir = os.path.join(WORK, "trained_models", cfg["model_name"])
    folder = os.path.join(train_dir, "tflite_stream_state_internal_quant")
    tfl = os.path.join(folder, "stream_state_internal_quant.tflite")
    if not os.path.exists(tfl):
        raise RuntimeError(f"no model at {tfl}; did training finish?")
    roc = os.path.join(folder, "tflite_streaming_roc.txt")
    rows = parse_roc(roc) if os.path.exists(roc) else []
    cutoff, frr, faph = pick_cutoff(rows, float(cfg["target_false_accepts_per_hour"]))

    out = cfg["output_dir"]
    os.makedirs(out, exist_ok=True)
    name = cfg["model_name"]
    shutil.copy2(tfl, os.path.join(out, name + ".tflite"))
    manifest = {
        "type": "micro",
        "wake_word": cfg["wake_word"],
        "author": cfg["author"],
        "website": "https://github.com/HomoHabilis/CaccaGotchi",
        "model": name + ".tflite",
        "trained_languages": ["it"],
        "version": 2,
        "micro": {
            "probability_cutoff": round(cutoff, 2),
            "feature_step_size": 10,
            "sliding_window_size": 5,
            "tensor_arena_size": 30000,
            "minimum_esphome_version": "2024.7.0",
        },
    }
    with open(os.path.join(out, name + ".json"), "w") as f:
        json.dump(manifest, f, indent=2)
    if os.path.exists(roc):
        shutil.copy2(roc, os.path.join(out, name + "_test_results.txt"))
    summary = {
        "wake_word": cfg["wake_word"],
        "probability_cutoff": round(cutoff, 2),
        "test_false_rejection_rate": frr,
        "test_false_accepts_per_hour": faph,
        "clip_duration_ms": int(open(os.path.join(WORK, "clip_duration_ms")).read())
        if os.path.exists(os.path.join(WORK, "clip_duration_ms")) else None,
        "positive_clips": count_wavs(os.path.join(WORK, "samples", "positive")),
        "your_recordings": count_wavs(os.path.join(WORK, "samples", "recordings")),
        "training_steps": cfg["training_steps"],
    }
    with open(os.path.join(out, name + "_summary.json"), "w") as f:
        json.dump(summary, f, indent=2)
    zpath = os.path.join(out, name + ".zip")
    with zipfile.ZipFile(zpath, "w") as z:
        for fn in (name + ".tflite", name + ".json", name + "_test_results.txt", name + "_summary.json"):
            if os.path.exists(os.path.join(out, fn)):
                z.write(os.path.join(out, fn), fn)
    log(f"model: {os.path.getsize(os.path.join(out, name + '.tflite')) / 1024:.0f} KB, cutoff {cutoff:.2f}")
    if frr is not None:
        log(f"on the held-out test clips it misses {frr * 100:.1f}% of wake words "
            f"and wakes up {faph:.2f} times per hour of background talk")
    print(json.dumps(summary, indent=2))


# --------------------------------------------------------------------------
# step: setup (clone microWakeWord at a fixed commit and patch it)
# --------------------------------------------------------------------------

def step_setup(cfg):
    # Fixed upstream commit: with git when present, else as a tarball (a Mac
    # without the Xcode tools has no working git).
    stamp = os.path.join(MWW_DIR, ".caccawake_commit")
    has_git = bool(shutil.which("git"))
    if sys.platform == "darwin":  # /usr/bin/git is a stub that pops up an installer
        has_git = has_git and subprocess.run(["xcode-select", "-p"], capture_output=True).returncode == 0
    if not (os.path.exists(stamp) and open(stamp).read().strip() == MWW_COMMIT) and has_git:
        shutil.rmtree(MWW_DIR, ignore_errors=True)
        subprocess.run(["git", "clone", "-q", "https://github.com/kahrendt/microWakeWord", MWW_DIR], check=True)
        subprocess.run(["git", "-C", MWW_DIR, "checkout", "-q", MWW_COMMIT], check=True)
        with open(stamp, "w") as f:
            f.write(MWW_COMMIT)
    if not (os.path.exists(stamp) and open(stamp).read().strip() == MWW_COMMIT):
        shutil.rmtree(MWW_DIR, ignore_errors=True)
        tgz = download(f"https://github.com/kahrendt/microWakeWord/archive/{MWW_COMMIT}.tar.gz",
                       MWW_DIR.rstrip("/") + ".tar.gz")
        tmp = MWW_DIR.rstrip("/") + ".extract"
        shutil.rmtree(tmp, ignore_errors=True)
        with tarfile.open(tgz) as t:
            t.extractall(tmp, filter="data") if sys.version_info >= (3, 12) else t.extractall(tmp)
        shutil.move(os.path.join(tmp, os.listdir(tmp)[0]), MWW_DIR)
        shutil.rmtree(tmp, ignore_errors=True)
        os.remove(tgz)
        with open(stamp, "w") as f:
            f.write(MWW_COMMIT)
    utils = os.path.join(MWW_DIR, "microwakeword", "utils.py")
    src = open(utils).read()
    old = "            assert spectrogram.shape[0] % stride == 0"
    if old in src:
        src = src.replace(old, "            spectrogram = spectrogram[: spectrogram.shape[0] - spectrogram.shape[0] % stride]")
        open(utils, "w").write(src)
        log("patched microWakeWord stride check")
    os.makedirs(WORK, exist_ok=True)
    try:
        gpu = subprocess.run(["nvidia-smi", "--query-gpu=name", "--format=csv,noheader"],
                             capture_output=True, text=True).stdout.strip()
    except FileNotFoundError:
        gpu = ""
    if not gpu:
        gpu = ("none: training on the Mac's CPU" if sys.platform == "darwin"
               else "none (training will be slow: Runtime > Change runtime type > T4 GPU)")
    log(f"GPU: {gpu}; "
        f"RAM {ram_bytes() / 1024**3:.0f} GB; CPUs {os.cpu_count()}")


def step_retest(cfg):
    """Re-convert and re-test without training, e.g. with the final weights:
    caccawake.py retest (uses cfg "use_weights": best_weights | last_weights)."""
    cfg["retest"] = True
    step_train(cfg)


STEPS = {
    "setup": step_setup,
    "samples": step_samples,
    "augdata": step_augdata,
    "features": step_features,
    "train": step_train,
    "export": step_export,
    "retest": step_retest,
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("step", choices=list(STEPS))
    ap.add_argument("--config", default="/content/config.json")
    a = ap.parse_args()
    cfg = load_config(a.config)
    t0 = time.time()
    STEPS[a.step](cfg)
    log(f"{a.step} finished in {(time.time() - t0) / 60:.1f} min")


if __name__ == "__main__":
    main()
