#!/usr/bin/env python3
"""Run CaccaGotchi firmware in Espressif QEMU and check display + OTA updates.

Nothing here touches real hardware. Two scenarios:

  boot  Boot the emulator build, wait for the e-paper panel to refresh, and save
        screenshots of the emulated 200x200 screen.

  ota   Exercise the over-the-air update path end to end (offers come from our
        own manifest; the AI server's firmware offers must be ignored):
          1. good update   2.6.0 -> newer version, reboot, new version marks itself valid
          2. broken file   a corrupted download must be rejected, old version keeps running
          3. bad firmware  an update that crashes on boot must be rolled back by the bootloader

  assets  Cut the power in the middle of an assets (wake word, fonts) download, then
          power back on: the device must still boot, see that the partition is
          damaged, download the assets again and get its wake word back.

Usage (after building, see emulator/README.md):
  python3 emulator/qemu_test.py boot --flash build/merged-binary.bin --out out/
  python3 emulator/qemu_test.py ota  --flash base-merged.bin --good-app good.bin \
      --crash-app crash.bin --out out/
  python3 emulator/qemu_test.py assets --flash base-merged.bin --out out/

Requires qemu-system-xtensa from ESP-IDF (idf_tools.py install qemu-xtensa) on PATH.
Only the Python standard library is used.
"""

import argparse
import http.server
import json
import os
import queue
import re
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
EFUSE_IMAGE = HERE / "qemu_efuse_esp32s3.bin"
OTA_PORT = 8070
# QEMU user-mode networking: the host is reachable from the guest at 10.0.2.2
HOST_FROM_GUEST = f"http://10.0.2.2:{OTA_PORT}"

ANSI = re.compile(r"\x1b\[[0-9;]*m")


# --------------------------------------------------------------------------
# Screenshots: QEMU writes PPM; convert to PNG (scaled up) with zlib only.
# --------------------------------------------------------------------------
def ppm_to_png(ppm_path: Path, png_path: Path, scale: int = 2) -> None:
    data = ppm_path.read_bytes()
    # Header: P6\n<w> <h>\n<max>\n
    parts = []
    idx = 0
    while len(parts) < 4:
        while data[idx:idx + 1].isspace():
            idx += 1
        if data[idx:idx + 1] == b"#":
            idx = data.index(b"\n", idx) + 1
            continue
        end = idx
        while not data[end:end + 1].isspace():
            end += 1
        parts.append(data[idx:end])
        idx = end
    idx += 1
    assert parts[0] == b"P6", "expected binary PPM"
    w, h = int(parts[1]), int(parts[2])
    pixels = data[idx:idx + w * h * 3]
    rows = []
    for y in range(h):
        row = pixels[y * w * 3:(y + 1) * w * 3]
        scaled = b"".join(row[x * 3:x * 3 + 3] * scale for x in range(w))
        rows.extend([b"\x00" + scaled] * scale)
    raw = b"".join(rows)

    def chunk(tag: bytes, body: bytes) -> bytes:
        return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body))

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", w * scale, h * scale, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(raw, 9))
    png += chunk(b"IEND", b"")
    png_path.write_bytes(png)


# --------------------------------------------------------------------------
# A fake server standing in for both backends:
#   POST /xiaozhi/ota/               the AI server (xiaozhi.me). Like the real
#                                    one, it also offers a "stock" firmware,
#                                    which CaccaGotchi must ignore.
#   GET  /caccagotchi/manifest.json  our own update manifest (GitHub Pages)
# --------------------------------------------------------------------------
BOARD_NAME = "caccagotchi-qemu"
STOCK_FW_PATH = "/fw/stock-xiaozhi.bin"
class OtaServer:
    def __init__(self, files: dict):
        self.files = files            # url path -> bytes
        self.offer = None             # (version, url path) or None, via our manifest
        self.requests = []            # reported versions, in order
        self.manifest_requests = 0
        self.stock_downloads = 0      # must stay 0: the AI server's offer is ignored
        self.assets = None            # (url path, checksum, length) offered in the manifest
        self.cut_after = {}           # url path -> bytes to send before the "power cut"
        self.cut_reached = threading.Event()  # set once those bytes were sent
        self.release = threading.Event()      # lets a stalled transfer end (test cleanup)
        self.lock = threading.Lock()
        server = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                sys.stdout.write("[ota-server] " + (fmt % args) + "\n")

            def _check_version(self):
                length = int(self.headers.get("Content-Length") or 0)
                body = self.rfile.read(length).decode("utf-8", "replace") if length else ""
                m = re.search(r'"application"\s*:\s*\{[^}]*?"version"\s*:\s*"([^"]+)"', body)
                reported = m.group(1) if m else "?"
                with server.lock:
                    server.requests.append(reported)
                    offer = server.offer
                # The AI server always tempts the device with a newer stock firmware.
                fw = {"version": "99.0.0", "url": HOST_FROM_GUEST + STOCK_FW_PATH}
                payload = json.dumps({
                    "firmware": fw,
                    "server_time": {"timestamp": int(time.time() * 1000), "timezone_offset": 60},
                }).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

            def do_POST(self):
                if self.path.startswith("/xiaozhi/ota"):
                    return self._check_version()
                self.send_error(404)

            def _manifest(self):
                with server.lock:
                    server.manifest_requests += 1
                    offer = server.offer
                    assets = server.assets
                builds = {}
                if offer:
                    version, path = offer
                    builds[BOARD_NAME] = {"version": version, "url": HOST_FROM_GUEST + path}
                    if assets:
                        a_path, a_sum, a_len = assets
                        builds[BOARD_NAME]["assets"] = {"url": HOST_FROM_GUEST + a_path,
                                                        "checksum": a_sum, "length": a_len}
                payload = json.dumps({"builds": builds}).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

            def do_GET(self):
                if self.path.startswith("/xiaozhi/ota"):
                    return self._check_version()
                if self.path.startswith("/caccagotchi/manifest.json"):
                    return self._manifest()
                if self.path == STOCK_FW_PATH:
                    with server.lock:
                        server.stock_downloads += 1
                    return self.send_error(404)
                body = server.files.get(self.path)
                if body is None:
                    return self.send_error(404)
                with server.lock:
                    cut = server.cut_after.get(self.path)
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                if cut is None:
                    self.wfile.write(body)
                    return
                # Send the start of the file, then stall: the test cuts the power
                # while the device is still writing.
                self.wfile.write(body[:cut])
                self.wfile.flush()
                server.cut_reached.set()
                server.release.wait(900)

        http.server.ThreadingHTTPServer.allow_reuse_address = True
        self.httpd = http.server.ThreadingHTTPServer(("0.0.0.0", OTA_PORT), Handler)
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)

    def start(self):
        self.thread.start()

    def stop(self):
        self.release.set()
        self.httpd.shutdown()


# --------------------------------------------------------------------------
# QEMU process wrapper
# --------------------------------------------------------------------------
class Qemu:
    def __init__(self, flash: Path, workdir: Path, log_path: Path, octal_psram: bool):
        self.workdir = workdir
        self.monitor_path = workdir / "qemu-monitor.sock"
        self.serial_path = workdir / "qemu-serial.raw"
        if self.serial_path.exists():
            self.serial_path.unlink()
        if self.monitor_path.exists():
            self.monitor_path.unlink()
        efuse = workdir / "qemu_efuse.bin"
        if not efuse.exists():
            shutil.copy(EFUSE_IMAGE, efuse)
        args = [
            "qemu-system-xtensa", "-M", "esp32s3", "-m", "8M",  # the real V2 board has 8 MB PSRAM; 32 MB leaves no virtual address space for flash mmap
            "-drive", f"file={flash},if=mtd,format=raw",
            "-drive", f"file={efuse},if=none,format=raw,id=efuse",
            "-global", "driver=nvram.esp32s3.efuse,property=drive,value=efuse",
            "-global", "driver=timer.esp32s3.timg,property=wdt_disable,value=true",
            # One host thread runs both emulated cores. With the default
            # multi-threaded TCG each core gets its own host thread, and Espressif's
            # flash cache/MMU model is not safe against that: while one core writes
            # flash (OTA) or remaps the cache, the other can see a half-changed memory
            # map. That gave random guest panics (LoadStorePIFAddrError on valid
            # addresses, garbage reads from mmapped flash) and QEMU aborts with
            # "Bad ram pointer". Real hardware stalls the other core instead.
            "-accel", "tcg,thread=single",
            "-nic", "user,model=open_eth",
            # A display backend is needed: the virtual framebuffer only finishes
            # a refresh when QEMU's display loop runs, and "-display none" has
            # none. SDL with its dummy video driver gives one without a window.
            "-display", "sdl",
            "-monitor", f"unix:{self.monitor_path},server,nowait",
            # Serial goes to a file that we tail: "-serial stdio" drops output
            # when stdin is not a terminal (as under CI).
            "-serial", f"file:{self.serial_path}",
        ]
        if octal_psram:
            args += ["-global", "driver=ssi_psram,property=is_octal,value=true"]
        self.log = open(log_path, "a", encoding="utf-8")
        self.lines = queue.Queue()
        self.history = []
        self.qemu_out = open(workdir / "qemu-stderr.log", "a", encoding="utf-8")
        self.proc = subprocess.Popen(args, env={**os.environ, "SDL_VIDEODRIVER": os.environ.get("SDL_VIDEODRIVER", "dummy")}, stdin=subprocess.DEVNULL, stdout=self.qemu_out,
                                     stderr=subprocess.STDOUT)
        threading.Thread(target=self._pump, daemon=True).start()

    def _pump(self):
        while not self.serial_path.exists():
            if self.proc.poll() is not None:
                return
            time.sleep(0.1)
        pending = b""
        with open(self.serial_path, "rb") as f:
            while True:
                chunk = f.read(65536)
                if not chunk:
                    if self.proc.poll() is not None:
                        break
                    time.sleep(0.05)
                    continue
                pending += chunk
                *lines, pending = pending.split(b"\n")
                for raw in lines:
                    line = ANSI.sub("", raw.decode("utf-8", "replace")).rstrip("\r")
                    self.log.write(line + "\n")
                    self.log.flush()
                    self.history.append(line)
                    self.lines.put(line)

    def expect(self, pattern: str, timeout: float, fail_on=None) -> re.Match:
        """Wait for a serial log line matching pattern; return the match."""
        rx = re.compile(pattern)
        bad = re.compile(fail_on) if fail_on else None
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                line = self.lines.get(timeout=0.5)
            except queue.Empty:
                if self.proc.poll() is not None:
                    tail = (self.workdir / "qemu-stderr.log").read_text(errors="replace")[-2000:]
                    raise RuntimeError(f"QEMU exited (code {self.proc.returncode}) while waiting "
                                       f"for /{pattern}/: {tail}")
                continue
            if bad and bad.search(line):
                raise RuntimeError(f"unexpected line while waiting for /{pattern}/: {line}")
            m = rx.search(line)
            if m:
                return m
        raise TimeoutError(f"timed out after {timeout:.0f}s waiting for /{pattern}/")

    def monitor(self, command: str) -> None:
        for _ in range(50):
            if self.monitor_path.exists():
                break
            time.sleep(0.1)
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.connect(str(self.monitor_path))
            s.settimeout(5)
            s.sendall((command + "\n").encode())
            time.sleep(0.5)
            try:
                s.recv(65536)
            except socket.timeout:
                pass

    def screenshot(self, png_path: Path) -> None:
        ppm = png_path.with_suffix(".ppm")
        self.monitor(f"screendump {ppm}")
        for _ in range(50):
            if ppm.exists() and ppm.stat().st_size > 0:
                break
            time.sleep(0.1)
        time.sleep(0.3)
        ppm_to_png(ppm, png_path)
        ppm.unlink()
        print(f"[test] screenshot {png_path}")

    def stop(self):
        t0 = time.time()
        how = "already exited"
        if self.proc.poll() is None:
            self.proc.terminate()
            how = "SIGTERM"
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
                how = "SIGKILL after SIGTERM timeout"
        print(f"[test] qemu stopped ({how}, code {self.proc.returncode}, {time.time() - t0:.1f}s); "
              f"boots seen: {sum('App version:' in l for l in self.history)}, "
              f"resets: {[l for l in self.history if l.startswith('rst:')]}")
        self.log.close()
        self.qemu_out.close()


# --------------------------------------------------------------------------
# Scenarios
# --------------------------------------------------------------------------
def prepare_flash(src: Path, out: Path) -> Path:
    flash = out / "qemu_flash.bin"
    shutil.copy(src, flash)
    size = flash.stat().st_size
    target = 8 * 1024 * 1024
    if size < target:
        with open(flash, "ab") as f:
            f.write(b"\xff" * (target - size))
    return flash


def app_version(path: Path) -> str:
    """Read the version string from an ESP-IDF app image (esp_app_desc_t)."""
    data = path.read_bytes()[:4096]
    magic = data.find(struct.pack("<I", 0xABCD5432))
    if magic < 0:
        raise ValueError(f"{path} is not an ESP-IDF app image")
    return data[magic + 16:magic + 48].split(b"\0")[0].decode()


OTA_STATES = {0: "NEW", 1: "PENDING_VERIFY", 2: "VALID", 3: "INVALID", 4: "ABORTED",
              0xFFFFFFFF: "UNDEFINED"}


def otadata(flash: Path) -> list:
    """Decode the two otadata entries (0xd000, 0xe000) of a flash image."""
    data = flash.read_bytes()
    entries = []
    for off in (0xD000, 0xE000):
        seq, = struct.unpack_from("<I", data, off)
        state, crc = struct.unpack_from("<II", data, off + 24)
        ok = seq != 0xFFFFFFFF and crc == zlib.crc32(struct.pack("<I", seq), 0xFFFFFFFF)
        entries.append({"seq": seq, "state": OTA_STATES.get(state, hex(state)), "crc_ok": ok})
    return entries


def run_boot(args) -> dict:
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    flash = prepare_flash(Path(args.flash), out)
    server = OtaServer({})
    server.start()
    q = Qemu(flash, out, out / "boot-serial.log", args.octal_psram)
    results = {}
    try:
        m = q.expect(r"App version:\s+(\S+)", 60)
        results["version"] = m.group(1)
        q.expect(r"Emulated \d+x\d+ e-paper panel ready", 60)
        q.expect(r"EPD_REFRESH type=full", 60)
        q.screenshot(out / "01-first-full-refresh.png")
        q.expect(r"EPD_REFRESH type=partial", 90)
        time.sleep(2)
        q.screenshot(out / "02-boot-screen.png")
        q.expect(r"Current version: ", 120)
        time.sleep(8)
        q.screenshot(out / "03-after-version-check.png")
        # Let it idle to measure how often the panel refreshes
        idle_start = len(q.history)
        time.sleep(args.idle_seconds)
        q.screenshot(out / "04-idle.png")
        refreshes = [l for l in q.history if "EPD_REFRESH" in l]
        idle = [l for l in q.history[idle_start:] if "EPD_REFRESH" in l]
        results["full_refreshes"] = sum("type=full" in l for l in refreshes)
        results["partial_refreshes"] = sum("type=partial" in l for l in refreshes)
        results["idle_seconds"] = args.idle_seconds
        results["idle_refreshes"] = len(idle)
        results["ota_checks"] = server.requests
        results["manifest_checks"] = server.manifest_requests
        results["stock_firmware_downloads"] = server.stock_downloads
        results["ignored_ai_server_offer"] = any("Ignoring firmware offer" in l for l in q.history)
        results["panics"] = [l for l in q.history if "Guru Meditation" in l or "abort()" in l]
        results["ok"] = (not results["panics"] and results["stock_firmware_downloads"] == 0
                         and results["ignored_ai_server_offer"])
    finally:
        q.stop()
        server.stop()
    return results


def run_ota(args) -> dict:
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    flash = prepare_flash(Path(args.flash), out)
    good = Path(args.good_app).read_bytes()
    crash = Path(args.crash_app).read_bytes()
    good_ver = app_version(Path(args.good_app))
    crash_ver = app_version(Path(args.crash_app))
    # A corrupted copy of the good image: same size, payload bytes flipped in the
    # middle so the header looks fine but the checksum/hash cannot match.
    broken = bytearray(good)
    mid = len(broken) // 2
    for i in range(mid, mid + 4096):
        broken[i] ^= 0xFF
    broken_ver = "9.9.9"
    server = OtaServer({"/fw/good.bin": good, "/fw/broken.bin": bytes(broken),
                        "/fw/crash.bin": crash})
    server.start()
    steps = []

    def step(name, ok, detail=""):
        steps.append({"step": name, "ok": ok, "detail": detail})
        print(f"[test] {'PASS' if ok else 'FAIL'} {name} {detail}")

    def no_crash(name, q, expected_aborts=0):
        """Any panic the scenario did not cause on purpose fails the run: a crash
        and reboot can otherwise hide behind a passing step."""
        guru = [l for l in q.history if "Guru Meditation" in l]
        aborts = [l for l in q.history if "abort() was called" in l]
        bad = guru + aborts[expected_aborts:]
        step(f"{name}: no unexpected crash", not bad, "; ".join(bad[:3]))

    try:
        # Step 1: good update
        server.offer = (good_ver, "/fw/good.bin")
        q = Qemu(flash, out, out / "ota-1-good-serial.log", args.octal_psram)
        try:
            base = q.expect(r"App version:\s+(\S+)", 60).group(1)
            q.expect(r"Upgrading firmware from", 180)
            time.sleep(3)
            q.screenshot(out / "ota-1a-downloading.png")
            q.expect(r"Firmware upgrade successful", 300)
            new = q.expect(r"App version:\s+(\S+)", 60).group(1)
            server.offer = None  # after reboot: no newer version, so it marks itself valid
            q.expect(r"Marking firmware as valid", 180)
            time.sleep(5)
            q.screenshot(out / "ota-1b-after-update.png")
            step("good update installs and boots", new == good_ver, f"{base} -> {new}")
            no_crash("good update", q)
        finally:
            q.stop()
            print(f"[test] otadata: {otadata(flash)}")

        # Step 2: corrupted download must be rejected
        server.offer = (broken_ver, "/fw/broken.bin")
        q = Qemu(flash, out, out / "ota-2-broken-serial.log", args.octal_psram)
        try:
            v = q.expect(r"App version:\s+(\S+)", 60).group(1)
            q.expect(r"Firmware upgrade failed", 300)
            server.offer = None
            time.sleep(8)
            q.screenshot(out / "ota-2-after-rejected-update.png")
            rebooted = sum("App version:" in l for l in q.history) > 1
            step("corrupted update is rejected, device keeps running", v == good_ver and not rebooted,
                 f"still on {v}")
            no_crash("corrupted update", q)
        finally:
            q.stop()
            print(f"[test] otadata: {otadata(flash)}")

        # Step 3: firmware that crashes on boot must be rolled back
        server.offer = (crash_ver, "/fw/crash.bin")
        q = Qemu(flash, out, out / "ota-3-crash-serial.log", args.octal_psram)
        try:
            q.expect(r"App version:\s+(\S+)", 60)
            q.expect(r"Firmware upgrade successful", 300)
            q.expect(r"CACCAGOTCHI_CRASH_TEST", 120)
            server.offer = None
            back = q.expect(r"App version:\s+(\S+)", 120).group(1)
            q.expect(r"Running partition: ", 180)
            time.sleep(5)
            q.screenshot(out / "ota-3-after-rollback.png")
            step("crashing update is rolled back", back == good_ver, f"crashed {crash_ver}, back on {back}")
            # The bad firmware aborts once on purpose; the bootloader must not try it again.
            no_crash("crashing update", q, expected_aborts=1)
        finally:
            q.stop()
            print(f"[test] otadata: {otadata(flash)}")
    except Exception as e:  # noqa: BLE001 - report every failure as a failed step
        step("scenario error", False, repr(e))
    finally:
        server.stop()
    step("stock firmware from the AI server is never downloaded", server.stock_downloads == 0,
         f"{server.stock_downloads} download attempts")
    return {"steps": steps, "ok": bool(steps) and all(s["ok"] for s in steps),
            "ota_checks": server.requests}


# Assets partition (partitions/v2/8m.csv) and the header the firmware checks:
# file count, 16-bit checksum of the payload, payload length (Assets::InitializePartition).
ASSETS_OFFSET = 0x600000
ASSETS_SIZE = 0x200000
ASSET_ENTRY = struct.Struct("<32sIIHH")  # mmap_assets_table


def assets_header(flash: bytes) -> tuple:
    return struct.unpack_from("<III", flash, ASSETS_OFFSET)


def assets_checksum(payload: bytes, signed_chars: bool) -> int:
    if signed_chars:  # the firmware sums `char`, which may be signed on the target
        return sum(b - 256 if b > 127 else b for b in payload) & 0xFFFF
    return sum(payload) & 0xFFFF


def newer_assets(flash: bytes) -> bytes:
    """The emulator image's own assets plus one extra file: a different, valid image
    (new checksum and length), as a release with a new wake word would publish."""
    files, chksum, length = assets_header(flash)
    if length == 0 or length > ASSETS_SIZE - 12:
        raise ValueError(f"no valid assets image in the base flash (length {length:#x})")
    payload = flash[ASSETS_OFFSET + 12:ASSETS_OFFSET + 12 + length]
    signed = None
    for candidate in (False, True):
        if assets_checksum(payload, candidate) == chksum:
            signed = candidate
            break
    if signed is None:
        raise ValueError("cannot reproduce the assets checksum of the base flash")
    table = payload[:files * ASSET_ENTRY.size]
    data = payload[files * ASSET_ENTRY.size:]
    extra = b"ZZ" + bytes(range(256)) * 64
    entry = ASSET_ENTRY.pack(b"caccagotchi_test.bin", len(extra) - 2, len(data), 0, 0)
    new_payload = table + entry + data + extra
    header = struct.pack("<III", files + 1, assets_checksum(new_payload, signed), len(new_payload))
    return header + new_payload


def flash_app_version(flash: bytes) -> str:
    """Version of the app in ota_0 (0x20000) of a merged flash image."""
    data = flash[0x20000:0x20000 + 4096]
    magic = data.find(struct.pack("<I", 0xABCD5432))
    if magic < 0:
        raise ValueError("no app image at 0x20000")
    return data[magic + 16:magic + 48].split(b"\0")[0].decode()


def run_assets(args) -> dict:
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    flash = prepare_flash(Path(args.flash), out)
    base = flash.read_bytes()
    new = newer_assets(base)
    _, new_sum, new_len = struct.unpack_from("<III", new)
    version = flash_app_version(base)
    server = OtaServer({"/assets/new.bin": new})
    # Same app version (nothing to install), new assets image.
    server.offer = (version, "/fw/unused.bin")
    server.assets = ("/assets/new.bin", new_sum, new_len)
    # Cut in the middle, well past the first sector so the header is already erased.
    server.cut_after["/assets/new.bin"] = len(new) // 2
    server.start()
    steps = []

    def step(name, ok, detail=""):
        steps.append({"step": name, "ok": ok, "detail": detail})
        print(f"[test] {'PASS' if ok else 'FAIL'} {name} {detail}")

    def no_crash(name, q):
        bad = [l for l in q.history if "Guru Meditation" in l or "abort() was called" in l]
        step(f"{name}: no crash", not bad, "; ".join(bad[:3]))

    wake_ready = r"MicroWakeWord: .* ready"
    try:
        print(f"[test] base {version}: assets {assets_header(base)}, offering {new_sum:#x}/{new_len:#x}")
        # Step 1: the download starts, then the power goes out halfway through it.
        q = Qemu(flash, out, out / "assets-1-cut-serial.log", args.octal_psram)
        try:
            q.expect(r"App version:", 60)
            q.expect(r"New assets \S+ .*download queued", 240)
            q.expect(r"Rebooting to install new assets", 60)
            q.expect(r"Downloading new version of assets", 180)
            if not server.cut_reached.wait(300):
                raise TimeoutError("the device never fetched half of the assets")
            time.sleep(5)  # let it write what it received, then pull the plug
            q.screenshot(out / "assets-1-downloading.png")
            no_crash("before the power cut", q)
        finally:
            q.stop()
        cut = flash.read_bytes()
        files, chksum, length = assets_header(cut)
        written = cut[ASSETS_OFFSET + 12:ASSETS_OFFSET + 12 + 4096] == new[12:12 + 4096]
        step("power cut mid-write leaves the assets unmarked (header not written yet)",
             length == 0xFFFFFFFF and written,
             f"header {files:#x}/{chksum:#x}/{length:#x}, new data on flash: {written}")

        # Step 2: power back on, the server answers normally again.
        with server.lock:
            server.cut_after.clear()
        q = Qemu(flash, out, out / "assets-2-repair-serial.log", args.octal_psram)
        try:
            q.expect(r"App version:", 60)
            q.expect(r"Assets partition is not valid, running without it", 120)
            step("boots without crashing on the damaged partition", True)
            q.expect(r"Assets partition is damaged .*repair 1/3", 240)
            q.expect(r"Rebooting to install new assets", 60)
            q.expect(r"Downloading new version of assets", 180)
            q.expect(r"assets download completed", 300)
            # The version check (which now finds the assets up to date) runs before the
            # wake word starts, once the device is idle.
            q.expect(wake_ready, 300)
            time.sleep(5)
            q.screenshot(out / "assets-2-repaired.png")
            up_to_date = any("Assets are up to date" in l for l in q.history)
            step("assets downloaded again, wake word back", up_to_date,
                 "manifest check then finds them up to date" if up_to_date else
                 "no 'Assets are up to date' after the repair")
            no_crash("repair", q)
        finally:
            q.stop()
        files, chksum, length = assets_header(flash.read_bytes())
        step("partition holds the new assets", (chksum, length) == (new_sum, new_len),
             f"header {files}/{chksum:#x}/{length:#x}")
    except Exception as e:  # noqa: BLE001 - report every failure as a failed step
        step("scenario error", False, repr(e))
    finally:
        server.stop()
    return {"steps": steps, "ok": bool(steps) and all(s["ok"] for s in steps)}


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("boot")
    b.add_argument("--flash", required=True, help="merged flash image of the emulator build")
    b.add_argument("--out", required=True)
    b.add_argument("--idle-seconds", type=int, default=60)
    b.add_argument("--octal-psram", action="store_true")
    o = sub.add_parser("ota")
    o.add_argument("--flash", required=True, help="merged flash image of the base emulator build")
    o.add_argument("--good-app", required=True, help="app .bin with a newer version")
    o.add_argument("--crash-app", required=True, help="app .bin whose version is CONFIG_CACCAGOTCHI_QEMU_CRASH_VERSION (2.7.0)")
    o.add_argument("--out", required=True)
    o.add_argument("--octal-psram", action="store_true")
    a = sub.add_parser("assets")
    a.add_argument("--flash", required=True, help="merged flash image of the base emulator build")
    a.add_argument("--out", required=True)
    a.add_argument("--octal-psram", action="store_true")
    args = p.parse_args()
    run = {"boot": run_boot, "ota": run_ota, "assets": run_assets}[args.cmd]
    results = run(args)
    Path(args.out, f"{args.cmd}-results.json").write_text(json.dumps(results, indent=2))
    print(json.dumps(results, indent=2))
    sys.exit(0 if results.get("ok") else 1)


if __name__ == "__main__":
    main()
