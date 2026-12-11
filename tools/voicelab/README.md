# Voice lab: local Italian voice pipeline on the Mac mini (M4, 16 GB)

A first experiment for a local voice backend, measured on this Mac on 2026-12-11. It runs offline: no device, no server protocol yet.

```bash
cd tools/voicelab
uv venv -p 3.12 .venv && VIRTUAL_ENV=.venv uv pip install parakeet-mlx mlx-lm mlx-audio pocket-tts "misaki[en]" espeakng-loader phonemizer-fork soundfile psutil sounddevice onnxruntime
.venv/bin/python bench.py asr            # also: llm, tts_pocket [italian|italian_24l], tts_kokoro [if_sara]
.venv/bin/python turn.py [--split sentence|clause] [--tools] [wav ...]   # full turns, all models loaded together; --tools: the pet's MCP tools
.venv/bin/python roomtest.py SESSION.m4a --name xiaozhi        # real latency from a room recording
```

The test clips (`audio/`) are made with macOS Italian voices: `say -v Alice -o q1.wav --data-format=LEI16@16000 "…"`. Results and TTS samples go to `results/` (not in git).

## Requirements the backend must meet

From the firmware, not from the models:
- **Italian.** The wake word, the screen and the pet's personality are all Italian.
- **The pet's MCP tools** (`self.pet.*`). Without them the pet can't be fed or cleaned by voice.
- **Full duplex during a conversation.** With echo cancellation (`CONFIG_CACCAGOTCHI_AEC`, see the top README), the device streams the mic while the pet speaks (realtime mode) and expects the server's voice detection to cut the pet off when the user talks. Speech said over the pet arrives chopped by the AEC, so recognition is worse there (`tools/aec_sim/README.md`).

So PersonaPlex and Sophon are out (no Italian, no tools). LFM3-Audio is a later experiment. The candidate is the local pipeline (below). The hybrid (DeepSeek over the API) was dropped on 2026-12-11: the local pipeline is compared with the current XiaoZhi setup directly.

## Results, one stage at a time (after a warm-up run)

| Stage | Model | Time | Memory (peak) |
|---|---|---|---|
| Speech recognition | Parakeet-TDT-0.6B-v3 (MLX) | 110–180 ms for 2–4 s of speech | ~2.0 GB |
| LLM | Qwen3.5-4B 4-bit (MLX), thinking off | first token 220–280 ms, ~41 tokens/s | ~2.6 GB GPU, 3.8 GB process |
| TTS | Pocket TTS `italian`, voice giovanni (CPU) | **first audio ~30 ms**, 10× faster than real time | ~1.3 GB |
| TTS | Pocket TTS `italian_24l` | first audio ~80 ms, 3× faster than real time | ~3.2 GB |
| TTS | Kokoro-82M `if_sara` (MLX) | first audio 140–280 ms (renders the whole sentence first) | ~1.7 GB |

**A full turn with all three models loaded together** (`turn.py`: Parakeet + Qwen3.5-4B + Pocket `italian`):

| Request (heard as) | To first audio | of which: speech recognition / LLM's first sentence / TTS |
|---|---|---|
| "Ciao Kakagoci, hai fame." | 0.91 s | 148 / 713 / 49 ms |
| "Davmi da mangiare una vela…" | 0.67 s | 181 / 446 / 40 ms |
| "Che tempo fa domani a Milano?…" | 1.18 s | 169 / 973 / 36 ms |
| "Raccontami una barcelletta…" | 1.64 s | 169 / 1437 / 36 ms |

- **Memory:** 4.7 GB for the whole process (`footprint`), within the 5–6 GB budget. After the run, 69% of the Mac's memory was free.
- **The end-of-speech wait is not included.** Add the device's silence detection and up to 200 ms of device playback buffering.

### Clause-level streaming (`turn.py --split clause`)

Hand the TTS each clause (cut at `, ; :` or at a sentence end, even "Ciao!") as soon as the LLM has written it, instead of whole sentences. The TTS runs in its own thread while the LLM keeps writing.

| Request | Whole sentences | Clauses | First piece spoken |
|---|---|---|---|
| "Hai fame?" | 0.76 s | **0.44 s** | "Ciao!" |
| "Dammi da mangiare…" | 0.62 s | 0.62 s | (one short sentence) |
| "Che tempo fa…" | 1.15 s | **0.72 s** | "CaccaGotchi non può prevedere il tempo," |
| "Raccontami una barzelletta…" | 1.46 s | **0.70 s** | "Un gatto si sveglia e dice:" |
| median | 0.95 s | **0.66 s** | |

The speaker never runs dry between pieces: the LLM writes faster than the pet speaks. Listen to the joins in `results/turn_clause_*.wav`. Cutting mid-phrase ("ho fame di un po' di") sounded wrong, so a long run with no punctuation is cut only before a conjunction ("ma", "che", "perché"…).

## What it shows

- **Waiting for the LLM's first whole sentence is the bottleneck,** at 0.45–1.4 s. Speech recognition (≤0.2 s) and Pocket TTS (≤0.05 s) are nearly free. Next step: hand the first *clause* to TTS (at a comma, or after ~6 words). Pocket TTS starts in 40 ms, so short pieces cost nothing.
- **Recognition errors break the LLM.** "Dammi da mangiare una mela" was heard as "Davmi… una vela… pugliavo", and Qwen answered "Non posso rispondere". That clip uses the most robotic macOS voice, so it's a pessimistic case. "CaccaGotchi" comes out as "Kakagoci": add it as a hotword or fix it after recognition. Real board recordings, including speech over the pet (AEC), are the next test.
- **The 4B LLM is weak:** it repeats itself in jokes and invents things. Fine for small talk; not for facts or anything that needs the tools.
- **For TTS, Pocket `italian` is the pick:** much faster to the first audio, and it streams. Listen to `results/pocket_italian_*.wav` and `results/kokoro_if_sara_*.wav` to compare the voices.

## Comparison with the current XiaoZhi setup: measured in the room

The criteria: **beat XiaoZhi's latency and work with your real voice.** `roomtest.py` measures what you actually experience, from a phone recording of a session with the pet: from the end of your words to the pet's first sound. That includes the end-of-speech wait, network, recognition, LLM, TTS and the device's playback buffer. It also cuts your questions out (`results/<name>_q<N>.wav`), to run through the local pipeline: `turn.py results/xiaozhi_q*.wav`.

Recording protocol (the Mac mini has no microphone):
1. Put a phone running Voice Memos between you and the pet, at your usual distance. Normal volume, quiet room.
2. Ask the questions in `roomtest.py`'s `SCRIPT` in order: "Ciao CaccaGotchi", then the question. If the pet is still listening after its answer, just ask the next one. Let each answer finish.
3. AirDrop the recording to the Mac, then run `roomtest.py <file> --name xiaozhi`.

The analyzer was checked on a built session with known gaps (`say` voices, AAC as from a phone): all 8 questions found, each gap within 0–120 ms (it errs slightly long, by 0.03 s on average).

**The local pipeline's figure is computed, not yet measured in the room**, because no server speaks the protocol to the device yet. It is the end-of-speech wait (server voice detection: ~0.5 s is typical, and tunable) + `turn.py`'s time + ~0.05 s of Wi-Fi and Opus + up to 0.2 s of device prebuffer. With clause streaming that's roughly **1.2–1.4 s**. XiaoZhi has to be slower than that for the local pipeline to be worth building.

**A risk found on the test clips:** Parakeet picks the language by itself, and can't be told "Italian". A short synthetic "Hai fame?" came back as English ("If it"). It didn't happen on your real voice (below). If it ever does, the options are a recognizer that accepts a language setting (Whisper large-v3-turbo), or ignoring non-Italian results.

### Results: session 1 (2026-12-11, `rec/xiaozhi_session1.m4a`, 97 s, current firmware on xiaozhi.me)

| Question | XiaoZhi: end of your words → pet's voice | Local pipeline: heard as | Local compute to first audio |
|---|---|---|---|
| Hai fame? | 2.83 s | Hai fame? | 0.51 s |
| Dammi da mangiare una mela. | 4.08 s | Dami da mangiare una mela. | 0.58 s |
| Puliamo la cacca. | 3.05 s ¹ | Puriamo la cacca. | 0.63 s |
| Come ti senti oggi? | 2.84 s | Come ti senti oggi? | 0.58 s |
| Che tempo fa domani a Milano? | 3.08 s | Che tempo fa domani a Milano? | 0.55 s |
| Raccontami una barzelletta breve sui gatti. | 1.21 s | Raccontami una barselletta… | 0.69 s |
| Quanti anni hai? | 2.57 s | Quanti anni hai? | 0.44 s |
| Che ore sono? | 1.96 s | Che ore sono? | 0.54 s |
| **median** | **2.8 s** (1.2–4.1) | **8/8 understood** | **0.57 s** → ~1.2–1.4 s in the room |

¹ The first sound after the question was ~2 s of steady noise, not the pet (`roomtest.py` flags it; the transcript puts the pet's words 3.05 s after you stopped).

- **Latency: the local pipeline wins by ~1.4 s** (projected 1.2–1.4 s against a measured 2.8 s).
- **Your real voice: 8/8 understood** (phone mic, a metre or so away; small spelling slips, the meaning intact). The board's mic, through its echo cancellation, is still to test.
- **Answer quality: XiaoZhi wins for now.** It used tools: the real weather ("Caligine, massima 11 gradi"), the time ("9.28") and the pet's state ("Già pulitissimo", "ho il pancino a metà"). The local LLM had no tools here, so it refused or made things up ("non ho accesso all'orologio"). With the pet's MCP tools, a turn that calls one pays an extra round: tool call → device → answer.

### Pet tools on the Italian pipeline (`turn.py --tools`)

The LLM gets the firmware's own `self.pet.*` tools, with the same names, descriptions and arguments. They run on the **real pet logic**: `petsim/` compiles `pet/src/pet.c` (the code the firmware and the web simulator run) into a small library, and a 2-day-old pet is simulated, looked after every few hours. Each tool call waits 150 ms, standing in for the round trip to the device. Like XiaoZhi's server, the prompt also gives the date and time.

Two things were needed:
1. **Cache the prompt's fixed start.** The tool definitions make it ~1,000 tokens. Re-reading them every turn put *every* turn at ~2.5 s. Read once (2.3 s at startup) and copied per turn, they cost nothing.
2. **Two Italian lines in the system prompt on when to use the tools** (like a role prompt on xiaozhi.me). Without them, Qwen called a tool in 1 turn out of 8.

Your recorded questions (session 1):

| Question (heard as) | Tool called → the pet's own reply | The pet says | Compute to first audio |
|---|---|---|---|
| Hai fame? | get_status | "Sì, ho fame!" | 1.33 s |
| Dami da mangiare una mela. | feed(food=1) → "Bleah, broccoli... va be'." | "Mela è meglio della broccoli, ma mi piace anche la verdura." | 1.58 s |
| Puriamo la cacca. | flush → "Già pulitissimo!" | "Già pulitissimo!" | 1.27 s |
| Come ti senti oggi? | get_status | "Sto bene! Sono felice, non ho fame né sete…" | 1.36 s |
| Che tempo fa domani a Milano? | — (no weather tool) | "Non posso prevedere il tempo…" | 0.43 s |
| Raccontami una barzelletta… | — | a weak "joke" | 0.53 s |
| Quanti anni hai? | get_status | "Ho un giorno! Sono un piccolo CaccaGotchi appena nato." | 1.32 s |
| Che ore sono? | — (time in the prompt) | "Sono le 09:49 di venerdì 11 dicembre 2026." | 0.79 s |

- **Tool choice: 5/5 right.** Each turn that needed a tool called the right one, and the answers follow the pet's real state and replies, like XiaoZhi's ("Già pulitissimo", "broccoli, va be'").
- **Turns with a tool take ~0.8 s more** (1.3–1.6 s of compute): Qwen writes the call (~20 tokens in XML), waits for the device, then reads the result and starts the answer. In the room that's about **2.0–2.3 s** with a tool and **1.2–1.5 s** without, against XiaoZhi's 2.8 s median (its tool turns: 2.8–4.1 s). Still faster, by a smaller margin on tool turns.
- **To claw back the tool time:** play a short sound or a "Vediamo…" while the tool runs (Qwen sometimes writes a sentence before the call by itself, and that already gets spoken); or answer state questions from a status snapshot in the prompt, refreshed each turn, with no tool call at all.
- **Still weaker than XiaoZhi:** no weather (it needs a weather tool on the server), weak jokes, and small slips ("Mela è meglio della broccoli"; "ho fame" then "non ho fame" two turns apart).

## English single models (losing Italian)

`bench_s2s.py`, English test clips (`audio/en*.wav`, macOS voice "Samantha"). Same questions; the pet's tools are given as function schemas.

### LFM3-Audio-2B 4-bit (Liquid AI): turn-based, speech in → text + speech out, one model

| | |
|---|---|
| First audio after your audio ends | **~0.24 s** median (0.21–0.31 s): first text token ~0.1 s, first speech frame ~0.2 s, then 240 ms of speech decoded |
| Generation speed | ~3.4× faster than real time |
| Memory | 4.4 GB (process footprint) |
| Tool calls | **5/5 right**: feed(apple), clean, get_state for hunger, mood and age. It declines the weather and the time (no tool for them) instead of inventing |
| Answers without tools | short and natural, but it denies being the pet ("I can't give you an apple") unless the tools are there |

mlx-audio has no streaming decoder for its codec yet, so the 0.24 s counts decoding the first 240 ms of speech in one piece. A server would decode in chunks like that.
In the room that's ~0.5 s (end-of-speech wait) + 0.24 s + ~0.25 s on the device ≈ **1.0 s**, against XiaoZhi's 2.8 s.
Interleaved voice chat is English only; its recognition and TTS also cover Italian, but not chat.

**On your Italian voice, text out** (`lfm3_italian.py`, Italian system prompt): with the pet's tools it picks the right one from Italian speech, **5/5 in ~0.1 s**. Without tools it only repeats the question back ("Dammi da mangiare una mela."), and its free-form answers come out in English or off-topic. So it's no Italian brain. It could be an Italian *tool router* in front of another LLM, but that's more parts, not fewer.

### NVIDIA NemotronLabs VoiceChat 11B 4-bit: full duplex with tools — **too slow on this Mac**

| | |
|---|---|
| Real-time factor | **2.26**: each 80 ms of audio takes ~180 ms to process, 99% of frames late. It can't run live on a base M4. |
| Memory | **12.3 GB** (process footprint), double the budget |
| First audio | 2.6–4.0 s after you stop, because it falls further behind the longer it listens |
| Answers | a generic assistant: it ignored the pet's role (no persona in the session) and made no tool calls on these clips |

### PersonaPlex 7B 4-bit: full duplex, no tools — not re-run

Already measured on an M4 with 16 GB (the source document): real-time factor 0.86, 7.7% of frames late, ~0.26 s to first audio, 5 GB. It's the only full-duplex model that runs live here, but it has no tools (the pet can't be fed or cleaned by voice) and its model card warns about wrong answers. mlx-audio only runs the base Moshi model, so testing it would need its own repo (~5 GB).

## Shorter end-of-speech wait: Smart Turn v3.2 (Pipecat's end-of-turn model)

`turn_end.py`. A plain voice detector waits for a fixed silence (~0.5–0.8 s). Pipecat and LiveKit use a small model instead: after 0.2 s of silence, it judges from the voice whether you've finished. If so, the answer starts; if not, it keeps listening. 8M parameters, 23 languages including Italian, **33 ms on one CPU core** here.

- **Real ends caught: 7/8 on your Italian questions, 7/8 on the English clips.** The misses were imperatives ("Dammi da mangiare una mela" 0.47, "Give me an apple to eat" 0.11). A miss costs nothing beyond today's fixed wait.
- **Ending too early is not measured yet.** My mid-sentence test cut the audio abruptly, and it calls most of those "finished" too, but a real pause sounds different (a hesitation, a held vowel). The next session should include natural pauses ("Dammi da mangiare… una mela").
- When it works, the wait drops from ~0.5 s to ~0.25 s, for any of the candidates.

## Summary: time from the end of your words to the pet's voice, in the room

| Setup | Time to first audio | Italian | Pet tools | Mac memory | Status |
|---|---|---|---|---|---|
| **XiaoZhi today** (xiaozhi.me, DeepSeek) | **2.8 s** median (1.2–4.1), measured | ✅ | ✅ + weather, time | 0 | baseline |
| **Local Italian pipeline** (Parakeet + Qwen3.5-4B + Pocket TTS, clause streaming) | ~1.2–1.5 s, **~2.0–2.3 s when it calls a tool**; −0.25 s with Smart Turn | ✅ 8/8 on your voice | ✅ 5/5 (real pet logic), no weather | 4.9 GB | ✅ best Italian option |
| **LFM3-Audio-2B** (one model, turn-based) | ~1.0 s; **~0.75 s with Smart Turn** | ❌ English chat | ✅ 5/5 (tool call only, no answer round yet) | 4.4 GB | ✅ fastest, if English is OK |
| NVIDIA VoiceChat 11B (full duplex) | not real time (2.3× too slow) | ❌ | in theory | 12.3 GB | ❌ |
| PersonaPlex 7B (full duplex) | ~0.25 s + talks while you talk | ❌ | ❌ | 5 GB | ❌ for the pet (no tools) |

The local figures add up the measured compute, a ~0.5 s (or ~0.25 s with Smart Turn) end-of-speech wait and ~0.25 s on the device (Wi-Fi, Opus, prebuffer). Only XiaoZhi's figure is measured end to end.

## The local server (`server.py`)

A XiaoZhi-compatible server for the board, on this Mac, using the Italian pipeline. Same protocol as xiaozhi.me's WebSocket mode (`firmware/docs/websocket.md`, `mcp-protocol.md`, `ota.md`). The board picks it with Settings → Server (below).

```bash
tools/voicelab/setup.sh                             # once: Opus (Homebrew), Python env, models (~4 GB)
tools/voicelab/server.sh                            # start it; advertises caccagotchi.local; log in the terminal
.venv/bin/python fake_device.py results/xiaozhi_q*.wav       # test without the board
.venv/bin/python fake_device.py --barge-in results/xiaozhi_q6.wav results/xiaozhi_q8.wav
```

**How a turn works**
1. **Hello and tools.** The board connects; the server lists its MCP tools (the pet's `self.pet.*`; `self.disp.network`, which resets the Wi-Fi, is left out) and caches the prompt start with them (~3 s, once per tool set).
2. **When you start talking** (Silero VAD on the uplink), it asks the board for `self.pet.get_status` in the background.
3. **End of turn:** Smart Turn after 0.2 s of silence; if it says "not finished", 0.7 s of silence. If you carry on before the pet has said anything, both parts are merged into one question.
4. **Memory commands** ("mi chiamo …", "ricordati che …", "dimentica …") are matched in `memory.py`; other commands ("dammi da mangiare una mela", "puliamo", "portami in bagno", "prendi la medicina") in `intents.py`, and the tool runs at once. Questions never match. On those turns the LLM may not call a tool (its `<tool_call>` token is banned), so it can't act twice.
5. **The LLM** (Qwen3.5-4B, conversation KV cache: only the new message is read) gets the status as a short Italian line, the command's result if any, the time, and the tools for anything else (playing, logging your poop…).
6. **Clauses → Pocket TTS → Opus 24 kHz**, sent at playback pace with 0.4 s lead, so an interruption leaves little queued on the board.
7. **Barge-in** (the board's realtime mode, AEC on): speech while the pet talks (stricter: 256 ms above 0.85) sends "tts stop".
8. One JSON line per turn in `results/server_turns.jsonl` (decision time, recognition, first token, first audio, tools).

**Measured with the fake board** (your 8 recorded questions, twice = 16 turns; audio at real-time pace; the board's own playback buffering, up to 0.2 s, comes on top):

| | |
|---|---|
| End of your words → first audio sent | **0.81–1.06 s, median 0.90 s** (XiaoZhi in the room: 2.8 s median) |
| of which | turn decision ~0.25–0.3 s (0.7 s when Smart Turn is unsure), recognition ~0.1 s, LLM first token ~0.3 s, first clause + TTS ~0.25 s |
| Commands (feed, clean) | ~0.9–1.0 s, like other turns: the tool runs before the LLM (was 2.1 s with the LLM calling it) |
| Barge-in | the pet stopped 0.84 s after you started talking over it, 1 frame sent after the stop; your new question answered in 1.26 s |
| Memory | 5.3 GB measured after 16 turns (Parakeet + Qwen3.5-4B + Pocket TTS + VAD + Smart Turn); 83% of the Mac’s memory still free |

**What it took** (each found on these runs):
- **Status snapshot in the message**: state questions need no tool round. It goes in the user message: the system prompt must stay identical for its cache.
- **Command matcher instead of trusting the LLM** to act: no prompt got Qwen3.5-4B above 10/14 on `tool_prompt_test.py` (it said "pulisco il pavimento" without the tool, or drank when asked "hai sete?").
- **Conversation cache**: without it, the first token slowed from 0.4 to 0.7 s over 8 turns as the history grew; with it, ~0.3 s every turn. After trimming the history, the cache is rebuilt between turns.
- **Repetition penalty and 120 tokens max**: a "joke" looped for 25 s.
- **Short status line** instead of the JSON: reading ~100 tokens costs ~0.25 s on this model.

**A fixed name, not an IP.** The server registers `caccagotchi.local` on the home network with macOS's own Bonjour (`dns-sd`), re-registered if the Mac's IP changes. The firmware resolves `.local` names (lwIP mDNS queries, `CONFIG_LWIP_DNS_SUPPORT_MDNS_QUERIES`), and the OTA answer then hands the board the Mac's current IP for the conversation. So any Mac running `server.py` on the pet's network is found, with nothing to set on the pet: a pet given to someone else works with their Mac the same way.

**Point the board at it:** on the pet, Stats → BOOT to the Settings page → **"Server: XiaoZhi"** → PWR → **"Sì, Mac locale"**. The pet restarts and asks `http://caccagotchi.local:8000/xiaozhi/ota/` (`CONFIG_CACCAGOTCHI_LOCAL_SERVER_URL`). If no Mac answers, it uses XiaoZhi in the same boot and the row shows "Server: Mac assente": at power on, the firmware update check (our GitHub manifest) and the new-firmware confirmation only run after the AI server's answer, so a Mac that is off must not hold them back. The local server never offers firmware. Back to the cloud: the same row, "Sì, XiaoZhi". The Mac is looked for only at power on: a pet started while the server was down (or restarting) stays on XiaoZhi until it restarts; seen on the board right after flashing it while restarting the server. (The setup hotspot's "URL OTA personalizzato" still works and wins when "XiaoZhi" is chosen.)

> **On `main`:** the Server and Voce rows come with PR #40 and aren't in the firmware yet. Until then, point the board at the server through the setup hotspot: its custom OTA URL field ("URL OTA personalizzato"), set to `http://caccagotchi.local:8000/xiaozhi/ota/`. Empty the field to go back to XiaoZhi.

**Memory** (`memory.py`, one file per pet in `memory/<MAC>.json`, not in git): "Mi chiamo Stefano", "Ricordati che la mia frase preferita è …", "Dimentica …". The facts go at the end of the system prompt, so they cost nothing per turn; the pet uses them unprompted ("Ciao Stefano!") and answers from them. The LLM also has `memoria_salva` / `memoria_dimentica` tools for other phrasings. After a change, only the new lines are read (the prompt start up to the memory is cached once: ~56 tokens, not ~1,600), while the pet is still speaking. A "ricordati questa frase" with nothing after it is not saved, and a fact saved in a turn that turned out to be cut short (you kept talking) is undone.

**On the real board** (2026-12-11, conversation in Italian): the wake-word greeting in 0.57–0.93 s, "Come stai?" in 0.85 s from the status snapshot, the name saved and used in the next conversation. Found and fixed there: a lone "Mm." (the pet's echo tail) answered as a question (fillers and short quiet snippets are now ignored); "Mangi un po' di verdure" missed by the matcher (the LLM called the tool itself: 2.4 s, and the tool takes ~0.5 s on the board against 50 ms on the fake one); the pet inventing what it doesn't remember, or promising to remember without saving; reading out the date and time unasked; the first turn after a restart slower (the LLM is now warmed up at start).

**Voices:** four from Pocket TTS's 27 built-in Italian ones, and the owner's own (`VOICES` in `server.py`, the same order as the firmware's `PET_VOICE_NAMES`):

| Name on the pet | Pocket TTS voice | |
|---|---|---|
| Marco | giovanni | calm male (the default) |
| Bruno | javert | deep male |
| Cucciolo | cosette, raised 4 semitones | a cartoon pet: higher and a bit faster |
| Giulia | vera | female |
| User | `voices/user.wav`, cloned | the owner's own voice (`clone_voice.sh`); Marco's until one is set up |

- **Choose it on the pet:** Settings → **Voce** (under Server, shown only with "Mac locale"), PWR goes to the next one; it applies from the pet's next sentence.
- **Or ask the pet:** "Parla con la voce di Giulia", "Usa una voce da cucciolo", "Fammi sentire una voce profonda", "Cambia voce" (the next one). `intents.match_voice` catches these without the LLM and calls the board's `self.voice.set`, so the menu shows the new voice; the answer is already spoken with it. "Che voce hai?" is answered from the status line.
- The board keeps the choice (NVS) and reports it in `self.pet.get_status`; the server reads it at connection and every turn. All four stay loaded: switching costs nothing (35–55 ms to first audio, as before). Cucciolo is pitched up as it streams (`PitchUp`: a low-pass, then resampling, with state carried across chunks), no added delay.
- Tested with the fake board: the four commands switched the voice and the menu value, 1.0–1.2 s per turn.
- **Loudness:** Pocket TTS speaks at -20 to -27 dBFS and unevenly between voices; on the board it sounded much quieter than XiaoZhi at the same volume. Each voice gets its own gain at start (measured on two sentences) to reach `--level-db` (default -11 dBFS), and a soft limiter with its ceiling at -4 dBFS keeps peaks from clipping after Opus (which overshoots peaks by up to ~30%: -1 and -2 dB ceilings still clipped).
  - **Measured on the board**, at the same point for both servers: a `--dev --pcm` build records the first 2 s sent to the speaker after each silence (`epd_capture.py --say "Come stai?" --say-every 25`). XiaoZhi: **-13.3 dBFS** on average, peaks at full scale (0.02–0.05% clipped). The Mac server at -12 dBFS target: -14.4 dBFS, no clipping; the first version sent ~-24 dBFS, ~10 dB below XiaoZhi. Now -11 dBFS, to match.
  - Louder playback also means more echo for the board's AEC: if the pet starts cutting itself off, lower `--level-db`.
  - `roomtest.py` also reports the pet's speech against your own voice in a phone recording (`pet_vs_you_db`): -9.8 dB in the XiaoZhi session; a session with the Mac server recorded the same way compares as heard in the room.
- **The name:** written CaccaGotchi, said "CaccaGòcci" in Italian. As in the XiaoZhi role prompt, the system prompt and the TTS use "CaccaGòcci" (any "CaccaGotchi" in the LLM's text is turned into it before speaking); the firmware shows "CaccaGotchi" on screen (`pet_display.cc`). What recognition makes of it ("Kakagoci", "cacaguci", "cagagocci") is written back as CaccaGotchi for the screen and the LLM.
- **Your own voice:** record 10–20 s of yourself speaking Italian (one person, close to the mic, quiet room, in the tone the pet should have; only a voice you have the right to use), then
  ```bash
  tools/voicelab/clone_voice.sh ~/Downloads/my-voice.m4a   # any format macOS reads
  tools/voicelab/server.sh                                 # restart, so it loads it
  ```
  It converts the recording to `voices/user.wav` (never in git: `voices/` and `results/` are ignored), checks access to the cloning weights, makes a sample (`results/voices/user_sample.wav`) and plays it. The cloning weights are gated: once, accept the terms at https://huggingface.co/kyutai/pocket-tts and log in with `tools/voicelab/.venv/bin/hf auth login`; the script says so if that's missing. Then Voce → User on the pet, or "parla con la mia voce". Cloning takes ~0.5 s at server start; speaking starts as fast as with the built-in voices (~36 ms).

**Known limits:** answers are a 4B model's (weak jokes, no weather, small slips like the wrong age); with no content moderation it repeats whatever it's told, slogans included; one board at a time is what was tested.

## Not done yet

- **An English room session**, to test the English models on your real voice.
- **The server on the real board in the room**: latency with `roomtest.py`, barge-in with the real echo, the menu reactions.
- **Voice cloning** (needs the gated weights, above).
- **Natural pauses** mid-question, to check Smart Turn doesn't end turns early (the merge covers it when the pet hasn't spoken yet).
