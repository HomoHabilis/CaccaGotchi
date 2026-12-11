#!/usr/bin/env python3
"""Flash the app (and assets), keeping Wi-Fi, the pet and the OTA state.

`idf.py flash` also rewrites otadata (boot slot) and the assets partition.
This script instead:
  1. backs up the whole flash once per board per day (unless --no-backup),
     to ~/caccagotchi-backups/ (outside the repo: it holds the Wi-Fi password);
  2. reads the partition table and otadata from the board;
  3. writes build/xiaozhi.bin into the app slot the board boots now,
     and build/generated_assets.bin into the assets partition (wake word
     model, fonts; they go with the app);
  4. resets the board.
NVS (Wi-Fi, pet state) and otadata are never written.

  tools/dev/flash_app.py               # flash app + assets
  tools/dev/flash_app.py --no-assets   # app only
  tools/dev/flash_app.py --backup-only
  tools/dev/flash_app.py --restore ~/caccagotchi-backups/<file>.bin   # put everything back
"""
import argparse
import datetime
import glob
import importlib.util
import os
import struct
import subprocess
import sys
import tempfile
import time
import zlib

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
BACKUPS = os.path.expanduser("~/caccagotchi-backups")


def esptool(port, *args, capture=False):
    cmd = [sys.executable, "-m", "esptool", "--chip", "esp32s3", "-p", port, "-b", "921600", *args]
    print("+", " ".join(cmd[1:]))
    res = subprocess.run(cmd, capture_output=capture, text=True)
    if res.returncode:
        if capture:
            print(res.stdout, res.stderr)
        sys.exit(f"esptool failed ({res.returncode})")
    return res.stdout if capture else ""


def read(port, offset, size, keep_running=True):
    with tempfile.NamedTemporaryFile(delete=False) as f:
        path = f.name
    after = ["--after", "no-reset"] if keep_running else []
    esptool(port, *after, "read-flash", hex(offset), hex(size), path, capture=True)
    data = open(path, "rb").read()
    os.unlink(path)
    return data


def partitions(table):
    out = {}
    for i in range(0, len(table), 32):
        e = table[i:i + 32]
        magic, ptype, sub, off, size = struct.unpack("<HBBII", e[:12])
        if magic != 0x50AA:
            break
        label = e[12:28].split(b"\0")[0].decode()
        out[label] = (ptype, sub, off, size)
    return out


def boot_slot(otadata, n_slots):
    """Which ota_N the bootloader picks (same rule as ESP-IDF's bootloader)."""
    best = None
    for i in range(2):
        e = otadata[i * 0x1000:i * 0x1000 + 32]
        seq, = struct.unpack("<I", e[:4])
        state, crc = struct.unpack("<II", e[24:32])
        if seq in (0, 0xFFFFFFFF):
            continue
        if crc != zlib.crc32(e[:4], 0xFFFFFFFF):
            # Don't guess: a wrong slot would boot the other (older) app.
            sys.exit(f"otadata entry {i} (seq {seq}) fails its CRC; not flashing. Raw: {e.hex()}")
        if state in (3, 4):  # INVALID, ABORTED
            continue
        if best is None or seq > best:
            best = seq
    return 0 if best is None else (best - 1) % n_slots


def wait_for_board(port, seconds=90):
    """First contact. The board may be in light sleep (wake word off, night,
    auto listening doze) with its USB port gone: it wakes at least every 20 s
    for the screen, so keep trying instead of failing. Once esptool reaches
    it, the chip stays in its ROM bootloader, which never sleeps."""
    deadline = time.time() + seconds
    while True:
        if os.path.exists(port):
            cmd = [sys.executable, "-m", "esptool", "--chip", "esp32s3", "-p", port, "-b", "921600",
                   "--connect-attempts", "2", "--after", "no-reset", "read-mac"]
            res = subprocess.run(cmd, capture_output=True, text=True)
            if res.returncode == 0:
                return res.stdout
        if time.time() > deadline:
            sys.exit(f"board not answering on {port} for {seconds} s. Unplug and plug it back in.")
        print("board not answering (asleep?), retrying...")
        time.sleep(3)


def mac(port):
    out = wait_for_board(port)
    print("+ board reached")
    for l in out.splitlines():
        if l.strip().startswith("MAC:"):
            return l.split("MAC:")[1].strip().replace(":", "")
    return "unknown"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", default=os.environ.get("ESPPORT") or next(iter(glob.glob("/dev/cu.usbmodem*")), None))
    ap.add_argument("--app", default=os.path.join(ROOT, "firmware", "build", "xiaozhi.bin"))
    ap.add_argument("--assets", default=os.path.join(ROOT, "firmware", "build", "generated_assets.bin"))
    ap.add_argument("--no-assets", action="store_true", help="keep the board's assets partition")
    ap.add_argument("--no-backup", action="store_true")
    ap.add_argument("--backup-only", action="store_true")
    ap.add_argument("--restore", metavar="BACKUP.bin", help="write a full backup back (everything, as it was)")
    a = ap.parse_args()
    # CaccaGotchi: run directly, this is the system Python, which has no esptool; every
    # attempt then fails and the wait below reads like a sleeping board. Say so at once.
    if importlib.util.find_spec("esptool") is None:
        sys.exit(f"esptool is not installed for {sys.executable}. "
                 "Run `. tools/dev/env.sh` first (loads ESP-IDF and its Python), then this again.")
    for _ in range(30):  # a sleeping board's port comes and goes
        if a.port:
            break
        print("board not found (/dev/cu.usbmodem*), waiting...")
        time.sleep(3)
        a.port = next(iter(glob.glob("/dev/cu.usbmodem*")), None)
    if not a.port:
        sys.exit("board not found (/dev/cu.usbmodem*). Plug it in.")

    if a.restore:
        size = os.path.getsize(a.restore)
        if size not in (4 << 20, 8 << 20):
            sys.exit(f"{a.restore}: {size} bytes, not a full 4/8 MB backup")
        wait_for_board(a.port)
        esptool(a.port, "write-flash", "0x0", a.restore)
        return

    board = mac(a.port)
    os.makedirs(BACKUPS, mode=0o700, exist_ok=True)
    today = datetime.date.today().isoformat()
    if not a.no_backup:
        existing = glob.glob(os.path.join(BACKUPS, f"flash-{board}-{today}*.bin"))
        if existing:
            print(f"backup from today already there: {existing[0]}")
        else:
            out = os.path.join(BACKUPS, f"flash-{board}-{today}-{datetime.datetime.now():%H%M%S}.bin")
            print(f"backing up the whole flash to {out} (about a minute)...")
            esptool(a.port, "--after", "no-reset", "read-flash", "0x0", "ALL", out)
            os.chmod(out, 0o600)
            print(f"backup: {out}  ({os.path.getsize(out) >> 20} MB)")
    if a.backup_only:
        esptool(a.port, "--after", "hard-reset", "read-mac", capture=True)
        return

    parts = partitions(read(a.port, 0x8000, 0xC00))
    slots = sorted((p for p in parts.items() if p[1][0] == 0 and 0x10 <= p[1][1] < 0x20), key=lambda p: p[1][1])
    if not slots or "otadata" not in parts:
        sys.exit(f"unexpected partition table on the board: {parts}")
    _, _, ota_off, ota_size = parts["otadata"]
    slot = boot_slot(read(a.port, ota_off, ota_size), len(slots))
    label, (_, _, off, size) = slots[slot]
    app_size = os.path.getsize(a.app)
    print(f"board boots {label} @ {off:#x} ({size >> 10} KB); app is {app_size >> 10} KB")
    if app_size > size:
        sys.exit("app doesn't fit in the slot")
    writes = [(off, a.app, app_size)]
    if not a.no_assets:
        if "assets" not in parts:
            sys.exit("no assets partition on the board; use --no-assets")
        as_off, as_size = parts["assets"][2], parts["assets"][3]
        if not os.path.exists(a.assets):
            sys.exit(f"{a.assets} missing (build first) or use --no-assets")
        if os.path.getsize(a.assets) > as_size:
            sys.exit("assets don't fit in the assets partition")
        writes.append((as_off, a.assets, os.path.getsize(a.assets)))
    # Never touch NVS (Wi-Fi, pet) or otadata.
    for w_off, w_path, w_size in writes:
        for keep in ("nvs", "otadata"):
            if keep in parts:
                k = parts[keep]
                if not (w_off + w_size <= k[2] or w_off >= k[2] + k[3]):
                    sys.exit(f"{w_path} would overlap {keep}; not flashing")
    args = []
    for w_off, w_path, _ in writes:
        args += [hex(w_off), w_path]
    esptool(a.port, "--after", "hard-reset", "write-flash", *args)
    what = "app" + ("" if a.no_assets else " + assets")
    print(f"flashed {what} ({label}); NVS (Wi-Fi, pet) and otadata untouched")


if __name__ == "__main__":
    main()
