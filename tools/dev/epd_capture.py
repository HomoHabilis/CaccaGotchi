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
import zlib

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
FRAME_RE = re.compile(r"EPD_FRAME n=(\d+) t_ms=(-?\d+) w=(\d+) h=(\d+) b64=(\S+)")
REFRESH_RE = re.compile(r"EPD_REFRESH (.*)")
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
        with open(os.path.join(out, "index.html"), "w") as f:
            f.write(PAGE)
        self._status()

    def _status(self):
        tmp = os.path.join(self.out, "status.json.tmp")
        with open(tmp, "w") as f:
            json.dump({"frames": self.frames, "frame": self.last, "n": self.last_n, "refresh": self.refresh[-50:]}, f)
        os.replace(tmp, os.path.join(self.out, "status.json"))

    def line(self, text):
        clean = ANSI_RE.sub("", text)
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


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", default=os.environ.get("ESPPORT") or next(iter(glob.glob("/dev/cu.usbmodem*")), None))
    ap.add_argument("--log", help="read a saved log file instead of the serial port")
    ap.add_argument("--out", default=os.path.join(ROOT, "out", "capture"))
    ap.add_argument("--scale", type=int, default=1, help="PNG pixel scale (1 = native 200x200)")
    ap.add_argument("--http", type=int, default=8001, help="live page port, 0 = off")
    ap.add_argument("--reset", action="store_true", help="reset the board when connecting")
    ap.add_argument("--save-log", help="also write the raw log to this file")
    a = ap.parse_args()

    elf = os.path.join(ROOT, "firmware", "build", "xiaozhi.elf")
    cap = Capture(a.out, a.scale, elf if os.path.exists(elf) else None)
    if a.http:
        serve(a.out, a.http)
    raw = open(a.save_log, "a") if a.save_log else None

    if a.log:
        with open(a.log, errors="replace") as f:
            for l in f:
                cap.line(l)
        print(f"[capture] {cap.frames} frames in {a.out}/screens")
        return

    import serial  # from the ESP-IDF Python environment
    if not a.port:
        sys.exit("no board found (/dev/cu.usbmodem*); pass --port")
    while True:
        try:
            ser = serial.Serial()
            ser.port, ser.baudrate, ser.timeout = a.port, 115200, 0.2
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
            buf = b""
            while True:
                chunk = ser.read(4096)
                if not chunk:
                    continue
                buf += chunk
                *lines, buf = buf.split(b"\n")
                for l in lines:
                    t = l.decode("utf-8", "replace").rstrip("\r")
                    if raw:
                        raw.write(t + "\n"); raw.flush()
                    cap.line(t)
        except KeyboardInterrupt:
            print(f"\n[capture] {cap.frames} frames in {a.out}/screens")
            return
        except (OSError, serial.SerialException):
            # the USB port disappears while the board resets or is flashed
            print("[capture] port lost, waiting for the board...")
            time.sleep(1)


if __name__ == "__main__":
    main()
