# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

"""Corrected CPU-vs-network set analysis: canonical CPU arm is runs/ruler_cpu_current.csv (4 105 OK / 11 565 432 bits)."""
import csv, math, os
from collections import Counter
HOME = os.path.expanduser("~")
D = f"{HOME}/dev/ocudu/lib/phy/upper/ai_signal_processors/test"
CORP = f"{D}/ruler_s2_amc_5000_corpus"

def load(p):
    out = {}
    for r in csv.DictReader(open(p)):
        ok = (r.get("crc") == "OK") or (r.get("status") == "OK")
        out[r["unit"]] = (ok, int(r.get("bits") or r.get("tbs_bits") or 0))
    return out

cpu = load(f"{HOME}/ai_depth3/runs/ruler_cpu_current.csv")
v4 = load(f"{HOME}/ai_depth3/runs/ruler_CeV4_e40swa.csv")
v4a = load(f"{HOME}/ai_depth3/runs/ruler_CeV4a_e40swa.csv")
units = [u.strip() for u in open(f"{HOME}/ai_depth3/ruler_s2_amc_5000_units.txt") if u.strip()]
meta = {}
for u in units:
    t = dict(kv.split("=", 1) for kv in open(f"{CORP}/{u}.txt").read().split())
    ce = dict(kv.split("=", 1) for kv in open(f"{CORP}/{u}_ce.txt").read().split())
    meta[u] = (int(t["alloc_nof_rb"]), t["modulation"], 10.0 * math.log10(max(float(ce["snr"]), 1e-12)))

ok = {name: {u for u in units if arm[u][0]} for name, arm in (("cpu", cpu), ("v4", v4), ("v4a", v4a))}
bits = {name: sum(cpu[u][1] if name == "cpu" else (v4[u][1] if name == "v4" else v4a[u][1]) for u in ok[name])
        for name in ok}
print(f"{'arm':>5} {'OK':>5} {'bits':>12}")
for name in ("cpu", "v4", "v4a"):
    print(f"{name:>5} {len(ok[name]):5d} {bits[name]:12,}")

print("\nCPU-only (CPU OK, arm KO)")
for name in ("v4", "v4a"):
    only = sorted(ok["cpu"] - ok[name])
    print(f"  {name}: {len(only)} units, {sum(cpu[u][1] for u in only):,} bits")
    if name == "v4":
        for u in sorted(only, key=lambda x: -cpu[x][1]):
            rb, mod, snr = meta[u]
            print(f"    {u:28s} rb={rb:2d} {mod:7s} snr={snr:5.1f} cpu_bits={cpu[u][1]:5d}")

print("\ndid v4a rescue the 5 units v4 missed?")
for u in sorted(ok["cpu"] - ok["v4"], key=lambda x: -cpu[x][1]):
    print(f"  {u:28s} v4={'OK' if u in ok['v4'] else 'KO'} v4a={'OK' if u in ok['v4a'] else 'KO'}")

print("\nmodel-only (arm OK, CPU KO)")
for name in ("v4", "v4a"):
    only = ok[name] - ok["cpu"]
    mods = Counter(meta[u][1] for u in only)
    rb = Counter("<=3" if meta[u][0] <= 3 else ("4-8" if meta[u][0] <= 8 else ("9-24" if meta[u][0] <= 24 else ">24")) for u in only)
    print(f"  {name}: {len(only)} units, {bits[name] - bits['cpu'] + sum(cpu[u][1] for u in ok['cpu'] - ok[name]):,} bits net")
    print(f"     mods {dict(mods)}  rb {dict(rb)}")

print("\nCPU-only by PRB bucket")
for name in ("v4", "v4a"):
    only = ok["cpu"] - ok[name]
    cnt = Counter("<=3" if meta[u][0] <= 3 else ("4-8" if meta[u][0] <= 8 else ("9-24" if meta[u][0] <= 24 else ">24")) for u in only)
    print(f"  {name}: {dict(cnt)}")
