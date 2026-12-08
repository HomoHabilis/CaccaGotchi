#!/usr/bin/env python3
"""Estimate the board's current draw from POWER lines (dev power trace).

  tools/dev/power_model.py out/capture/power_idle.log [--mah 1000]

The firmware measures *where the time goes* (light sleep, slow CPU, fast CPU,
what is switched on). This script turns that into milliamps with the figures
below. They are typical values (ESP32-S3 datasheet ranges and estimates for
the board's other chips), not measurements of this board: expect the absolute
result to be off by +-30%, but comparisons between two firmware versions on
the same scenario are meaningful, because they use the same figures.
Edit the numbers if you measure better ones (USB power meter, PPK2...).
"""
import argparse
import re
from collections import OrderedDict

# --- ESP32-S3 + board, typical @3.3-3.7 V (mA) ---------------------------------
I_LIGHT_SLEEP = 1.5      # chip ~0.25 mA + PSRAM retention, LDO, codec standby, panel
I_CPU = {                 # awake, CPU mostly waiting for interrupts (modem off)
    40: 15.0,
    80: 24.0,
    160: 34.0,
    240: 45.0,
}
I_CPU_BUSY_EXTRA = 15.0  # extra when the CPU is really computing (not used yet)
I_WIFI = {                # average added by the radio while connected
    "none": 65.0,         # receiver always on
    "min": 18.0,          # wakes for every beacon (DTIM 1, ~100 ms)
    "max": 6.0,           # wakes every listen interval
    "?": 18.0,
}
I_MIC = 6.0              # ES8311 ADC + I2S clocks running (wake word listening)
I_DAC = 3.0              # ES8311 DAC + I2S TX running (output enabled)
I_AMP_IDLE = 5.0         # speaker amplifier switched on, silent (quiescent)
I_AMP_PLAYING = 20.0     # extra while it plays speech (volume dependent)
I_EPD_REFRESH = 5.0      # e-paper controller during a refresh (BUSY high)

LINE = re.compile(r"POWER(?:_KEPT)? (span_ms=.*)")


def parse(path):
    rows = []
    seen = set()  # live lines and the same lines dumped again from RAM
    for line in open(path, errors="replace"):
        m = LINE.search(line)
        if not m or m[1].strip() in seen:
            continue
        seen.add(m[1].strip())
        f = dict(kv.split("=", 1) for kv in m[1].split() if "=" in kv)
        rows.append(f)
    return rows


def cpu_ma(mhz):
    mhz = int(mhz)
    best = min(I_CPU, key=lambda k: abs(k - mhz))
    return I_CPU[best]


def estimate(f):
    span = int(f["span_ms"])
    sleep = int(f["sleep_pm"]) / 1000
    slow = int(f["apb_min_pm"]) / 1000 + int(f["apb_max_pm"]) / 1000
    fast = int(f["cpu_max_pm"]) / 1000
    awake = max(0.0, 1 - sleep)
    parts = OrderedDict()
    parts["sleep"] = sleep * I_LIGHT_SLEEP
    parts["cpu slow"] = slow * cpu_ma(f["min_mhz"])
    parts["cpu fast"] = fast * cpu_ma(f["max_mhz"])
    # The radio's own sleep follows the power-save mode; when the chip
    # light-sleeps the modem is asleep too, so scale by awake time only for
    # "none" (receiver always on keeps the chip from sleeping anyway).
    parts["wifi"] = I_WIFI.get(f.get("wifi_ps", "?"), 18.0)
    parts["mic"] = I_MIC if f.get("mic") == "1" else 0.0
    parts["dac"] = I_DAC if f.get("spk") == "1" else 0.0
    amp_on = f.get("amp", f.get("spk")) == "1"
    parts["amp"] = (I_AMP_IDLE + (I_AMP_PLAYING if f.get("state") == "speaking" else 0.0)) if amp_on else 0.0
    parts["e-paper"] = I_EPD_REFRESH * int(f.get("epd_busy_ms", 0)) / max(span, 1)
    return parts


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("logs", nargs="+")
    ap.add_argument("--mah", type=float, default=1000, help="battery capacity for the runtime estimate")
    ap.add_argument("--skip", type=int, default=1, help="ignore the first N lines of each log (boot)")
    a = ap.parse_args()
    for path in a.logs:
        rows = parse(path)[a.skip:]
        if not rows:
            print(f"{path}: no POWER lines")
            continue
        groups = OrderedDict()
        for f in rows:
            key = f"state={f['state']} wake_word={f['wake_word']} wifi_ps={f.get('wifi_ps')}"
            groups.setdefault(key, []).append(f)
        print(f"== {path}  ({len(rows)} periods)")
        for key, fs in groups.items():
            n = len(fs)
            tot = OrderedDict()
            for f in fs:
                for k, v in estimate(f).items():
                    tot[k] = tot.get(k, 0) + v / n
            ma = sum(tot.values())
            avg = lambda k: sum(int(f[k]) for f in fs) / n
            refreshes = sum(int(f["epd_n"]) for f in fs) / max(1, sum(int(f["span_ms"]) for f in fs)) * 60000
            print(f"  {key}: {n} x {int(fs[0]['span_ms']) // 1000} s")
            print(f"    time: light sleep {avg('sleep_pm') / 10:.1f}%  slow CPU {(avg('apb_min_pm') + avg('apb_max_pm')) / 10:.1f}% "
                  f"({fs[0]['min_mhz']} MHz)  fast CPU {avg('cpu_max_pm') / 10:.1f}% ({fs[0]['max_mhz']} MHz)  "
                  f"sleeps/s {avg('sleeps') / (int(fs[0]['span_ms']) / 1000):.1f}  rejected/s {avg('rejects') / (int(fs[0]['span_ms']) / 1000):.1f}  "
                  f"e-paper refreshes/min {refreshes:.1f}")
            print(f"    estimate: {ma:.1f} mA  (" + ", ".join(f"{k} {v:.1f}" for k, v in tot.items() if v >= 0.05) +
                  f")  -> {a.mah / ma:.0f} h on {a.mah:.0f} mAh")


if __name__ == "__main__":
    main()
