#!/usr/bin/env python3
"""Read-only check: is the battery test's log area free on this board?

The battery test keeps its records in the last 64 KB of the OTA app slot the
board does not boot (firmware/main/dev/battery_test.cc) and erases them when
a test is armed. That space must lie past the end of the app stored in that
slot (the previous firmware, kept for rollback). This reads the partition
table, otadata and the stored app's image header from the board (nothing is
written), and prints where that app ends against the log area, plus how long
a test can record.

  tools/battery/check_log_area.py [--port /dev/cu.usbmodem...]
"""
import argparse
import glob
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "dev"))
import flash_app  # noqa: E402  (partition table / otadata helpers, read-only use)

LOG_BYTES = 64 * 1024
RECORD = 16
FINE_MIN, FINE_S, PERIOD_S = 360, 60, 300  # battery_test.cc kFineMinutes, kFinePeriodS, default --period


def image_end(port, off, slot_size):
    """Bytes used by the ESP app image at off (0 if none), from its headers."""
    head = flash_app.read(port, off, 24)
    if head[0] != 0xE9:
        return 0
    n_seg = head[1]
    hash_appended = head[23] == 1
    pos = 24
    for _ in range(n_seg):
        _, length = struct.unpack("<II", flash_app.read(port, off + pos, 8))
        pos += 8 + length
        if pos > slot_size:
            return slot_size  # not a sane image: treat the slot as used
    pos += 16 - (pos % 16)  # checksum byte, padded to 16
    if hash_appended:
        pos += 32
    return pos


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", default=os.environ.get("ESPPORT") or next(iter(glob.glob("/dev/cu.usbmodem*")), None))
    a = ap.parse_args()
    if not a.port:
        sys.exit("board not found (/dev/cu.usbmodem*)")
    flash_app.wait_for_board(a.port)
    parts = flash_app.partitions(flash_app.read(a.port, 0x8000, 0xC00))
    slots = sorted((p for p in parts.items() if p[1][0] == 0 and 0x10 <= p[1][1] < 0x20), key=lambda p: p[1][1])
    _, _, ota_off, ota_size = parts["otadata"]
    boot = flash_app.boot_slot(flash_app.read(a.port, ota_off, ota_size), len(slots))
    spare = (boot + 1) % len(slots)
    label, (_, _, off, size) = slots[spare]
    used = image_end(a.port, off, size)
    log_off = size - LOG_BYTES
    print(f"board boots {slots[boot][0]}; the log goes in {label} @ {off:#x}, bytes {log_off:#x}-{size:#x} of {size:#x}")
    print(f"app stored in {label}: {used} bytes ({used / size:.0%} of the slot)" if used else
          f"{label} holds no app image")
    free = log_off - used
    print(f"room between that app and the log area: {free} bytes -> {'OK' if free >= 0 else 'OVERLAP: do not arm'}")
    built = os.path.join(flash_app.ROOT, "firmware", "build", "xiaozhi.bin")
    if os.path.exists(built):
        b = os.path.getsize(built)
        print(f"this build (goes in {slots[boot][0]}, and in {label} after a later OTA): {b} bytes, "
              f"{log_off - b} bytes below the log area")
    n = LOG_BYTES // RECORD
    fine = FINE_MIN * 60 // FINE_S
    print(f"capacity: {n} records of {RECORD} bytes. 24 h = {fine + (24 * 60 - FINE_MIN) * 60 // PERIOD_S} records "
          f"({(fine + (24 * 60 - FINE_MIN) * 60 // PERIOD_S) * RECORD} bytes); full after "
          f"{(FINE_MIN + (n - fine) * PERIOD_S / 60) / 60:.0f} h")
    flash_app.esptool(a.port, "--after", "hard-reset", "read-mac", capture=True)  # restart the board


if __name__ == "__main__":
    main()
