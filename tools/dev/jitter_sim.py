#!/usr/bin/env python3
"""Replay real voice-packet arrival times through buffering strategies.

Input: a capture log with AUDIO_ARRIVALS lines (dev audio trace, one block per
answer: ms since the answer's first packet). Models the board's playback:
60 ms Opus frames played back to back, the decode queue capped at 20 packets
(more are dropped), and a strategy that decides when to (re)start playing.

  tools/dev/jitter_sim.py out/capture/arrivals1.log [more.log ...]

Strategies (start = before the first word, rebuffer = after a mid-answer gap):
  none          play every packet as soon as it arrives (today)
  pre:N         start once N ms of audio are queued (or after N ms)
  pre:N/W       same, but never wait more than W ms before the first word
  cap:N         decode queue holds N packets instead of 20
  re:N          start at once; after a gap, resume once N ms are queued
  adapt:S:M     start at once; after each gap, resume once K ms are queued,
                K growing by S per gap in the same answer, up to M
  pre:N+adapt:S:M  both
"""
import re
import sys

FRAME = 60     # ms per Opus frame
CAP = 20       # MAX_DECODE_PACKETS_IN_QUEUE (1200 ms / 60 ms)
EXTRA = 3      # + 2 decoded frames waiting for the speaker + 1 being decoded
AUDIBLE = 20   # gaps shorter than this are masked by the I2S DMA buffer


def load(paths):
    answers = []
    for p in paths:
        cur = None
        for line in open(p, errors="replace"):
            if "AUDIO_ARRIVALS_BEGIN" in line:
                cur = []
            elif "AUDIO_ARRIVALS_END" in line and cur is not None:
                if len(cur) > 10:
                    answers.append(cur)
                cur = None
            elif cur is not None and "AUDIO_ARRIVALS " in line:
                cur += [int(x) for x in re.findall(r"\d+", line.split("AUDIO_ARRIVALS ", 1)[1])]
    return answers


def simulate(arr, pre=0, re_ms=0, step=0, max_ms=0, cap=CAP, max_wait=0):
    """Returns (start_delay_ms, [cut lengths ms], dropped)."""
    arr = sorted(arr)
    n = len(arr)
    i = q = dropped = 0
    t = arr[0]
    start = last_end = None
    cuts = []
    underruns = 0
    want = pre  # ms of audio to queue before (re)starting

    def admit(upto):
        nonlocal i, q, dropped
        while i < n and arr[i] <= upto:
            if q >= cap + EXTRA:
                dropped += 1  # decode queue full: the board drops it
            else:
                q += 1
            i += 1

    while True:
        admit(t)
        if q == 0:
            if i >= n:
                break
            t = arr[i]  # underrun: wait for the next packet
            admit(t)
            if last_end is not None and (re_ms or step):
                underruns += 1
                want = min(max_ms, step * underruns) if step else re_ms
        if want > 0:
            # hold until `want` ms are queued, or `want` ms have passed
            need = -(-want // FRAME)
            # the first start may be capped: never delay the first word more than max_wait
            deadline = t + (min(want, max_wait) if (max_wait and start is None) else want)
            while q < need and i < n and arr[i] <= deadline:
                t = arr[i]
                admit(t)
            if q < need:
                t = deadline
            admit(t)
            want = 0
        q -= 1  # play one frame
        if start is None:
            start = t
        if last_end is not None and t - last_end >= AUDIBLE:
            cuts.append(t - last_end)
        t += FRAME
        last_end = t
    return start - arr[0], cuts, dropped


def parse(name):
    pre = re_ms = step = max_ms = 0
    cap = CAP
    max_wait = 0
    for part in name.split("+"):
        bits = part.split(":")
        if bits[0] == "pre":
            n_w = bits[1].split("/")
            pre = int(n_w[0])
            if len(n_w) > 1:
                max_wait = int(n_w[1])
        elif bits[0] == "re":
            re_ms = int(bits[1])
            max_ms = re_ms
        elif bits[0] == "adapt":
            step, max_ms = int(bits[1]), int(bits[2])
        elif bits[0] == "cap":
            cap = int(bits[1])
    return dict(pre=pre, re_ms=re_ms, step=step, max_ms=max_ms, cap=cap, max_wait=max_wait)


STRATEGIES = ["none", "pre:240", "pre:360", "pre:480", "pre:600",
              "re:240", "adapt:120:480",
              "cap:40", "cap:40+pre:240", "cap:40+pre:360", "cap:40+pre:480", "cap:40+pre:600",
              "cap:40+pre:480/120", "cap:40+pre:480/200", "cap:40+pre:600/150", "cap:40+pre:600/250",
              "cap:40+pre:720/200", "cap:40+pre:900/250"]


def main():
    answers = load(sys.argv[1:])
    if not answers:
        sys.exit("no AUDIO_ARRIVALS blocks found")
    total_audio = sum(len(a) for a in answers) * FRAME / 1000
    print(f"{len(answers)} answers, {total_audio:.0f} s of speech "
          f"({', '.join(f'{len(a) * FRAME / 1000:.0f}s' for a in answers)})\n")
    print(f"cuts = speaker gaps >= {AUDIBLE} ms; dropped = packets lost to a full queue "
          f"(60 ms of speech each)\n")
    print(f"{'strategy':24} {'start delay ms':>15} {'cuts/min':>9} {'cut ms/min':>11} "
          f"{'worst cut':>10} {'dropped':>8}")
    for s in STRATEGIES:
        p = parse(s)
        res = [simulate(a, **p) for a in answers]
        delays = [r[0] for r in res]
        cuts = [c for r in res for c in r[1]]
        dropped = sum(r[2] for r in res)
        mins = total_audio / 60
        print(f"{s:24} {sum(delays)/len(delays):7.0f} (max {max(delays):4.0f}) "
              f"{len(cuts)/mins:9.1f} {sum(cuts)/mins:11.0f} {max(cuts, default=0):10.0f} {dropped:8d}")


if __name__ == "__main__":
    main()
