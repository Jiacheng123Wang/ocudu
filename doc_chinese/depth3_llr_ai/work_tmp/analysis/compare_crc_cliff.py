# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

"""Fine-grained cliff comparison: OK rate in 0.5 dB bins, plus the delivered bits per bin."""
import csv
import math
import os
import sys

HOME = os.path.expanduser("~")
CORPUS = f"{HOME}/dev/ocudu/lib/phy/upper/ai_signal_processors/test/ruler_s2_amc_5000_corpus"
UNITS = f"{HOME}/ai_depth3/ruler_s2_amc_5000_units.txt"
csv_a, csv_b = sys.argv[1], sys.argv[2]


def load(path):
    with open(path) as handle:
        return {r["unit"]: (r["status"] == "OK", int(r["bits"])) for r in csv.DictReader(handle)}


a, b = load(csv_a), load(csv_b)
units = [u.strip() for u in open(UNITS) if u.strip()]
units = [u for u in units if u in a and u in b]
snr = {}
for u in units:
    fields = dict(kv.split("=", 1) for kv in open(f"{CORPUS}/{u}_ce.txt").read().split())
    snr[u] = 10.0 * math.log10(max(float(fields["snr"]), 1e-12))

lo, hi, step = 19.0, 27.0, 0.5
print(f"{'snr bin':>12} {'n':>5} {'OK_a':>6} {'OK_b':>6} {'bits_a':>10} {'bits_b':>10} {'dB':>6}")
prev = None
for x in [lo + step * i for i in range(int((hi - lo) / step))]:
    group = [u for u in units if x <= snr[u] < x + step]
    if not group:
        continue
    oa = sum(1 for u in group if a[u][0]) / len(group)
    ob = sum(1 for u in group if b[u][0]) / len(group)
    ba = sum(a[u][1] for u in group); bb = sum(b[u][1] for u in group)
    print(f"  [{x:5.1f},{x + step:5.1f}) {len(group):5d} {100*oa:5.1f}% {100*ob:5.1f}% {ba:10,} {bb:10,}")

# where each curve crosses 50% and 90% (interpolating on the 0.5 dB grid)
def crossing(arm, target):
    pts = []
    for x in [lo + step * i for i in range(int((hi - lo) / step))]:
        group = [u for u in units if x <= snr[u] < x + step]
        if len(group) < 20:
            continue
        pts.append((x + step / 2, sum(1 for u in group if arm[u][0]) / len(group)))
    for (x0, y0), (x1, y1) in zip(pts, pts[1:]):
        if (y0 - target) * (y1 - target) <= 0 and y0 != y1:
            return x0 + (target - y0) * (x1 - x0) / (y1 - y0)
    return float("nan")

for target in (0.5, 0.9):
    ca, cb = crossing(a, target), crossing(b, target)
    print(f"  {int(target*100)}% crossing: v4 {ca:.2f} dB, v4a {cb:.2f} dB, shift {cb - ca:+.2f} dB")
