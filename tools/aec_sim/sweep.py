#!/usr/bin/env python3
"""Runs a set of scenes through the AEC bench (QEMU) in parallel and prints a
Markdown table of the scores. See README.md.

  python3 tools/aec_sim/sweep.py --build /tmp/aecb_build --work /tmp/aecwork
"""
import argparse, json, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent

# name: (make_scene.py args, NLP level)
CASES = {
    "base":         ([], "veryaggr"),
    "base_aggr":    ([], "aggr"),
    "base_normal":  ([], "normal"),
    "linear":       (["--drive", "0"], "veryaggr"),
    "distorted":    (["--drive", "6"], "veryaggr"),
    "user_louder":  (["--ser-db", "-6"], "veryaggr"),
    "user_louder_normal": (["--ser-db", "-6"], "normal"),
    "pet_quieter":  (["--echo-db", "-22", "--ser-db", "0"], "veryaggr"),
    "pet_quieter_normal": (["--echo-db", "-22", "--ser-db", "0"], "normal"),
    "delay_4ms":    (["--delay-ms", "4"], "veryaggr"),
    "near_clip":    (["--echo-db", "-6", "--drive", "4"], "veryaggr"),
}


def run_case(name, scene_args, nlp, build, work, reuse=False):
    scene = work / "scenes" / name
    out = work / "out" / name
    if not (reuse and Path(str(out) + "_raw.wav").exists()):
        subprocess.run([sys.executable, str(HERE / "make_scene.py"), str(scene)] + scene_args, check=True,
                       stdout=subprocess.DEVNULL)
        subprocess.run([sys.executable, str(HERE / "run_bench.py"), "--no-afe", "--nlp", nlp, "--build", str(build),
                        str(scene) + ".wav", str(out)], check=True, stdout=subprocess.DEVNULL)
    r = subprocess.run([sys.executable, str(HERE / "score.py"), str(scene), str(out) + "_raw.wav"], check=True,
                       capture_output=True, text=True)
    return name, json.loads(r.stdout)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--work", required=True)
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--reuse", action="store_true", help="keep bench outputs that already exist")
    ap.add_argument("cases", nargs="*")
    a = ap.parse_args()
    work = Path(a.work)
    names = a.cases or list(CASES)
    with ThreadPoolExecutor(a.jobs) as ex:
        results = dict(ex.map(lambda n: run_case(n, *CASES[n], Path(a.build), work, a.reuse), names))
    (work / "sweep.json").write_text(json.dumps(results, indent=1))
    print("| case | NLP | echo at mic | echo after | reduction | user voice vs rest, before → after | "
          "voice level kept | wake word over pet (mic / after) | wake word quiet (after) |")
    print("|---|---|---|---|---|---|---|---|---|")
    for n in names:
        r = results[n]
        e, d, w = r["echo_only"], r.get("double_talk", {}), r.get("wake_word", {})
        yn = lambda v: "yes" if v else "no"
        print(f"| {n} | {CASES[n][1]} | {e['mic_dbfs']} dBFS | {e['out_dbfs']} dBFS | {e['erle_db']} dB | "
              f"{d.get('voice_to_rest_mic_db')} → {d.get('voice_to_rest_out_db')} dB | {d.get('voice_gain_db')} dB | "
              f"{yn(w.get('mic', {}).get('over_pet'))} / {yn(w.get('out', {}).get('over_pet'))} | "
              f"{yn(w.get('out', {}).get('quiet'))} |")


if __name__ == "__main__":
    main()
