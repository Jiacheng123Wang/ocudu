# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

"""Decoding-ability comparison of two ruler runs on the same 5 000 units: CRC OK/KO cross-tab and where the bits go.

Inputs: the two measure_arm CSVs (unit,status,bits) and the corpus sidecars (_ce.txt) for the per-unit SNR.
"""
import csv
import math
import os
import sys

HOME = os.path.expanduser("~")
CORPUS = f"{HOME}/dev/ocudu/lib/phy/upper/ai_signal_processors/test/ruler_s2_amc_5000_corpus"
UNITS = f"{HOME}/ai_depth3/ruler_s2_amc_5000_units.txt"
csv_a, name_a, csv_b, name_b = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]


def load(path):
    with open(path) as handle:
        return {r["unit"]: (r["status"] == "OK", int(r["bits"])) for r in csv.DictReader(handle)}


arm_a, arm_b = load(csv_a), load(csv_b)
units = [u.strip() for u in open(UNITS) if u.strip()]
units = [u for u in units if u in arm_a and u in arm_b]

snr = {}
rsrp = {}
for u in units:
    fields = dict(kv.split("=", 1) for kv in open(f"{CORPUS}/{u}_ce.txt").read().split())
    snr[u] = 10.0 * math.log10(max(float(fields["snr"]), 1e-12))
    rsrp[u] = float(fields["rsrp"])

ok_a = {u for u in units if arm_a[u][0]}
ok_b = {u for u in units if arm_b[u][0]}
bits_a = sum(b for ok, b in arm_a.values())
bits_b = sum(b for ok, b in arm_b.values())

print(f"units {len(units)}  bits {name_a} {bits_a:,}  {name_b} {bits_b:,}  delta {bits_b - bits_a:+,}")
print(f"OK    {name_a} {len(ok_a):5d}  {name_b} {len(ok_b):5d}")

both = ok_a & ok_b
only_a = ok_a - ok_b
only_b = ok_b - ok_a
neither = set(units) - ok_a - ok_b
print("\n2x2 (rows = %s, cols = %s)" % (name_a, name_b))
print(f"            OK        KO")
print(f"  OK    {len(both):6d}    {len(only_a):6d}   <- %s OK" % name_a)
print(f"  KO    {len(only_b):6d}    {len(neither):6d}")
print(f"  -> {name_b} wins {len(only_b)} units ({sum(arm_b[u][1] for u in only_b):,} bits), "
      f"loses {len(only_a)} units ({sum(arm_a[u][1] for u in only_a):,} bits)")
print(f"  -> net {bits_b - bits_a:+,} bits = +{sum(arm_b[u][1] for u in only_b):,} "
      f"-{sum(arm_a[u][1] for u in only_a):,}")

print("\nOK rate by SNR bin (bin of the sidecar SNR)")
edges = [-10, 0, 5, 10, 15, 20, 25, 30, 40, 60]
print(f"  {'bin':>10} {'n':>5} {'%s OK' % name_a:>8} {'%s OK' % name_b:>8} {'+B':>4} {'-B':>4}")
for lo, hi in zip(edges, edges[1:]):
    group = [u for u in units if lo <= snr[u] < hi]
    if not group:
        continue
    ga = sum(1 for u in group if u in ok_a)
    gb = sum(1 for u in group if u in ok_b)
    gplus = sum(1 for u in group if u in only_b)
    gminus = sum(1 for u in group if u in only_a)
    print(f"  [{lo:3d},{hi:3d}) {len(group):5d} {100.0 * ga / len(group):7.1f}% {100.0 * gb / len(group):7.1f}% "
          f"{gplus:4d} {gminus:4d}")

print("\nflipped units, largest first")
print(f"  {'unit':32s} {'snr':>6} {'rsrp':>7} {'%s' % name_a:>6} {'%s' % name_b:>6} {'bits':>6}")
for tag, group, src in (("lost", only_a, arm_a), ("won", only_b, arm_b)):
    for u in sorted(group, key=lambda x: -src[x][1])[:12]:
        print(f"  {tag:5s} {u:32s} {snr[u]:6.1f} {rsrp[u]:7.3f} {'OK':>6} {'KO':>6} {src[u][1]:6d}")
