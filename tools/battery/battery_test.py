#!/usr/bin/env python3
"""Battery test: how long the board lasts on its battery, run after run.

  tools/battery/battery_test.py run [--profile daily] [--note "what changed"]
      builds and flashes the battery-test firmware (tools/dev/build.sh --battery),
      arms the test, waits for the battery to be full, tells you to unplug,
      then follows the run over Wi-Fi until the board reports the end and
      writes the report. Leave it running (it keeps the Mac awake).
  tools/battery/battery_test.py watch      follow the current run again (Mac slept, script stopped)
  tools/battery/battery_test.py collect    after the run, board plugged in: read the log over USB
  tools/battery/battery_test.py report [RUN]   redo the report of a run (default: the latest)
  tools/battery/battery_test.py list       every saved run, comparable by profile

The board records the battery voltage every --period seconds to flash, so
nothing is lost if the Mac misses the Wi-Fi packets: `collect` reads it all.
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
RESULT_FIELDS = ["run", "date", "profile", "commit", "note", "end", "hours", "start_mv", "end_mv",
                 "mv_6h", "mv_12h", "mv_24h", "mv_per_h", "projected_h", "busy_pct", "listen_pct",
                 "rest_pct", "wifi_pct", "buttons", "talks", "reboots", "doze_min", "cutoff_mv", "fw", "elf"]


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
    caffeinate()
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
    run_id = int(time.time())
    ip = local_ip()
    run = Run(run_id)
    run.meta = {"run": run.id, "profile": a.profile, "cutoff_mv": a.cutoff, "max_hours": a.hours,
                "period_s": a.period, "note": a.note, "commit": flash.get("commit", git("rev-parse", "--short", "HEAD")),
                "dirty": flash.get("dirty"), "armed": datetime.datetime.now().isoformat(timespec="seconds"),
                "fw": h.get("fw"), "elf": h.get("elf"), "host": f"{ip}:{a.udp_port}"}
    run.save_meta()
    usb = open(os.path.join(run.dir, "usb.log"), "a")
    lines = command(ser, f"battest arm {a.profile} {a.cutoff} {a.hours} {a.period} {run_id} {ip} {a.udp_port}",
                    r"armed: unplug|usage:", timeout=30, log=usb)
    if not any("armed" in l for l in lines):
        sys.exit("arming failed:\n" + "\n".join(lines[-5:]))
    print(f"run {run_id} armed ({a.profile}, cutoff {a.cutoff} mV). Charging...")
    if not a.no_wait_full:
        wait_full(ser, usb)
    notify("Battery full. Unplug the board now")
    while True:  # the port vanishes once unplugged
        try:
            if not ser.read(1024) and not os.path.exists(ser.port):
                break
        except Exception:
            break
    print("unplugged: the test runs on the board. Following it over Wi-Fi.")
    follow(run, a.udp_port)


def wait_full(ser, usb):
    """Charged: the charger holds the cell (>= 4150 mV, flat for 10 minutes)."""
    hist = []
    while True:
        h = status(ser)
        mv = int(h["mv"]) if h else 0
        hist.append(mv)
        flat = len(hist) >= 10 and max(hist[-10:]) - min(hist[-10:]) <= 8
        print(f"  {datetime.datetime.now():%H:%M} {mv} mV{'  (full)' if mv >= 4150 and flat else ''}", flush=True)
        usb.write(f"charging mv={mv}\n")
        if mv >= 4150 and flat:
            return
        time.sleep(60)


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
    follow(run, int(run.meta.get("host", f":{UDP_PORT}").split(":")[1]))


def cmd_collect(a):
    run = Run(a.run or latest_run())
    ser = open_port(a.port)
    usb = open(os.path.join(run.dir, "usb.log"), "a")
    lines = command(ser, "battest dump", r"BTEND", timeout=120, log=usb)
    for l in lines:
        run.feed(l)
    if run.header.get("run") != run.id:
        sys.exit(f"the board holds another run ({lines[0] if lines else 'nothing'}), not {run.id}")
    print(f"{len(run.records)} records read over USB (state {run.header.get('state')}).")
    report(run)


# ------------------------------------------------------------------ report
def pct(mv):
    """The firmware's own battery % curve (waveshare-s3-epaper-1.54.cc): rough."""
    p = (-mv * mv + 9016 * mv - 19189000) / 10000
    return max(0.0, min(100.0, p))


def mv_at(recs, hours):
    for a, b in zip(recs, recs[1:]):
        if a["t"] <= hours * 3600 <= b["t"]:
            f = (hours * 3600 - a["t"]) / max(1, b["t"] - a["t"])
            return round(a["mv"] + f * (b["mv"] - a["mv"]))
    return ""


def summarize(run):
    recs = run.sorted()
    if len(recs) < 3:
        sys.exit("not enough records yet")
    m, h = run.meta, run.header
    # The first record is taken right at unplugging (charger voltage in the
    # average); start from the second.
    body = [r for r in recs if not r["fl"] & FLAGS["start"]]
    t_end = recs[-1]["t"] / 3600
    # mV per hour, least squares after the first hour (surface charge fades)
    pts = [(r["t"] / 3600, r["mv"]) for r in body if r["t"] >= 3600] or [(r["t"] / 3600, r["mv"]) for r in body]
    n = len(pts)
    sx = sum(p[0] for p in pts); sy = sum(p[1] for p in pts)
    sxx = sum(p[0] ** 2 for p in pts); sxy = sum(p[0] * p[1] for p in pts)
    slope = (n * sxy - sx * sy) / (n * sxx - sx * sx) if n > 1 and n * sxx != sx * sx else 0
    used = pct(body[0]["mv"]) - pct(body[-1]["mv"])
    end = h.get("end", "running")
    projected = round(t_end * 100 / used, 1) if used > 2 else ""
    k = len(body)
    return {
        "run": run.id, "date": m.get("armed", "")[:10], "profile": m.get("profile", h.get("profile")),
        "commit": m.get("commit", "") + ("+" if m.get("dirty") else ""), "note": m.get("note", ""),
        "end": end, "hours": round(t_end, 2), "start_mv": body[0]["mv"], "end_mv": body[-1]["mv"],
        "mv_6h": mv_at(recs, 6), "mv_12h": mv_at(recs, 12), "mv_24h": mv_at(recs, 24),
        "mv_per_h": round(slope, 1), "projected_h": t_end if end == "cutoff" else projected,
        "busy_pct": round(sum(r["busy"] for r in body) / k, 1),
        "listen_pct": round(sum(r["listen"] for r in body) / k, 1),
        "rest_pct": round(100 - sum(r["busy"] + r["listen"] for r in body) / k, 1),
        "wifi_pct": round(100 * sum(1 for r in body if r["fl"] & FLAGS["wifi"]) / k, 1),
        "buttons": sum(r["ev"] & 15 for r in recs), "talks": sum(r["ev"] >> 4 for r in recs),
        "reboots": sum(1 for r in recs if r["fl"] & FLAGS["boot"]),
        "doze_min": h.get("doze", ""), "cutoff_mv": m.get("cutoff_mv", h.get("cutoff")),
        "fw": m.get("fw", h.get("fw")), "elf": m.get("elf", h.get("elf")),
    }


def report(run):
    s = summarize(run)
    os.makedirs(RUNS, exist_ok=True)
    name = f"{s['date']}_{s['profile']}_{s['run']}"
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
    chart(s["profile"])
    print_compare(s["profile"], s["run"])
    print(f"\nwrote tools/battery/runs/{name}.csv, results.csv, chart_{s['profile']}.svg: commit them.")


def load_results():
    if not os.path.exists(RESULTS):
        return []
    return list(csv.DictReader(open(RESULTS)))


def print_compare(profile, highlight=None):
    rows = [r for r in load_results() if r["profile"] == profile]
    cols = ["date", "commit", "end", "hours", "projected_h", "mv_6h", "mv_12h", "mv_24h", "mv_per_h",
            "listen_pct", "busy_pct", "wifi_pct", "reboots", "note"]
    print(f"\nprofile {profile}:")
    print("  " + "  ".join(f"{c:>11}" for c in cols[:-1]) + "  note")
    for r in rows:
        mark = "*" if r["run"] == highlight else " "
        print(mark + " " + "  ".join(f"{r[c]:>11}" for c in cols[:-1]) + "  " + r["note"])


def chart(profile):
    """Voltage over time, every run of the profile (latest in bold)."""
    runs = []
    for p in sorted(glob.glob(os.path.join(RUNS, f"*_{profile}_*.csv"))):
        rows = [l for l in csv.reader(open(p)) if l and not l[0].startswith("#")][1:]
        meta = json.loads(open(p).readline()[2:] or "{}")
        runs.append((meta, [(int(r[1]) / 3600, int(r[2])) for r in rows]))
    if not runs:
        return
    W, H, L, B = 760, 420, 60, 40
    tmax = max(max(p[0] for p in pts) for _, pts in runs if pts) or 1
    vmin, vmax = 3400, 4250
    X = lambda t: L + (W - L - 20) * t / tmax
    Y = lambda v: 20 + (H - 20 - B) * (vmax - v) / (vmax - vmin)
    colors = ["#2563eb", "#dc2626", "#16a34a", "#9333ea", "#ea580c", "#0891b2", "#4b5563"]
    out = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H + 18 * len(runs)}" font-family="sans-serif" font-size="12">',
           f'<rect width="100%" height="100%" fill="white"/>',
           f'<text x="{L}" y="14">Battery voltage, profile "{profile}" (mV over hours on battery)</text>']
    for v in range(3400, 4251, 100):
        out.append(f'<line x1="{L}" x2="{W - 20}" y1="{Y(v):.1f}" y2="{Y(v):.1f}" stroke="#e5e7eb"/>'
                   f'<text x="{L - 6}" y="{Y(v) + 4:.1f}" text-anchor="end">{v}</text>')
    step = max(1, round(tmax / 10))
    for t in range(0, int(tmax) + 1, step):
        out.append(f'<text x="{X(t):.1f}" y="{H - B + 16}" text-anchor="middle">{t} h</text>')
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
    report(Run(a.run or latest_run()))


def cmd_list(a):
    for p in sorted({r["profile"] for r in load_results()}):
        print_compare(p)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run", help="build, flash, arm, charge, follow")
    r.add_argument("--profile", choices=["daily", "rest", "listen"], default="daily",
                   help="daily: a button every hour by day, a spoken exchange every 3rd; "
                        "rest: never touched; listen: wake word always on (worst case)")
    r.add_argument("--cutoff", type=int, default=3500, help="end of the test, mV (default 3500, ~10%% left)")
    r.add_argument("--hours", type=int, default=0, help="also end after this many hours (0: only the cutoff)")
    r.add_argument("--period", type=int, default=300, help="seconds between records (default 300)")
    r.add_argument("--note", default="", help="what this firmware changes, for the results table")
    r.add_argument("--no-flash", action="store_true", help="the board already runs the battery-test build")
    r.add_argument("--no-wait-full", action="store_true", help="don't wait for a full charge (not comparable)")
    r.add_argument("--udp-port", type=int, default=UDP_PORT)
    r.add_argument("--port")
    r.set_defaults(fn=cmd_run)
    for name, fn in (("watch", cmd_watch), ("collect", cmd_collect), ("report", cmd_report)):
        p = sub.add_parser(name)
        p.add_argument("run", nargs="?")
        p.add_argument("--port")
        p.set_defaults(fn=fn)
    sub.add_parser("list").set_defaults(fn=cmd_list)
    a = ap.parse_args()
    a.fn(a)


if __name__ == "__main__":
    main()
