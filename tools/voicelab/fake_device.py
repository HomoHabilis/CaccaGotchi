"""A fake CaccaGotchi board for testing server.py without the real one.

    .venv/bin/python fake_device.py [--url http://127.0.0.1:8000/xiaozhi/ota/] [--barge-in] wav ...

Like the board: OTA query -> WebSocket hello -> answers MCP with the real pet logic (petsim/,
same tool names as the firmware) -> "listen start" in realtime mode -> streams the microphone
as 60 ms Opus frames at real-time pace, all the time (silence between questions), as the board
does with echo cancellation on.

For each question: from the end of your words (in the wav) to the first audio frame received,
which is what the server adds; the board then adds its playback buffering (up to 0.2 s).
--barge-in: during the pet's answer to the first question, the second question starts 1.5 s
into its speech; reports how quickly the server stops it.
Received speech goes to results/device_<n>.wav.
"""
import argparse, asyncio, json, os, time
os.environ.setdefault("DYLD_FALLBACK_LIBRARY_PATH", "/opt/homebrew/lib")
import aiohttp, numpy as np, opuslib, soundfile as sf
from petsim import Pet

HERE = os.path.dirname(os.path.abspath(__file__))
ap = argparse.ArgumentParser()
ap.add_argument("--url", default="http://127.0.0.1:8000/xiaozhi/ota/")
ap.add_argument("--barge-in", action="store_true")
ap.add_argument("--gap", type=float, default=2.0, help="silence after the pet stops, before the next question")
ap.add_argument("wavs", nargs="+")
A = ap.parse_args()

IN_SR, FRAME = 16000, 960


def speech_end(pcm):
    hop = 160
    db = 10 * np.log10((pcm[: len(pcm) // hop * hop].reshape(-1, hop) ** 2).mean(1) + 1e-10)
    loud = np.nonzero(db > min(np.percentile(db, 15), -60) + 12)[0]
    return (loud[-1] + 1) * hop / IN_SR if len(loud) else len(pcm) / IN_SR


async def main():
    pet = Pet(age_days=2)
    mcp_tools = [{"name": t["function"]["name"].replace("self_pet_", "self.pet."),
                  "description": t["function"]["description"], "inputSchema": t["function"]["parameters"]}
                 for t in pet.tools()]
    # Like the board with Settings > Server = Mac: the voice setting and its tool.
    voice = {"v": 0}
    mcp_tools.append({"name": "self.voice.set", "description": "Change my voice. voice: 0 = Marco, 1 = Bruno, 2 = Cucciolo, 3 = Giulia.",
                      "inputSchema": {"type": "object", "properties": {"voice": {"type": "integer", "minimum": 0, "maximum": 3}},
                                      "required": ["voice"]}})
    enc = opuslib.Encoder(IN_SR, 1, opuslib.APPLICATION_VOIP)
    dec = opuslib.Decoder(24000, 1)
    async with aiohttp.ClientSession() as http:
        async with http.post(A.url, json={"application": {"version": "dev"}},
                             headers={"Device-Id": "aa:bb:cc:dd:ee:ff", "Client-Id": "fake-device"}) as r:
            cfg = await r.json()
        ws_url = cfg["websocket"]["url"]
        print("OTA ->", ws_url)
        async with http.ws_connect(ws_url, headers={"Authorization": "Bearer " + cfg["websocket"]["token"],
                                                    "Protocol-Version": "1", "Device-Id": "aa:bb:cc:dd:ee:ff",
                                                    "Client-Id": "fake-device"}) as ws:
            await ws.send_str(json.dumps({"type": "hello", "version": 1, "features": {"mcp": True, "aec": True},
                                          "transport": "websocket", "audio_params": {"format": "opus",
                                          "sample_rate": 16000, "channels": 1, "frame_duration": 60}}))
            state = {"speaking": False, "first_rx": None, "stop_rx": None, "audio": [], "texts": [], "stt": None,
                     "after_stop_frames": 0}
            sid = None

            async def receiver():
                nonlocal sid
                async for msg in ws:
                    if msg.type == aiohttp.WSMsgType.BINARY:
                        if state["first_rx"] is None:
                            state["first_rx"] = time.time()
                        if state["stop_rx"] is not None:
                            state["after_stop_frames"] += 1
                        state["audio"].append(np.frombuffer(dec.decode(msg.data, 1440), np.int16))
                        continue
                    m = json.loads(msg.data); t = m.get("type")
                    if t == "hello":
                        sid = m.get("session_id")
                    elif t == "mcp":
                        p = m["payload"]; meth = p.get("method"); res = None
                        if meth == "initialize":
                            res = {"protocolVersion": "2024-11-05", "capabilities": {"tools": {}},
                                   "serverInfo": {"name": "fake-caccagotchi", "version": "dev"}}
                        elif meth == "tools/list":
                            res = {"tools": mcp_tools}
                        elif meth == "tools/call":
                            await asyncio.sleep(0.05)  # Wi-Fi hop to the board and back
                            name = p["params"]["name"].replace("self.pet.", "self_pet_")
                            if name == "self.voice.set":
                                voice["v"] = int(p["params"]["arguments"]["voice"])
                                out = json.dumps({"ok": True, "voice": voice["v"]})
                            elif name == "self_pet_get_status":
                                out = json.dumps({**json.loads(pet.status()), "voice": voice["v"]})
                            else:
                                out = pet.call(name, p["params"].get("arguments", {}))
                            res = {"content": [{"type": "text", "text": out}], "isError": False}
                        if res is not None and "id" in p:
                            await ws.send_str(json.dumps({"session_id": sid, "type": "mcp",
                                                          "payload": {"jsonrpc": "2.0", "id": p["id"], "result": res}}))
                    elif t == "tts":
                        if m["state"] == "start":
                            state["speaking"] = True
                        elif m["state"] == "stop":
                            state["speaking"] = False; state["stop_rx"] = time.time()
                        elif m["state"] == "sentence_start":
                            state["texts"].append(m["text"])
                    elif t == "stt":
                        state["stt"] = m["text"]

            rx = asyncio.ensure_future(receiver())
            await asyncio.sleep(4.0)  # MCP setup + the server caching its prompt start for these tools
            await ws.send_str(json.dumps({"session_id": sid, "type": "listen", "state": "start", "mode": "realtime"}))

            t_next = time.time()

            async def stream(pcm):
                """Send pcm as 60 ms frames at real time; return the send time of each sample offset."""
                nonlocal t_next
                pcm16 = (np.clip(pcm, -1, 1) * 32767).astype(np.int16)
                pcm16 = np.pad(pcm16, (0, (-len(pcm16)) % FRAME))
                t_first = None
                for i in range(0, len(pcm16), FRAME):
                    await asyncio.sleep(max(0.0, t_next - time.time()))
                    t_first = t_first or time.time()
                    await ws.send_bytes(enc.encode(pcm16[i:i + FRAME].tobytes(), FRAME))
                    t_next += FRAME / IN_SR
                return t_first

            silence = lambda s: np.zeros(int(s * IN_SR), np.float32)
            results = []
            qs = [sf.read(w, dtype="float32")[0] for w in A.wavs]

            async def ask(pcm, label, interrupt_after=None):
                """Say pcm, keep the mic open until the pet has answered (or interrupt it)."""
                state.update(first_rx=None, stop_rx=None, audio=[], texts=[], stt=None, after_stop_frames=0)
                t_end = (await stream(pcm)) + speech_end(pcm)
                waited = 0.0
                while waited < 25:
                    await stream(silence(0.3)); waited += 0.3
                    if interrupt_after and state["first_rx"] and time.time() - state["first_rx"] > interrupt_after:
                        break
                    if state["stop_rx"] and not state["speaking"]:
                        break
                r = {"q": label, "heard": state["stt"], "said": " ".join(state["texts"]),
                     "first_audio_after_your_words_ms": round((state["first_rx"] - t_end) * 1000) if state["first_rx"] else None}
                if state["audio"]:
                    sf.write(os.path.join(HERE, "results", f"device_{label}.wav"), np.concatenate(state["audio"]), 24000)
                return r

            if A.barge_in:
                # Ask the first question, and 1.5 s into the pet's answer, say the second one over it.
                r = await ask(qs[0], 1, interrupt_after=1.5)
                t_b = time.time(); state["stop_rx"] = None; state["after_stop_frames"] = 0
                talk = asyncio.ensure_future(stream(qs[1]))
                while state["stop_rx"] is None and time.time() - t_b < 5:
                    await asyncio.sleep(0.01)
                r["barge_in_stop_ms"] = round((state["stop_rx"] - t_b) * 1000) if state["stop_rx"] else None
                t_end2 = (await talk) + speech_end(qs[1])
                r["frames_after_stop"] = state["after_stop_frames"]
                print(json.dumps(r, ensure_ascii=False), flush=True); results.append(r)
                state.update(first_rx=None, stop_rx=None, audio=[], texts=[], stt=None)
                waited = 0.0
                while not (state["stop_rx"] and not state["speaking"]) and waited < 25:
                    await stream(silence(0.3)); waited += 0.3
                r2 = {"q": 2, "heard": state["stt"], "said": " ".join(state["texts"]),
                      "first_audio_after_your_words_ms": round((state["first_rx"] - t_end2) * 1000) if state["first_rx"] else None}
                print(json.dumps(r2, ensure_ascii=False), flush=True); results.append(r2)
            else:
                for qi, pcm in enumerate(qs, 1):
                    r = await ask(pcm, qi)
                    print(json.dumps(r, ensure_ascii=False), flush=True); results.append(r)
                    await stream(silence(A.gap))
            firsts = [r["first_audio_after_your_words_ms"] for r in results if r.get("first_audio_after_your_words_ms")]
            print(json.dumps({"median_first_audio_ms": int(np.median(firsts)) if firsts else None,
                              "min": min(firsts, default=None), "max": max(firsts, default=None)}))
            rx.cancel()


if __name__ == "__main__":
    asyncio.run(main())
