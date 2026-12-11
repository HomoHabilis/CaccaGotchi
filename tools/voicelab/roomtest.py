"""Measure a voice assistant's real latency from a room recording, and cut out the user's questions.

    .venv/bin/python roomtest.py SESSION.m4a [--name xiaozhi]

Record with a phone placed between you and the pet (Voice Memos is fine), reading the
questions in SCRIPT in order, each after the wake word, letting the pet answer fully.

For each question: finds your words in the recording (Parakeet with timestamps, matched to
SCRIPT), then the first sound after you stopped. The gap between the two is what you
experience: end-of-speech detection + network + recognition + LLM + TTS + device buffering.
Writes results/<name>_room.json, and your questions as results/<name>_q<N>.wav (16 kHz) to
feed to turn.py (local pipeline, same voice).
"""
import argparse, difflib, json, os, re, subprocess, tempfile, unicodedata
import mlx.core as mx, numpy as np, soundfile as sf
from parakeet_mlx import from_pretrained

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT = [
    "Hai fame?",
    "Dammi da mangiare una mela.",
    "Puliamo la cacca.",
    "Come ti senti oggi?",
    "Che tempo fa domani a Milano?",
    "Raccontami una barzelletta breve sui gatti.",
    "Quanti anni hai?",
    "Che ore sono?",
]


def norm(s):
    s = unicodedata.normalize("NFKD", s.lower())
    return re.sub(r"[^a-z0-9 ]", "", "".join(c for c in s if not unicodedata.combining(c))).strip()


def load16k(path):
    if not path.lower().endswith(".wav"):
        tmp = tempfile.mktemp(suffix=".wav")
        subprocess.run(["afconvert", "-f", "WAVE", "-d", "LEI16@16000", "-c", "1", path, tmp], check=True)
        path = tmp
    pcm, sr = sf.read(path, dtype="float32")
    if pcm.ndim > 1:
        pcm = pcm.mean(axis=1)
    if sr != 16000:
        tmp = tempfile.mktemp(suffix=".wav")
        subprocess.run(["afconvert", "-f", "WAVE", "-d", "LEI16@16000", "-c", "1", path, tmp], check=True)
        pcm, sr = sf.read(tmp, dtype="float32")
    return pcm


def frame_db(pcm, hop=160):  # 10 ms frames
    n = len(pcm) // hop
    e = (pcm[: n * hop].reshape(n, hop) ** 2).mean(axis=1)
    return 10 * np.log10(e + 1e-10)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("recording")
    ap.add_argument("--name", default="xiaozhi")
    ap.add_argument("--min-gap", type=float, default=0.15, help="ignore sound this soon after you stop (s)")
    a = ap.parse_args()

    pcm = load16k(a.recording)
    db = frame_db(pcm)
    floor = np.percentile(db, 15)
    loud = db > floor + 12  # clearly above the room's background
    runs, f = [], 0  # [start, end) in 10 ms frames, pauses shorter than 150 ms merged
    while f < len(loud):
        if loud[f]:
            g = f
            while g < len(loud) and loud[g:g + 15].any():
                g += 1
            runs.append((f, g)); f = g
        f += 1

    model = from_pretrained("mlx-community/parakeet-tdt-0.6b-v3")
    # Parakeet reads files with ffmpeg (not installed): hand it our PCM, chunked for long sessions.
    import parakeet_mlx.parakeet as P
    P.load_audio = lambda *_a, **_k: mx.array(pcm)  # float32, as in bench.py
    res = model.transcribe("session", chunk_duration=60, overlap_duration=10)
    sents = [(s.start, s.end, s.text.strip()) for s in res.sentences]

    rows, used_until = [], 0.0
    for qi, q in enumerate(SCRIPT, 1):
        best = None
        for i in range(len(sents)):
            if sents[i][0] < used_until:
                continue
            for k in (1, 2, 3):  # the question may be split across sentences
                if i + k > len(sents):
                    break
                text = " ".join(s[2] for s in sents[i:i + k])
                # the wake word may be glued to the question: score the question's tail
                score = max(difflib.SequenceMatcher(None, norm(q), norm(text)).ratio(),
                            difflib.SequenceMatcher(None, norm(q), norm(text)[-len(norm(q)) - 5:]).ratio())
                if not best or score > best[0]:
                    best = (score, i, i + k)
        if not best or best[0] < 0.55:
            rows.append({"q": qi, "question": q, "found": False}); continue
        score, i, j = best
        start, end = sents[i][0], sents[j - 1][1]
        # Refine the end of your speech. Parakeet's sentence end can be ~0.7 s early or late, so
        # use the sound itself: stretches of sound (pauses < 150 ms merged); yours is the last
        # one that starts before the transcript says you stopped.
        mine = [r for r in runs if r[0] < int(end * 100) - 10 and r[1] > int(start * 100)]
        user_end = mine[-1][1] / 100 if mine else end
        # The pet: first run of >= 60 ms of sound after you stopped.
        f = int((user_end + a.min_gap) * 100); pet_start = None
        while f < len(loud) - 6:
            if loud[f:f + 6].all():
                pet_start = f / 100; break
            f += 1
        nxt = next((s for s in sents if s[1] > (pet_start or 1e9)), None)
        sf.write(os.path.join(HERE, "results", f"{a.name}_q{qi}.wav"),
                 pcm[int(max(start - 0.3, 0) * 16000): int((user_end + 0.1) * 16000)], 16000)
        rows.append({"q": qi, "question": q, "found": True, "heard": " ".join(s[2] for s in sents[i:j]),
                     "you_start_s": round(start, 2),
                     "match": round(score, 2), "you_stop_s": round(user_end, 2),
                     "pet_starts_s": pet_start, "gap_ms": round((pet_start - user_end) * 1000) if pet_start else None,
                     "pet_said": nxt[2] if nxt else None,
                     # If the transcript's next words start well after the sound, the sound was
                     # probably not the pet speaking (noise, a movement): use the words instead.
                     "speech_gap_ms": round((nxt[0] - user_end) * 1000) if nxt else None,
                     "check": bool(nxt and pet_start and nxt[0] - pet_start > 0.8)})
        used_until = pet_start or end

    gaps = [r["speech_gap_ms"] if r.get("check") else r["gap_ms"] for r in rows if r.get("gap_ms")]

    # Loudness as heard: the pet's speech against your own voice in the same recording, so the
    # phone's gain and distance cancel out (compare sessions by this difference).
    def level(parts):
        x = np.concatenate(parts) if parts else np.zeros(1, np.float32)
        v = x[np.abs(x) > 0.003]
        return round(float(20 * np.log10(np.sqrt((v ** 2).mean()) + 1e-9)), 1) if len(v) else None
    yours = [(r["you_start_s"], r["you_stop_s"]) for r in rows if r.get("found")]
    you_parts, pet_parts = [], []
    for st, en, _t in sents:
        seg = pcm[int(st * 16000):int(en * 16000)]
        mine = any(a - 0.3 <= st <= b + 0.3 for a, b in yours)
        (you_parts if mine else pet_parts).append(seg)
    pet_db, you_db = level(pet_parts), level(you_parts)
    summary = {"name": a.name, "questions_found": sum(r["found"] for r in rows), "of": len(SCRIPT),
               "median_gap_ms": int(np.median(gaps)) if gaps else None,
               "min_gap_ms": min(gaps, default=None), "max_gap_ms": max(gaps, default=None),
               "pet_speech_db": pet_db, "your_voice_db": you_db,
               "pet_vs_you_db": round(pet_db - you_db, 1) if pet_db is not None and you_db is not None else None}
    for r in rows:
        print(json.dumps(r, ensure_ascii=False))
    print(json.dumps(summary))
    json.dump({"rows": rows, "summary": summary, "transcript": sents},
              open(os.path.join(HERE, "results", f"{a.name}_room.json"), "w"), ensure_ascii=False, indent=1)


if __name__ == "__main__":
    main()
