# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

"""PRB-resolved CRC analysis: where this round's flips live, and whether the CPU-OK/network-KO units were rescued."""
import csv
import math
import os
from collections import Counter, defaultdict

HOME = os.path.expanduser("~")
TEST = f"{HOME}/dev/ocudu/lib/phy/upper/ai_signal_processors/test"
CORPUS = f"{TEST}/ruler_s2_amc_5000_corpus"
UNITS = f"{HOME}/ai_depth3/ruler_s2_amc_5000_units.txt"


def load_arm(path):
    out = {}
    with open(path) as handle:
        for row in csv.DictReader(handle):
            bits = row.get("bits") or row.get("tbs_bits") or "0"
            ok = (row.get("status") == "OK") or (row.get("crc") == "OK")
            out[row["unit"]] = (ok, int(bits))
    return out


cpu = load_arm(f"{TEST}/ruler_s2_amc_5000_clean_cpu.csv")
v4 = load_arm(f"{HOME}/ai_depth3/runs/ruler_CeV4_e40swa.csv")
v4a = load_arm(f"{HOME}/ai_depth3/runs/ruler_CeV4a_e40swa.csv")

units = [u.strip() for u in open(UNITS) if u.strip()]
units = [u for u in units if u in cpu and u in v4 and u in v4a]

meta = {}
for u in units:
    txt = dict(kv.split("=", 1) for kv in open(f"{CORPUS}/{u}.txt").read().split())
    ce = dict(kv.split("=", 1) for kv in open(f"{CORPUS}/{u}_ce.txt").read().split())
    meta[u] = dict(rb=int(txt["alloc_nof_rb"]), mod=txt["modulation"],
                   snr=10.0 * math.log10(max(float(ce["snr"]), 1e-12)))

def bucket(rb):
    return "<=3" if rb <= 3 else ("4-8" if rb <= 8 else ("9-24" if rb <= 24 else ">24"))

ORDER = ["<=3", "4-8", "9-24", ">24"]
print("corpus composition by PRB (n=%d)" % len(units))
for b in ORDER:
    n = sum(1 for u in units if bucket(meta[u]["rb"]) == b)
    print(f"  {b:>5} {n:5d}  {100.0*n/len(units):5.1f}%")
print("modulation:", dict(Counter(meta[u]["mod"] for u in units)))

ok_cpu = {u for u in units if cpu[u][0]}
ok_v4 = {u for u in units if v4[u][0]}
ok_v4a = {u for u in units if v4a[u][0]}

print("\nCPU vs network, per PRB bucket")
print(f"  {'bucket':>6} {'n':>5} {'CPU OK':>7} {'v4 OK':>7} {'v4a OK':>7} {'CPUOK&v4KO':>10} {'of which v4a OK':>15}")
for b in ORDER:
    g = [u for u in units if bucket(meta[u]["rb"]) == b]
    if not g:
        continue
    c = sum(1 for u in g if u in ok_cpu)
    a = sum(1 for u in g if u in ok_v4)
    d = sum(1 for u in g if u in ok_v4a)
    miss = [u for u in g if u in ok_cpu and u not in ok_v4]
    rescued = sum(1 for u in miss if u in ok_v4a)
    print(f"  {b:>6} {len(g):5d} {c:7d} {a:7d} {d:7d} {len(miss):10d} {rescued:15d}")

print("\nthis round's flips (v4 -> v4a), per PRB bucket")
print(f"  {'bucket':>6} {'lost n':>7} {'lost bits':>10} {'won n':>6} {'won bits':>9}")
for b in ORDER:
    lost = [u for u in units if bucket(meta[u]["rb"]) == b and u in ok_v4 and u not in ok_v4a]
    won = [u for u in units if bucket(meta[u]["rb"]) == b and u not in ok_v4 and u in ok_v4a]
    print(f"  {b:>6} {len(lost):7d} {sum(v4[u][1] for u in lost):10,} {len(won):6d} {sum(v4a[u][1] for u in won):9,}")

print("\nthe lost units in detail")
for u in sorted([u for u in units if u in ok_v4 and u not in ok_v4a], key=lambda x: -v4[x][1]):
    m = meta[u]
    print(f"  {u:28s} rb={m['rb']:2d} {m['mod']:7s} snr={m['snr']:5.1f} bits={v4[u][1]:5d}")

print("\nCPU-OK but network-KO: how many the two models leave on the floor")
miss = [u for u in units if u in ok_cpu and u not in ok_v4]
miss_a = [u for u in units if u in ok_cpu and u not in ok_v4a]
print(f"  v4  misses {len(miss):3d} units, {sum(v4[u][1] for u in []):,} bits (CPU says OK)")
print(f"  v4a misses {len(miss_a):3d} units")
rescued = [u for u in miss if u in ok_v4a]
lost_from_cpu = [u for u in miss_a if u in ok_v4]
print(f"  rescued by v4a: {len(rescued)}  |  fell off: {len(lost_from_cpu)}")

print("\nextra: modulation breakdown of the flips")
for kind, group in (("lost", [u for u in units if u in ok_v4 and u not in ok_v4a]),
                    ("won", [u for u in units if u not in ok_v4 and u in ok_v4a])):
    mods = Counter(meta[u]["mod"] for u in group)
    print(f"  {kind}: {dict(mods)}")

print("\nextra: the 24 units where the CPU passes and v4a does not")
for u in sorted([u for u in units if u in ok_cpu and u not in ok_v4a], key=lambda x: meta[x]["rb"]):
    m = meta[u]
    print(f"  {u:28s} rb={m['rb']:2d} {m['mod']:7s} snr={m['snr']:5.1f} bits={cpu[u][1]:5d} "
          f"v4={'OK' if u in ok_v4 else 'KO'}")

print("\nextra: OK counts by arm (units)")
print(f"  CPU {len(ok_cpu)}  v4 {len(ok_v4)}  v4a {len(ok_v4a)}")
print(f"  v4 covers CPU: {len(ok_cpu - ok_v4) == 0}  |  v4a covers CPU: {len(ok_cpu - ok_v4a) == 0}")
