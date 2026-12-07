#!/usr/bin/env python3
"""Merge tools/dev/sdkconfig.dev into firmware/sdkconfig (apply), or report
overlay options Kconfig didn't keep (check). Run from firmware/."""
import re
import sys

mode, paths = sys.argv[1], sys.argv[2:]
merged = {}
for path in paths:  # later overlays win
    for l in open(path):
        l = l.strip()
        if re.match(r"CONFIG_\w+=", l):
            merged[l.split("=", 1)[0]] = l
overlay = list(merged.values())


def key(l):
    m = re.match(r"(?:# )?(CONFIG_\w+)(?:=| is not set)", l)
    return m and m.group(1)


lines = open("sdkconfig").read().splitlines()
if mode == "apply":
    keys = {l.split("=", 1)[0] for l in overlay}
    kept = [l for l in lines if key(l) not in keys]
    open("sdkconfig", "w").write("\n".join(kept + ["# tools/dev/sdkconfig.dev"] + overlay) + "\n")
else:
    have = {}
    for l in lines:
        k = key(l)
        if k:
            have[k] = "n" if l.startswith("#") else l.split("=", 1)[1]
    bad = 0
    for o in overlay:
        k, v = o.split("=", 1)
        # an "=n" option that vanished (its dependency is off) is off too
        if have.get(k, "n" if v == "n" else None) != v:
            print(f"warning: {o} not applied (now {have.get(k, 'absent')}; dependency missing?)", file=sys.stderr)
            bad += 1
    sys.exit(1 if bad else 0)
