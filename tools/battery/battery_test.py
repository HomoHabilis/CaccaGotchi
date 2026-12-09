#!/usr/bin/env python3
"""Battery test: how fast, and how long, the board runs on its battery.

  tools/battery/battery_test.py run [--profile rest] [--note "what changed"]
      builds and flashes the battery-test firmware (tools/dev/build.sh --battery),
      arms the test and exits. Leave the board plugged in until the top bar's
      battery icon is full (charging text gone), then unplug: the test starts
      on its own and the board records until it is plugged back in (or the
      battery reaches the cutoff, where it powers off). No script, no Mac needed.
  tools/battery/battery_test.py collect
      board plugged back in: ends the test, reads the log over USB, writes the
      report. 4 hours unplugged are enough to compare two builds; longer adds
      the long-run figures, and the battery life if it reached the cutoff.
  tools/battery/battery_test.py watch      optional: follow a run live over Wi-Fi
  tools/battery/battery_test.py report [RUN] [--minutes N]   redo a run's report
  tools/battery/battery_test.py list       every saved run, by profile

Results go to tools/battery/runs/ (one CSV per run) and tools/battery/results.csv
(one line per run); commit them so the next optimisation is compared against
them. See tools/battery/README.md.

Run with the ESP-IDF Python (". tools/dev/env.sh") for pyserial.
"""
import argparse
import csv
import datetime
import glob
import json
import math
import os
import re
import socket
import subprocess
import sys
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
HERE = os.path.join(ROOT, "tools", "battery")
WORK = os.path.join(ROOT, "out", "battery")  # raw logs (not committed)
RUNS = os.path.join(HERE, "runs")
RESULTS = os.path.join(HERE, "results.csv")
UDP_PORT = 5556
FLAGS = {"wake": 1, "wifi": 2, "usb": 4, "boot": 8, "night": 16, "start": 32, "end": 64}
QUICK_MIN = 240  # the drain rate is measured over the first 4 hours (README: precision)
CAPACITY_MAH = 250  # this board's cell (README: This board)
LISTEN_MA = 56      # listening for the wake word, measured (listen + talk runs, 2026-12-09)
RESULT_FIELDS = ["run", "date", "profile", "series", "commit", "note", "started_full", "end", "hours",
                 "mv_per_h", "slope_se", "vs_prev", "window_mv", "quick_min",
                 "avg_ma", "talk_ma", "start_mv", "end_mv", "mv_6h", "mv_12h", "mv_24h", "projected_h",
                 "busy_pct", "listen_pct", "rest_pct", "wifi_pct", "wakeups", "awake_min", "talk_min",
                 "buttons", "talks", "reboots",
                 "doze_min", "cutoff_mv", "fw", "elf"]


# ------------------------------------------------------------------ parsing
def kv(line):
    return dict(re.findall(r"(\w+)=(\S+)", line))


class Run:
    """Records and header of one run, merged from every source (dedup by index)."""

    def __init__(self, run_id):
        self.id = str(run_id)
        self.dir = os.path.join(WORK, self.id)
        os.makedirs(self.dir, exist_ok=True)
        self.header = {}
        self.records = {}
        self.meta = {}
        p = os.path.join(self.dir, "meta.json")
        if os.path.exists(p):
            self.meta = json.load(open(p))
        for name in ("udp.log", "usb.log"):
            p = os.path.join(self.dir, name)
            if os.path.exists(p):
                for l in open(p, errors="replace"):
                    self.feed(l)

    def save_meta(self):
        json.dump(self.meta, open(os.path.join(self.dir, "meta.json"), "w"), indent=1)

    def feed(self, line):
        """Returns 'record', 'header' or None."""
        i = line.find("BTH ")
        if i >= 0:
            h = kv(line[i:])
            if h.get("run") == self.id:
                self.header = h
                return "header"
            return None
        i = line.find("BT run=")
        if i >= 0:
            r = kv(line[i:])
            if r.get("run") != self.id:
                return None
            rec = {k: int(v) for k, v in r.items() if k != "run"}
            new = rec["i"] not in self.records
            self.records[rec["i"]] = rec
            return "record" if new else None
        return None

    def sorted(self):
        return [self.records[i] for i in sorted(self.records)]

    def done(self):
        n = int(self.header.get("n", -1))
        return self.header.get("state") == "done" and len(self.records) >= n > 0


def latest_run():
    runs = sorted(glob.glob(os.path.join(WORK, "*", "meta.json")))
    if not runs:
        sys.exit("no run in out/battery/ yet: start one with `run`")
    return os.path.basename(os.path.dirname(runs[-1]))


# ------------------------------------------------------------------ serial
def open_port(port=None, wait_s=120):
    import serial  # ESP-IDF Python
    t0 = time.time()
    while True:
        port = port or next(iter(glob.glob("/dev/cu.usbmodem*")), None)
        if port:
            try:
                ser = serial.Serial()
                ser.port, ser.baudrate, ser.timeout = port, 115200, 0.2
                ser.write_timeout = 1
                ser.open()  # lines untouched, then RTS before DTR: no reset (see epd_capture.py)
                ser.rts = False
                ser.dtr = False
                return ser
            except Exception:
                port = None
        if time.time() - t0 > wait_s:
            sys.exit("board not found on USB (/dev/cu.usbmodem*): plug it in")
        time.sleep(2)


def command(ser, cmd, until, timeout=15, log=None):
    """Sends a console command, returns the lines read until `until` matches one."""
    ser.reset_input_buffer()
    ser.write((cmd + "\n").encode())
    lines, buf, t0 = [], b"", time.time()
    while time.time() - t0 < timeout:
        buf += ser.read(4096)
        *ls, buf = buf.split(b"\n")
        for l in ls:
            l = l.decode("utf-8", "replace").rstrip("\r")
            lines.append(l)
            if log:
                log.write(l + "\n")
            if re.search(until, l):
                return lines
    return lines


def status(ser):
    for l in command(ser, "battest status", r"BTH |unknown command"):
        if "BTH " in l:
            return kv(l[l.find("BTH "):])
        if "unknown command" in l:
            return None
    return None


def local_ip():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("10.255.255.255", 1))  # no packet is sent: picks the LAN interface
        return s.getsockname()[0]
    finally:
        s.close()


def notify(text):
    print(f"\a\n*** {text} ***\n", flush=True)
    subprocess.run(["osascript", "-e", f'display notification "{text}" with title "CaccaGotchi battery test"'],
                   capture_output=True)
    subprocess.run(["say", text], capture_output=True)


def git(*args):
    return subprocess.run(["git", "-C", ROOT, *args], capture_output=True, text=True).stdout.strip()


# ------------------------------------------------------------------ run
def cmd_run(a):
    os.makedirs(WORK, exist_ok=True)
    if not a.no_flash:
        info = {"commit": git("rev-parse", "--short", "HEAD"), "dirty": bool(git("status", "--porcelain", "firmware", "pet"))}
        subprocess.run([os.path.join(ROOT, "tools", "dev", "build.sh"), "--battery"], check=True)
        # the log lives in the last 64 KB of the other 3 MB app slot: the app must stay below it
        app = os.path.getsize(os.path.join(ROOT, "firmware", "build", "xiaozhi.bin"))
        if app > 0x2F0000 - 0x10000:
            sys.exit(f"app is {app} bytes: it would reach the battery log area (move it in battery_test.cc)")
        subprocess.run([sys.executable, os.path.join(ROOT, "tools", "dev", "flash_app.py"), "--no-assets"], check=True)
        json.dump(info, open(os.path.join(WORK, "last_flash.json"), "w"))
        time.sleep(8)  # boot
    flash = json.load(open(os.path.join(WORK, "last_flash.json"))) if os.path.exists(os.path.join(WORK, "last_flash.json")) else {}
    ser = open_port(a.port)
    h = None
    for _ in range(10):
        h = status(ser)
        if h:
            break
        time.sleep(3)
    if not h:
        sys.exit("the board does not answer `battest`: flash the battery-test build (drop --no-flash)")
    if h.get("state") == "running":
        sys.exit("a test is running on the board: `collect` it first")
    run_id = int(time.time())
    # The board only sends records over Wi-Fi (live, and the whole log at the
    # end) when someone listens: with --watch. Otherwise it gets no address
    # and sends nothing, as a board in normal use.
    ip, port = (local_ip(), a.udp_port) if a.watch else ("0.0.0.0", 0)
    run = Run(run_id)
    run.meta = {"run": run.id, "profile": a.profile, "series": a.series, "cutoff_mv": a.cutoff, "period_s": a.period, "note": a.note,
                "commit": flash.get("commit", git("rev-parse", "--short", "HEAD")), "dirty": flash.get("dirty"),
                "armed": datetime.datetime.now().isoformat(timespec="seconds"),
                "fw": h.get("fw"), "elf": h.get("elf"), "host": f"{ip}:{port}"}
    run.save_meta()
    usb = open(os.path.join(run.dir, "usb.log"), "a")
    lines = command(ser, f"battest arm {a.profile} {a.cutoff} 0 {a.period} {run_id} {ip} {port}",
                    r"armed|usage:", timeout=30, log=usb)
    if not any("armed" in l for l in lines):
        sys.exit("arming failed:\n" + "\n".join(lines[-5:]))
    print(f"""
run {run_id} armed (profile {a.profile}).

  1. Leave the board plugged in until the battery icon in its top bar is full
     (the "Charging NN%" text gives way to the pet's name again).
  2. Unplug it: the test starts on its own. Nothing needs to run on the Mac.
  3. At least 4 hours later (longer is fine: it keeps recording), plug it back
     in and run:  tools/battery/battery_test.py collect
""")
    if a.watch:
        while True:  # the port vanishes once unplugged
            try:
                if not ser.read(1024) and not os.path.exists(ser.port):
                    break
            except Exception:
                break
        follow(run, a.udp_port)


def caffeinate():
    # keep the Mac awake (not the display) for as long as this script runs
    subprocess.Popen(["caffeinate", "-i", "-w", str(os.getpid())])


def follow(run, port):
    caffeinate()
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("0.0.0.0", port))
    sock.settimeout(60)
    log = open(os.path.join(run.dir, "udp.log"), "a")
    print(f"listening on UDP {port} (allow incoming connections for Python if macOS asks). Ctrl+C to stop;"
          f" `watch` resumes, `collect` reads the log over USB afterwards.")
    done_at = None
    try:
        while not run.done():
            if run.header.get("state") == "done":
                done_at = done_at or time.time()
                if time.time() - done_at > 300:  # the board is off: some packets were lost
                    missing = int(run.header.get("n", 0)) - len(run.records)
                    print(f"{missing} records never arrived: plug the board in and run `collect` for all of them.")
                    break
            try:
                data, _ = sock.recvfrom(2048)
            except socket.timeout:
                continue
            line = data.decode("utf-8", "replace").strip()
            log.write(line + "\n")
            log.flush()
            if run.feed(line) == "record":
                r = run.records[max(run.records)]
                print(f"  {datetime.datetime.now():%m-%d %H:%M}  t={r['t'] / 3600:6.2f} h  {r['mv']} mV"
                      f"  ({len(run.records)} records)", flush=True)
    except KeyboardInterrupt:
        print("\nstopped following; the board keeps recording.")
        return
    notify(f"Battery test over: {run.header.get('end')}")
    report(run)


def cmd_watch(a):
    run = Run(a.run or latest_run())
    port = int(run.meta.get("host", f":{UDP_PORT}").split(":")[1])
    if not port:
        sys.exit("this run was armed without --watch: the board sends nothing over Wi-Fi; `collect` it over USB")
    follow(run, port)


def relabel(run, a):
    if getattr(a, "started_full", False):
        run.meta["started_full"] = "1"
        run.save_meta()
    if a.series is not None or a.note is not None:
        if a.series is not None:
            run.meta["series"] = a.series
        if a.note is not None:
            run.meta["note"] = a.note
        run.save_meta()


def cmd_collect(a):
    run = Run(a.run or latest_run())
    relabel(run, a)
    ser = open_port(a.port)
    usb = open(os.path.join(run.dir, "usb.log"), "a")
    h = status(ser)
    if not h:
        sys.exit("the board does not answer `battest` (not the battery-test build?)")
    if h.get("state") == "armed":
        sys.exit("the test never started: the board was not unplugged since `run`")
    if h.get("state") == "running":
        command(ser, "battest end", r"battery test over", timeout=30, log=usb)
    lines = command(ser, "battest dump", r"BTEND", timeout=120, log=usb)
    for l in lines:
        run.feed(l)
    if run.header.get("run") != run.id:
        sys.exit(f"the board holds another run ({lines[0] if lines else 'nothing'}), not {run.id}")
    print(f"{len(run.records)} records read over USB (state {run.header.get('state')}).")
    report(run, a.minutes, a.dry)


# ------------------------------------------------------------------ report
# The firmware's battery % curve (waveshare-s3-epaper-1.54.cc, kCellCurve):
# this board's cell, measured by the listen run of 2026-12-09. 0% = 3.5 V.
CELL_CURVE = [(4050, 100), (4025, 99), (4000, 97), (3975, 93), (3950, 90), (3925, 77), (3900, 72),
              (3875, 67), (3850, 63), (3825, 55), (3800, 44), (3775, 34), (3750, 26), (3725, 21),
              (3700, 18), (3675, 14), (3650, 11), (3625, 9), (3600, 7), (3575, 5), (3550, 3),
              (3525, 1), (3500, 0)]


def pct(mv):
    """% of the charge left at mv, as the firmware computes it."""
    if mv >= CELL_CURVE[0][0]:
        return 100.0
    for (v0, p0), (v1, p1) in zip(CELL_CURVE[1:], CELL_CURVE):
        if mv >= v0:
            return p0 + (p1 - p0) * (mv - v0) / (v1 - v0)
    return 0.0


def mv_at(recs, hours):
    for a, b in zip(recs, recs[1:]):
        if a["t"] <= hours * 3600 <= b["t"]:
            f = (hours * 3600 - a["t"]) / max(1, b["t"] - a["t"])
            return round(a["mv"] + f * (b["mv"] - a["mv"]))
    return ""


def fit(pts, t0):
    """Least squares line: slope (mV/h), its standard error, value at t0.

    The error is widened for correlated residuals (the voltage sags and
    recovers with each wake-up, so neighbouring samples are not independent):
    x sqrt((1+r)/(1-r)), r = lag-1 autocorrelation of the residuals."""
    n = len(pts)
    if n < 3:
        return 0.0, "", ""
    mx = sum(p[0] for p in pts) / n
    my = sum(p[1] for p in pts) / n
    sxx = sum((p[0] - mx) ** 2 for p in pts)
    if sxx == 0:
        return 0.0, "", ""
    slope = sum((p[0] - mx) * (p[1] - my) for p in pts) / sxx
    res = [p[1] - (my + slope * (p[0] - mx)) for p in pts]
    var = sum(e * e for e in res) / (n - 2)
    se = (var / sxx) ** 0.5
    den = sum(e * e for e in res)
    rho = sum(a * b for a, b in zip(res, res[1:])) / den if den else 0
    rho = max(0.0, min(0.95, rho))
    se *= ((1 + rho) / (1 - rho)) ** 0.5
    return round(slope, 2), round(se, 2), round(my + slope * (t0 - mx))


def solve3(m, v):
    """3x3 linear system (Cramer), None if singular."""
    def det(a):
        return (a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0])
                + a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]))
    d = det(m)
    if abs(d) < 1e-12:
        return None, None
    out = []
    for k in range(3):
        mk = [[v[i] if j == k else m[i][j] for j in range(3)] for i in range(3)]
        out.append(det(mk) / d)
    return out, d


def fit_relax(pts, t0):
    """Line plus the cell settling after the charger: mv = a + b*t + c*exp(-t/tau).

    A cell just off the charger loses tens of mV in its first hour whatever
    the load; a straight line over that would mistake it for drain. tau is
    searched (5-90 min); for each, a, b, c are a linear least squares fit.
    Returns slope b (mV/h), its standard error (widened for correlated
    residuals, as fit()), and the line's value at t0."""
    n = len(pts)
    if n < 10:
        return fit(pts, t0)
    best = None
    fits = []  # (sse, slope) for every tau
    for tau in [x / 60 for x in range(4, 121, 2)]:
        rows = [(1.0, t, math.exp(-t / tau)) for t, _ in pts]
        m = [[sum(r[i] * r[j] for r in rows) for j in range(3)] for i in range(3)]
        v = [sum(r[i] * y for r, (_, y) in zip(rows, pts)) for i in range(3)]
        sol, _ = solve3(m, v)
        if sol is None:
            continue
        res = [y - (sol[0] + sol[1] * r[1] + sol[2] * r[2]) for r, (_, y) in zip(rows, pts)]
        sse = sum(e * e for e in res)
        fits.append((sse, sol[1]))
        if best is None or sse < best[0]:
            best = (sse, sol, m, res)
    if best is None:
        return fit(pts, t0)
    sse, sol, m, res = best
    var = sse / (n - 3)
    # variance of b: var * (M^-1)[1][1] = var * cofactor / det
    cof = m[0][0] * m[2][2] - m[0][2] * m[2][0]
    _, d = solve3(m, [0, 0, 0])
    se = (var * cof / d) ** 0.5 if d else 0
    rho = sum(a * b for a, b in zip(res, res[1:])) / sse if sse else 0
    rho = max(0.0, min(0.95, rho))
    inflate = ((1 + rho) / (1 - rho)) ** 0.5
    se *= inflate
    # tau itself is uncertain: the slopes of every tau that fits within one
    # standard deviation (sse within var * inflate^2 of the best) count too
    near = [b for e, b in fits if e <= sse + var * inflate ** 2]
    se_tau = (max(near) - min(near)) / 2 if near else 0
    se = (se ** 2 + se_tau ** 2) ** 0.5
    return round(sol[1], 2), round(se, 2), round(sol[0] + sol[1] * t0)


def series(r):
    """Runs compared with each other: same series (the profile, unless the run
    was labelled with --series, e.g. "light-use" for a run with real use)."""
    return r.get("series") or r["profile"]


def vs_prev(s, rows):
    """This run's slope against the previous run of the same series, in %."""
    prev = [r for r in rows if series(r) == series(s) and r["run"] < s["run"] and r.get("mv_per_h") and r.get("slope_se")]
    if not prev or not s["slope_se"]:
        return ""
    p = prev[-1]
    a, ea, b, eb = float(s["mv_per_h"]), float(s["slope_se"]), float(p["mv_per_h"]), float(p["slope_se"])
    if b == 0 or a == 0:
        return ""
    d = a / b - 1
    e = abs(a / b) * ((ea / a) ** 2 + (eb / b) ** 2) ** 0.5
    verdict = "less drain" if d < 0 else "more drain"
    sig = verdict if abs(d) > 2 * e else "no clear change"
    note = ""
    try:
        if abs(int(s["window_mv"]) - int(p["window_mv"])) > 30:
            note = ", different start voltage"
    except (TypeError, ValueError):
        pass
    return f"{d * 100:+.0f}% ±{e * 100:.0f} ({sig}{note})"


def wakeups(body):
    """Times the board was woken after it first dozed: in profile rest, the
    owner (a button keeps it awake for the doze time, a conversation adds
    busy time). Each record says what share of its period was spent awake
    (listening for the wake word) or busy (talking), so short wake-ups between
    two records count too. Episodes under 3 minutes awake (the daily update
    check turns Wi-Fi on for about a minute) are left out.
    Returns (episodes, minutes awake, minutes talking) after the first doze."""
    asleep_at = next((i for i, r in enumerate(body) if r["listen"] + r["busy"] == 0), None)
    if asleep_at is None:  # never dozed (profile listen): only the talking counts
        talk = sum(r["busy"] / 100 * (r["t"] - p_t) / 60 for p_t, r in zip([0] + [b["t"] for b in body], body))
        return 0, 0.0, round(talk, 1)
    n, awake, talk, ep = 0, 0.0, 0.0, 0.0
    for prev, r in zip(body[asleep_at:], body[asleep_at + 1:]):
        dt = (r["t"] - prev["t"]) / 60
        a = (r["listen"] + r["busy"]) / 100 * dt
        talk += r["busy"] / 100 * dt
        if a > 0:
            ep += a
        else:
            if ep >= 3:
                n += 1
                awake += ep
            ep = 0.0
    if ep >= 3:
        n += 1
        awake += ep
    return n, round(awake, 1), round(talk, 1)


def summarize(run, quick_min=QUICK_MIN):
    recs = run.sorted()
    if len(recs) < 3:
        sys.exit("not enough records yet")
    m, h = run.meta, run.header
    # Leave out the record taken at unplugging (charger voltage) and those
    # with USB back (charging again, the end).
    body = [r for r in recs if not r["fl"] & (FLAGS["start"] | FLAGS["usb"])]
    if len(body) < 3:
        sys.exit("not enough records on battery")
    t_end = body[-1]["t"] / 3600
    # Drain rate over the first quick_min minutes, from 10 minutes after
    # unplugging, with the cell's settling fitted out (fit_relax). The same
    # window for every run, so runs of any length compare.
    win = [r for r in body if 600 <= r["t"] <= quick_min * 60]
    slope, se, window_mv = fit_relax([(r["t"] / 3600, r["mv"]) for r in win], 0.75)
    used = pct(body[0]["mv"]) - pct(body[-1]["mv"])
    # Average current from the cell curve: charge used / time. The curve was
    # measured listening (~55 mA); a heavier load (talking) reads lower, so the
    # end point is taken from records mostly listening or resting (busy < 20%).
    calm = [r for r in body if r["busy"] < 20][-5:] or body[-5:]
    end_mv = sorted(r["mv"] for r in calm)[len(calm) // 2]
    end_t = calm[-1]["t"] / 3600
    start_pct = 100.0 if m.get("started_full", h.get("full")) == "1" else pct(body[0]["mv"])
    avg_ma = round((start_pct - pct(end_mv)) / 100 * CAPACITY_MAH / end_t, 1) if end_t > 0.25 else ""
    # The talking current: avg = busy * talk + (1 - busy) * listen (profiles with
    # the wake word always on, i.e. no dozing)
    b = sum(r["busy"] for r in body) / len(body) / 100
    talk_ma = ""
    if avg_ma != "" and h.get("profile", m.get("profile")) in ("listen", "talk") and b > 0.2:
        talk_ma = round((avg_ma - (1 - b) * LISTEN_MA) / b)
    end = h.get("end", "running")
    projected = round(t_end * 100 / used, 1) if used > 2 else ""
    k = len(body)
    wk, awake_min, talk_min = wakeups(body)
    profile = m.get("profile", h.get("profile"))
    series_name = m.get("series", "")
    if not series_name and profile == "rest" and wk:
        series_name = "light-use"  # the pet was used: not a clean rest run
    return {
        "run": run.id, "date": m.get("armed", "")[:10], "profile": m.get("profile", h.get("profile")),
        "series": series_name, "wakeups": wk, "awake_min": awake_min, "talk_min": talk_min,
        "commit": m.get("commit", "") + ("+" if m.get("dirty") else ""), "note": m.get("note", ""),
        "started_full": m.get("started_full", h.get("full", "")), "end": end, "hours": round(t_end, 2),
        "mv_per_h": slope, "slope_se": se, "vs_prev": "", "window_mv": window_mv,
        "avg_ma": avg_ma, "talk_ma": talk_ma,
        "quick_min": min(quick_min, round(win[-1]["t"] / 60)) if win else 0,
        "start_mv": body[0]["mv"], "end_mv": body[-1]["mv"],
        "mv_6h": mv_at(body, 6), "mv_12h": mv_at(body, 12), "mv_24h": mv_at(body, 24),
        "projected_h": round(t_end, 2) if end == "cutoff" else projected,
        "busy_pct": round(sum(r["busy"] for r in body) / k, 1),
        "listen_pct": round(sum(r["listen"] for r in body) / k, 1),
        "rest_pct": round(100 - sum(r["busy"] + r["listen"] for r in body) / k, 1),
        "wifi_pct": round(100 * sum(1 for r in body if r["fl"] & FLAGS["wifi"]) / k, 1),
        "buttons": sum(r["ev"] & 15 for r in recs), "talks": sum(r["ev"] >> 4 for r in recs),
        "reboots": sum(1 for r in recs if r["fl"] & FLAGS["boot"]),
        "doze_min": h.get("doze", ""), "cutoff_mv": m.get("cutoff_mv", h.get("cutoff")),
        "fw": m.get("fw", h.get("fw")), "elf": m.get("elf", h.get("elf")),
    }


def storage(run):
    """What the log really holds, and where that leads (64 KB of 16-byte records)."""
    recs = run.sorted()
    if len(recs) < 2:
        return
    cap = 64 * 1024 // 16
    first = [r for r in recs if r["t"] <= 6 * 3600]
    per_min_fine = (len(first) - 1) / max(1, first[-1]["t"] / 60)
    later = [r for r in recs if r["t"] > 6 * 3600]
    per_min_late = (len(later) - 1) / max(1, (later[-1]["t"] - later[0]["t"]) / 60) if len(later) > 2 else 1 / 5
    day = per_min_fine * 360 + per_min_late * (24 * 60 - 360)
    full_h = (360 + (cap - per_min_fine * 360) / per_min_late) / 60
    print(f"\nstorage: {len(recs)} records ({len(recs) * 16} bytes, {len(recs) / cap:.1%} of the log) "
          f"over {recs[-1]['t'] / 60:.0f} min; {per_min_fine:.2f} records/min in the first 6 h "
          f"-> 24 h = {day:.0f} records ({day * 16 / 1024:.1f} KB, {day / cap:.0%}); full after ~{full_h:.0f} h")


def report(run, quick_min=QUICK_MIN, dry=False):
    storage(run)
    s = summarize(run, quick_min)
    if dry:
        print("\n(dry: nothing written)")
        for k in ("series", "wakeups", "awake_min", "talk_min", "avg_ma", "talk_ma", "started_full", "end", "hours", "mv_per_h", "slope_se", "quick_min", "start_mv", "end_mv",
                  "listen_pct", "busy_pct", "wifi_pct", "reboots"):
            print(f"  {k:>12}: {s[k]}")
        return
    s["vs_prev"] = vs_prev(s, load_results())
    os.makedirs(RUNS, exist_ok=True)
    name = f"{s['date']}_{series(s)}_{s['run']}"
    with open(os.path.join(RUNS, name + ".csv"), "w", newline="") as f:
        f.write("# " + json.dumps(run.meta) + "\n")
        w = csv.writer(f)
        w.writerow(["i", "t_s", "mv", "flags", "buttons", "talks", "busy_pct", "listen_pct", "rssi"])
        for r in run.sorted():
            w.writerow([r["i"], r["t"], r["mv"], r["fl"], r["ev"] & 15, r["ev"] >> 4, r["busy"], r["listen"], r["rssi"]])
    rows = [r for r in load_results() if r["run"] != s["run"]] + [{k: str(v) for k, v in s.items()}]
    with open(RESULTS, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=RESULT_FIELDS)
        w.writeheader()
        w.writerows(sorted(rows, key=lambda r: r["run"]))
    chart(series(s))
    print_compare(series(s), s["run"])
    if s["wakeups"]:
        print(f"\nthe board was woken {s['wakeups']} time(s): {s['awake_min']} min awake, "
              f"{s['talk_min']} min talking" + (" -> filed as light-use, not rest" if not run.meta.get("series")
                                                  and s["series"] == "light-use" else ""))
    if s["started_full"] == "0":
        print("\nwarning: the board was unplugged before its battery was full: not comparable, redo it.")
    if s["quick_min"] < QUICK_MIN - 5:
        print(f"\nwarning: only {s['quick_min']} min on battery; the drain rate needs {QUICK_MIN} to be "
              f"compared (README: precision).")
    print(f"\nwrote tools/battery/runs/{name}.csv, results.csv, chart_{series(s)}.svg: commit them.")


def load_results():
    if not os.path.exists(RESULTS):
        return []
    return list(csv.DictReader(open(RESULTS)))


def print_compare(name, highlight=None):
    rows = [r for r in load_results() if series(r) == name]
    cols = ["date", "commit", "hours", "end", "avg_ma", "mv_per_h", "slope_se", "window_mv", "mv_12h",
            "projected_h", "wakeups", "awake_min", "talk_min", "talk_ma", "reboots"]
    print(f"\n{name}:")
    print("  " + "  ".join(f"{c:>11}" for c in cols) + "  vs previous / note")
    for r in rows:
        mark = "*" if r["run"] == highlight else " "
        tail = "  ".join(x for x in (r.get("vs_prev", ""), r["note"]) if x)
        print(mark + " " + "  ".join(f"{r.get(c, ''):>11}" for c in cols) + "  " + tail)


def chart(profile):
    """Voltage over time, every run of the series (latest in bold)."""
    runs = []
    for p in sorted(glob.glob(os.path.join(RUNS, f"*_{profile}_*.csv"))):
        rows = [l for l in csv.reader(open(p)) if l and not l[0].startswith("#")][1:]
        meta = json.loads(open(p).readline()[2:] or "{}")
        runs.append((meta, [(int(r[1]) / 3600, int(r[2])) for r in rows]))
    if not runs:
        return
    W, H, L, B = 760, 420, 60, 40
    tmax = max(max(p[0] for p in pts) for _, pts in runs if pts) or 1
    allv = [v for _, pts in runs for _, v in pts]
    vstep = 100 if max(allv) - min(allv) > 300 else 20
    vmin = (min(allv) // vstep) * vstep
    vmax = (max(allv) // vstep + 1) * vstep
    X = lambda t: L + (W - L - 20) * t / tmax
    Y = lambda v: 20 + (H - 20 - B) * (vmax - v) / (vmax - vmin)
    colors = ["#2563eb", "#dc2626", "#16a34a", "#9333ea", "#ea580c", "#0891b2", "#4b5563"]
    out = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H + 18 * len(runs)}" font-family="sans-serif" font-size="12">',
           f'<rect width="100%" height="100%" fill="white"/>',
           f'<text x="{L}" y="14">Battery voltage, profile "{profile}" (mV over hours on battery)</text>']
    for v in range(vmin, vmax + 1, vstep):
        out.append(f'<line x1="{L}" x2="{W - 20}" y1="{Y(v):.1f}" y2="{Y(v):.1f}" stroke="#e5e7eb"/>'
                   f'<text x="{L - 6}" y="{Y(v) + 4:.1f}" text-anchor="end">{v}</text>')
    step = max(0.5, round(tmax / 10 * 2) / 2)
    t = 0.0
    while t <= tmax:
        out.append(f'<text x="{X(t):.1f}" y="{H - B + 16}" text-anchor="middle">{t:g} h</text>')
        t += step
    settle = float(runs[-1][0].get("settle_min", 60)) / 60
    if settle < tmax:
        out.append(f'<line x1="{X(settle):.1f}" x2="{X(settle):.1f}" y1="20" y2="{H - B}" stroke="#9ca3af" '
                   f'stroke-dasharray="4 3"/><text x="{X(settle) + 4:.1f}" y="32" fill="#6b7280">measured from here</text>')
    for k, (meta, pts) in enumerate(runs):
        c = colors[k % len(colors)]
        last = k == len(runs) - 1
        d = " ".join(f"{X(t):.1f},{Y(v):.1f}" for t, v in pts)
        out.append(f'<polyline fill="none" stroke="{c}" stroke-width="{2.5 if last else 1.2}" points="{d}"/>')
        label = f"{meta.get('armed', '')[:16]}  {meta.get('commit', '')}  {meta.get('note', '')}"
        y = H + 18 * k + 4
        out.append(f'<line x1="{L}" x2="{L + 24}" y1="{y - 4}" y2="{y - 4}" stroke="{c}" stroke-width="3"/>'
                   f'<text x="{L + 30}" y="{y}">{esc(label)}</text>')
    out.append("</svg>")
    open(os.path.join(HERE, f"chart_{profile}.svg"), "w").write("\n".join(out))


def esc(s):
    return s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")


def cmd_report(a):
    run = Run(a.run or latest_run())
    relabel(run, a)
    report(run, a.minutes, a.dry)


def cmd_list(a):
    for p in sorted({series(r) for r in load_results()}):
        print_compare(p)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run", help="build, flash, arm (then unplug when full; `collect` later)")
    r.add_argument("--profile", choices=["daily", "rest", "listen", "talk"], default="rest",
                   help="rest (default): never touched, the doze floor; daily: a button every hour by day, "
                        "a spoken exchange every 3rd; listen: wake word always on (worst case); "
                        "talk: wake word on and a story asked whenever idle, checked every 10 s (the talking current)")
    r.add_argument("--cutoff", type=int, default=3500, help="the board stops and powers off there, mV (default 3500)")
    r.add_argument("--period", type=int, default=300,
                   help="seconds between records after the first 6 hours (a record a minute before)")
    r.add_argument("--note", default="", help="what this firmware changes, for the results table")
    r.add_argument("--series", default="", help="compare with this series instead of the profile "
                                                "(e.g. light-use: the pet was used during the run)")
    r.add_argument("--no-flash", action="store_true", help="the board already runs the battery-test build")
    r.add_argument("--watch", action="store_true",
                   help="stay and follow the run over Wi-Fi (the board then sends its records while its Wi-Fi "
                        "is on, a little extra power; without it, it sends nothing)")
    r.add_argument("--udp-port", type=int, default=UDP_PORT)
    r.add_argument("--port")
    r.set_defaults(fn=cmd_run)
    for name, fn in (("watch", cmd_watch), ("collect", cmd_collect), ("report", cmd_report)):
        p = sub.add_parser(name)
        p.add_argument("run", nargs="?")
        p.add_argument("--port")
        p.add_argument("--minutes", type=int, default=QUICK_MIN, help="drain rate window (report)")
        p.add_argument("--dry", action="store_true", help="print the report, write nothing (smoke tests)")
        p.add_argument("--series", help="set the run's series (and --note) now, e.g. after using the pet during it")
        p.add_argument("--started-full", action="store_true",
                       help="the battery was full at the unplug although the board did not flag it "
                            "(say why in --note)")
        p.add_argument("--note")
        p.set_defaults(fn=fn)
    sub.add_parser("list").set_defaults(fn=cmd_list)
    a = ap.parse_args()
    a.fn(a)


if __name__ == "__main__":
    main()
