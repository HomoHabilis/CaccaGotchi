#!/usr/bin/env python3
"""Run Espressif's AEC (emulator/aec_bench) on a WAV file inside QEMU.

Input: a 2-channel WAV, left = microphone, right = playback reference
(what tools/aec_sim/make_scene.py writes, or a board recording made with the
dev command "rec 8 test" on an AEC build). Any rate: resampled to 16 kHz.
Output: <out>_afe.wav (the AFE, set up like the firmware) and <out>_raw.wav
(plain aec_process), plus the cycle counts the bench printed.

  python3 tools/aec_sim/run_bench.py --build /tmp/aecb_build scene.wav out/scene
"""
import argparse, os, re, shutil, struct, subprocess, sys, tempfile, time
from pathlib import Path

import numpy as np
from scipy.io import wavfile
from scipy.signal import resample_poly

HERE = Path(__file__).resolve().parent
EFUSE = HERE.parent.parent / "emulator" / "qemu_efuse_esp32s3.bin"
FLASH_SIZE = 8 * 1024 * 1024
PCMIN = 0x200000
PCMIN_SIZE = 0x400000
PCMOUT = 0x600000


def load_stereo16k(path):
    rate, x = wavfile.read(path)
    if x.ndim != 2 or x.shape[1] != 2:
        sys.exit(f"{path}: need 2 channels (mic, reference)")
    x = x.astype(np.float64)
    if rate != 16000:
        from math import gcd
        g = gcd(rate, 16000)
        x = resample_poly(x, 16000 // g, rate // g, axis=0)
    return np.clip(np.round(x), -32768, 32767).astype(np.int16)


def build_flash(build, pcm, flash_path, flags=0):
    flash = bytearray(b"\xff" * FLASH_SIZE)
    for line in (Path(build) / "flash_args").read_text().splitlines():
        if not line.startswith("0x"):
            continue
        off, f = line.split()
        data = (Path(build) / f).read_bytes()
        o = int(off, 16)
        flash[o:o + len(data)] = data
    blob = b"AECB" + struct.pack("<IIII", len(pcm), 2, 16000, flags) + pcm.tobytes()
    if len(blob) > PCMIN_SIZE:
        sys.exit(f"input too long: max {(PCMIN_SIZE - 20) // 4 / 16000:.0f} s")
    flash[PCMIN:PCMIN + len(blob)] = blob
    Path(flash_path).write_bytes(flash)


def run_qemu(flash_path, efuse_path, log_path, timeout):
    args = [os.environ.get("QEMU", "qemu-system-xtensa"), "-M", "esp32s3", "-m", "8M",
            "-drive", f"file={flash_path},if=mtd,format=raw",
            "-drive", f"file={efuse_path},if=none,format=raw,id=efuse",
            "-global", "driver=nvram.esp32s3.efuse,property=drive,value=efuse",
            "-icount", "0",  # 1 instruction = 1 cycle: makes CCOUNT an instruction count
            "-nographic", "-serial", f"file:{log_path}", "-monitor", "none"]
    p = subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    t0 = time.time()
    try:
        while time.time() - t0 < timeout:
            time.sleep(1)
            log = Path(log_path).read_text(errors="replace") if Path(log_path).exists() else ""
            if "BENCH_DONE" in log or "Guru Meditation" in log or "abort()" in log or p.poll() is not None:
                break
    finally:
        p.terminate()
        try:
            p.wait(5)
        except subprocess.TimeoutExpired:
            p.kill()
    return Path(log_path).read_text(errors="replace")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True, help="aec_bench build directory")
    ap.add_argument("--timeout", type=int, default=900)
    ap.add_argument("--all-modes", action="store_true", help="also time SR_LOW/SR_HIGH/FD_LOW")
    ap.add_argument("--no-afe", action="store_true", help="only aec_process (same output, faster)")
    ap.add_argument("--nlp", choices=["normal", "aggr", "veryaggr"], default="veryaggr",
                    help="NLP level (firmware: veryaggr)")
    ap.add_argument("wav")
    ap.add_argument("out", help="output prefix")
    a = ap.parse_args()
    pcm = load_stereo16k(a.wav)
    out = Path(a.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as td:
        flash = Path(td) / "flash.bin"
        efuse = Path(td) / "efuse.bin"
        shutil.copy(EFUSE, efuse)
        flags = (1 if a.all_modes else 0) | (2 if a.no_afe else 0)
        flags |= (["normal", "aggr", "veryaggr"].index(a.nlp) + 1) << 4
        build_flash(a.build, pcm, flash, flags)
        log = run_qemu(flash, efuse, str(out) + "_qemu.log", a.timeout)
        if "BENCH_DONE" not in log:
            print(log[-3000:])
            sys.exit("bench did not finish")
        fl = flash.read_bytes()
    magic, n, afe_off, raw_off = struct.unpack("<4sIII", fl[PCMOUT:PCMOUT + 16])
    assert magic == b"AECO", magic
    afe = np.frombuffer(fl[PCMOUT + afe_off:PCMOUT + afe_off + 2 * n], np.int16)
    raw = np.frombuffer(fl[PCMOUT + raw_off:PCMOUT + raw_off + 2 * n], np.int16)
    # Erased flash reads 0xFFFF (= -1): samples the bench never wrote.
    if not a.no_afe:
        wavfile.write(str(out) + "_afe.wav", 16000, afe)
    wavfile.write(str(out) + "_raw.wav", 16000, raw)
    wavfile.write(str(out) + "_in16k.wav", 16000, pcm)
    for line in log.splitlines():
        if re.search(r"RAW_AEC|AFE_DONE|aec_filter_length|feed chunk|free|pipeline|AEC", line):
            print(line.strip())


if __name__ == "__main__":
    main()
