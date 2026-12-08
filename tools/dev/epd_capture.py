#!/usr/bin/env python3
"""Serial monitor for the CaccaGotchi board that also captures the screen.

Prints the board's log like a monitor and, with a --dev build
(tools/dev/build.sh --dev):
  * EPD_FRAME lines  -> out/screens/frame_NNNNN.png (exactly what the panel got)
  * EPD_REFRESH lines -> out/screens/refresh.csv (draw / SPI / busy times)
  * a live page at http://localhost:8001 with the latest frame and timings
  * crash backtraces decoded to file:line with addr2line

  tools/dev/epd_capture.py                 # port from $ESPPORT or /dev/cu.usbmodem*
  tools/dev/epd_capture.py --log run.txt   # replay a saved log instead
  tools/dev/epd_capture.py --say "Raccontami una storia" --say-every 60
                                           # dev console: make the AI talk, no microphone
Lines you type are sent to the board (dev console: "say <text>", "state").
AUDIO_CUT / AUDIO_STAT lines (build.sh --dev --audio) go to audio_cuts.csv /
audio_stats.csv next to the screens.
Ctrl+C to stop. Runs in the ESP-IDF Python (source tools/dev/env.sh) for pyserial.
"""
import argparse
import base64
import csv
import glob
import http.server
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import threading
import time
import wave
import zlib

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
FRAME_RE = re.compile(r"EPD_FRAME n=(\d+) t_ms=(-?\d+) w=(\d+) h=(\d+) b64=(\S+)")
REFRESH_RE = re.compile(r"EPD_REFRESH (.*)")
AUDIO_RE = re.compile(r"(AUDIO_CUT|AUDIO_STAT) (.*)")
PCM_BEGIN_RE = re.compile(r"PCM_BEGIN id=(\d+) t_ms=(-?\d+) rate=(\d+) channels=(\d+) samples=(\d+)(?: kind=(\w+))?")
PCM_RE = re.compile(r"PCM id=(\d+) i=(\d+) b64=(\S+)")
PCM_END_RE = re.compile(r"PCM_END id=(\d+)")
SEQ_RE = re.compile(r"wrong sequence: (\d+), expected: (\d+)")
STATE_RE = re.compile(r"State: (\w+) -> (\w+)")
ANSI_RE = re.compile(r"\x1b\[[0-9;]*m")
BT_RE = re.compile(r"Backtrace:(.*)")


def png_1bit(w, h, data, scale=1):
    """PNG from the panel's 1-bit buffer (MSB first, 1 = white)."""
    stride = (w + 7) // 8
    if scale == 1:
        raw = b"".join(b"\0" + data[y * stride:(y + 1) * stride] for y in range(h))
        depth, out_w, out_h = 1, w, h
    else:
        rows = []
        for y in range(h):
            row = bytearray()
            for x in range(w):
                v = 255 if data[y * stride + x // 8] & (0x80 >> (x % 8)) else 0
                row += bytes([v]) * scale
            rows += [b"\0" + bytes(row)] * scale
        raw = b"".join(rows)
        depth, out_w, out_h = 8, w * scale, h * scale

    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)

    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", out_w, out_h, depth, 0, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


PAGE = """<!doctype html><meta charset=utf-8><title>CaccaGotchi screen</title>
<style>body{font:14px system-ui;margin:20px;background:#ddd}img{image-rendering:pixelated;border:8px solid #333;background:#fff}
table{border-collapse:collapse;margin-top:12px}td,th{padding:2px 10px;text-align:right}</style>
<h3>CaccaGotchi e-paper (live)</h3><img id=f width=600 height=600><div id=s></div><table id=t></table>
<script>
async function tick(){
 try{const st=await (await fetch('status.json?'+Date.now())).json();
  if(st.frame) document.getElementById('f').src='screens/'+st.frame+'?'+st.n;
  document.getElementById('s').textContent=`frames: ${st.frames}  last: #${st.n}`;
  document.getElementById('t').innerHTML='<tr><th>n<th>t_ms<th>draw µs<th>spi µs<th>busy µs</tr>'+
   st.refresh.slice(-15).reverse().map(r=>`<tr><td>${r.n||''}<td>${r.t_ms||''}<td>${r.draw_us||''}<td>${r.spi_us||''}<td>${r.busy_us||''}</tr>`).join('');
 }catch(e){}
 setTimeout(tick,700)}
tick()
</script>"""


class Capture:
    def __init__(self, out, scale, elf):
        self.pcm_cur = None
        self.out = out
        self.scale = scale
        self.elf = elf
        self.frames = 0
        self.last = None
        self.last_n = 0
        self.refresh = []
        os.makedirs(os.path.join(out, "screens"), exist_ok=True)
        self.csv_file = open(os.path.join(out, "screens", "refresh.csv"), "w", newline="")
        self.csv = csv.writer(self.csv_file)
        self.csv.writerow(["n", "t_ms", "type", "draw_us", "spi_us", "busy_us"])
        self.lost = 0          # UDP voice packets lost in this conversation
        self.lost_events = 0
        self.conv = 0
        self.audio = {}
        for kind in ("AUDIO_CUT", "AUDIO_STAT"):
            f = open(os.path.join(out, "screens", "audio_cuts.csv" if kind == "AUDIO_CUT" else "audio_stats.csv"),
                     "w", newline="")
            self.audio[kind] = (f, csv.writer(f), [])
        with open(os.path.join(out, "index.html"), "w") as f:
            f.write(PAGE)
        self._status()

    def _status(self):
        tmp = os.path.join(self.out, "status.json.tmp")
        with open(tmp, "w") as f:
            json.dump({"frames": self.frames, "frame": self.last, "n": self.last_n, "refresh": self.refresh[-50:]}, f)
        os.replace(tmp, os.path.join(self.out, "status.json"))

    def pcm(self, clean):
        """PCM_BEGIN / PCM / PCM_END (build with CONFIG_CACCAGOTCHI_DEV_PCM_DUMP):
        what the firmware sent to the speaker, saved as out/capture/pcm/*.wav."""
        m = PCM_BEGIN_RE.search(clean)
        if m:
            self.pcm_cur = {"id": m[1], "t_ms": m[2], "rate": int(m[3]), "ch": int(m[4]),
                            "n": int(m[5]), "kind": m[6] or "out", "chunks": {}}
            return True
        m = PCM_RE.search(clean)
        if m:
            if self.pcm_cur and m[1] == self.pcm_cur["id"]:
                try:
                    self.pcm_cur["chunks"][int(m[2])] = base64.b64decode(m[3])
                except ValueError:
                    pass
            return True
        m = PCM_END_RE.search(clean)
        if m:
            c, self.pcm_cur = self.pcm_cur, None
            if not c or m[1] != c["id"]:
                return True
            data = b"".join(c["chunks"][i] for i in sorted(c["chunks"]))
            missing = c["n"] * 2 - len(data)
            os.makedirs(os.path.join(self.out, "pcm"), exist_ok=True)
            name = os.path.join(self.out, "pcm", f"pcm_{int(c['id']):03d}_{c['kind']}_t{c['t_ms']}ms.wav")
            with wave.open(name, "wb") as w:
                w.setnchannels(c["ch"]); w.setsampwidth(2); w.setframerate(c["rate"])
                w.writeframes(data)
            note = f" ({missing // 2} samples missing)" if missing > 0 else ""
            print(f"[capture] {'microphone' if c['kind'] == 'mic' else 'speaker'} audio -> {name}{note}")
            return True
        return False

    def line(self, text):
        clean = ANSI_RE.sub("", text)
        if "PCM" in clean and self.pcm(clean):
            return
        m = FRAME_RE.search(clean)
        if m:
            n, t_ms, w, h, b64 = int(m[1]), int(m[2]), int(m[3]), int(m[4]), m[5]
            try:
                data = base64.b64decode(b64)
            except ValueError:
                print(f"[capture] frame {n}: bad base64 (line cut?)")
                return
            name = f"frame_{n:05d}.png"
            with open(os.path.join(self.out, "screens", name), "wb") as f:
                f.write(png_1bit(w, h, data, self.scale))
            shutil.copyfile(os.path.join(self.out, "screens", name), os.path.join(self.out, "screens", "latest.png"))
            self.frames += 1
            self.last, self.last_n = name, n
            print(f"\x1b[36m[capture] frame #{n} at {t_ms} ms -> {name}\x1b[0m")
            self._status()
            return  # don't flood the terminal with base64
        m = REFRESH_RE.search(clean)
        if m:
            fields = dict(kv.split("=", 1) for kv in m[1].split() if "=" in kv)
            self.refresh.append(fields)
            self.csv.writerow([fields.get(k, "") for k in ("n", "t_ms", "type", "draw_us", "spi_us", "busy_us")])
            self.csv_file.flush()
            self._status()
        m = SEQ_RE.search(clean)
        if m:
            self.lost += max(0, int(m[1]) - int(m[2]))
            self.lost_events += 1
        m = STATE_RE.search(clean)
        if m and m[1] == "speaking" and m[2] != "speaking":
            self.conv += 1
            print(f"\x1b[33m[capture] answer #{self.conv} ended: {self.lost} UDP voice packets lost "
                  f"({self.lost * 60} ms of speech) in {self.lost_events} gaps\x1b[0m")
            with open(os.path.join(self.out, "screens", "udp_loss.csv"), "a") as f:
                f.write(f"{self.conv},{self.lost},{self.lost_events}\n")
            self.lost = self.lost_events = 0
        m = AUDIO_RE.search(clean)
        if m:
            body = m[2].split(" -> ")
            fields = dict(kv.split("=", 1) for kv in body[0].replace("| conv:", "").split() if "=" in kv)
            if len(body) > 1:
                fields["cause"] = body[1].strip()
            f, w, cols = self.audio[m[1]]
            if not cols:
                cols += list(fields)
                w.writerow(cols)
            w.writerow([fields.get(c, "") for c in cols])
            f.flush()
        sys.stdout.write(text if text.endswith("\n") else text + "\n")
        m = BT_RE.search(clean)
        if m and self.elf and shutil.which("xtensa-esp32s3-elf-addr2line"):
            pcs = re.findall(r"(0x[0-9a-fA-F]+):0x[0-9a-fA-F]+", m[1])
            if pcs:
                res = subprocess.run(["xtensa-esp32s3-elf-addr2line", "-pfiaC", "-e", self.elf] + pcs,
                                     capture_output=True, text=True)
                print("\x1b[33m" + res.stdout + "\x1b[0m", end="")


def serve(out, port):
    handler = lambda *a, **k: http.server.SimpleHTTPRequestHandler(*a, directory=out, **k)
    http.server.SimpleHTTPRequestHandler.log_message = lambda *a: None
    srv = http.server.ThreadingHTTPServer(("127.0.0.1", port), handler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    print(f"[capture] live screen: http://localhost:{port}")


SILENCE_REOPEN_S = 15  # no log for this long: the USB link went stale

_input_started = False
# --netlog: the board's address (from its log packets), the socket to reach
# it, and when the last line came over USB. Commands go over Wi-Fi when USB
# has been quiet for a while (light sleep, or a stuck link).
_net = {"addr": None, "sock": None, "usb_at": 0.0, "seq": 0}


def start_input(ser, a):
    """Forward typed lines and timed --say prompts to the board's dev console."""
    global _input_started, _ser
    _ser = ser  # replaced on reconnect
    if _input_started:
        return
    _input_started = True

    def send(line):
        if _net["addr"] and _net["sock"] and time.monotonic() - _net["usb_at"] > 5:
            _net["seq"] += 1
            _net["sock"].sendto(f"#{_net['seq']} {line}\n".encode(), _net["addr"])
            print(f"\x1b[35m[capture] > {line} (Wi-Fi)\x1b[0m")
            return
        try:
            _ser.write((line + "\n").encode())
            print(f"\x1b[35m[capture] > {line}\x1b[0m")
        except Exception as e:  # port gone (board resetting)
            print(f"[capture] could not send: {e}")

    def keyboard():
        for line in sys.stdin:
            send(line.rstrip("\n"))

    def timed():
        if a.send:
            time.sleep(2)
            for line in a.send:
                send(line)
        if not a.say:
            return
        time.sleep(max(0, a.say_after - (2 if a.send else 0)))
        i = 0
        while True:
            send("say " + a.say[i % len(a.say)])
            i += 1
            if not a.say_every:
                return
            time.sleep(a.say_every)

    if sys.stdin and sys.stdin.isatty():
        threading.Thread(target=keyboard, daemon=True).start()
    if a.say or a.send:
        threading.Thread(target=timed, daemon=True).start()
    for item in a.at:
        secs, line = item.split(":", 1)

        def at(secs=float(secs), line=line):
            time.sleep(secs)
            send(line)
        threading.Thread(target=at, daemon=True).start()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", default=os.environ.get("ESPPORT") or next(iter(glob.glob("/dev/cu.usbmodem*")), None))
    ap.add_argument("--log", help="read a saved log file instead of the serial port")
    ap.add_argument("--out", default=os.path.join(ROOT, "out", "capture"))
    ap.add_argument("--scale", type=int, default=1, help="PNG pixel scale (1 = native 200x200)")
    ap.add_argument("--http", type=int, default=8001, help="live page port, 0 = off")
    ap.add_argument("--reset", action="store_true", help="reset the board when connecting")
    ap.add_argument("--save-log", help="also write the raw log to this file")
    ap.add_argument("--say", action="append", default=[], metavar="TEXT",
                    help="dev console: start a conversation with TEXT (repeat for several, used in turn)")
    ap.add_argument("--send", action="append", default=[], metavar="LINE",
                    help="dev console command sent 2 s after connecting (e.g. \"prio udp_receive 5\")")
    ap.add_argument("--at", action="append", default=[], metavar="SECONDS:LINE",
                    help="dev console command sent SECONDS after connecting, e.g. 200:'wake off'")
    ap.add_argument("--netlog", type=int, default=0, metavar="UDP_PORT",
                    help="also receive the log over Wi-Fi on this UDP port (dev console netlog), "
                         "used while USB is silent (light sleep)")
    ap.add_argument("--say-after", type=float, default=5, help="seconds before the first --say")
    ap.add_argument("--say-every", type=float, default=0, help="repeat --say every N seconds (0 = once)")
    a = ap.parse_args()

    # Keep the Mac (and its display) awake while capturing: a sleeping Mac can
    # suspend the USB port or slow this process down, and long tests (doze,
    # light sleep) would lose the board. caffeinate -w ends with this process.
    if sys.platform == "darwin" and shutil.which("caffeinate") and not a.log:
        subprocess.Popen(["caffeinate", "-dis", "-w", str(os.getpid())])

    elf =os.path.join(ROOT, "firmware", "build", "xiaozhi.elf")
    cap = Capture(a.out, a.scale, elf if os.path.exists(elf) else None)
    if a.http:
        serve(a.out, a.http)
    raw = open(a.save_log, "a") if a.save_log else None
    lock = threading.Lock()
    recent = {}  # line -> when seen: with --netlog most lines come twice

    def feed(t, net=False):
        with lock:
            now = time.monotonic()
            if not net:
                _net["usb_at"] = now
            # Wi-Fi lines are cut at 511 characters: compare on a prefix.
            # Log lines carry the board's uptime, so a repeat is a duplicate.
            key = t[:200]
            if key.strip() and now - recent.get(key, -1e9) < 60:
                return
            recent[key] = now
            if len(recent) > 2000:
                for k in [k for k, v in recent.items() if now - v > 60]:
                    del recent[k]
            if raw:
                raw.write(t + "\n"); raw.flush()
            cap.line(t)

    if a.log:
        with open(a.log, errors="replace") as f:
            for l in f:
                cap.line(l)
        print(f"[capture] {cap.frames} frames in {a.out}/screens")
        return

    netlog_cmd = None
    if a.netlog:
        import socket
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.bind(("0.0.0.0", a.netlog))
        probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        probe.connect(("10.255.255.255", 1))  # no packet sent: finds the LAN address
        netlog_cmd = f"netlog {probe.getsockname()[0]} {a.netlog}"
        probe.close()

        def receive():
            while True:
                data, addr = sock.recvfrom(4096)
                _net["addr"], _net["sock"] = (addr[0], a.netlog), sock
                for l in data.decode("utf-8", "replace").splitlines():
                    if l.strip():
                        feed(l.rstrip("\r"), net=True)
        threading.Thread(target=receive, daemon=True).start()
        print(f"[capture] listening for the Wi-Fi log on UDP {a.netlog}")

    import serial  # from the ESP-IDF Python environment
    if not a.port:
        sys.exit("no board found (/dev/cu.usbmodem*); pass --port")
    while True:
        try:
            ser = serial.Serial()
            ser.port, ser.baudrate, ser.timeout = a.port, 115200, 0.2
            ser.write_timeout = 1  # a sleeping board must not block a send
            # The ESP32-S3 USB Serial/JTAG resets the chip on DTR low + RTS high.
            # pyserial would lower DTR before RTS when opening (a reset), so open
            # with the lines untouched, then drop RTS first, then DTR.
            ser.open()
            ser.rts = False
            ser.dtr = False
            if a.reset:  # same pulse as esptool's hard reset
                ser.rts = True; time.sleep(0.1); ser.rts = False
                a.reset = False
            print(f"[capture] connected to {a.port}")
            start_input(ser, a)
            if netlog_cmd:
                try:
                    ser.write((netlog_cmd + "\n").encode())
                except Exception:
                    pass
            buf = b""
            last_data = time.monotonic()
            while True:
                chunk = ser.read(4096)
                if not chunk:
                    # After light sleep (wake word off) the USB link can come
                    # back without the port ever erroring: reads just stay
                    # empty. The board logs at least every 10 s, so reopen.
                    if time.monotonic() - last_data > SILENCE_REOPEN_S:
                        print(f"[capture] silent for {SILENCE_REOPEN_S} s, reopening the port")
                        ser.close()
                        time.sleep(1)
                        break
                    continue
                last_data = time.monotonic()
                buf += chunk
                *lines, buf = buf.split(b"\n")
                for l in lines:
                    feed(l.decode("utf-8", "replace").rstrip("\r"))
        except KeyboardInterrupt:
            print(f"\n[capture] {cap.frames} frames in {a.out}/screens")
            return
        except (OSError, serial.SerialException):
            # the USB port disappears while the board resets or is flashed
            print("[capture] port lost, waiting for the board...")
            time.sleep(1)


if __name__ == "__main__":
    main()
