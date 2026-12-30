#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

"""Split a ruler arm into the four report segments: easy / self_hard / harq / KO.

The ruler is a SELF-ONLY pass (one reception per unit), so a unit the classical chain failed on its first transmission
has no donor in this measurement.  It is reported as `KO` here, and the `harq` row is printed as not-applicable -- the
distinction needs measure_harq.py's donor pass, which the full-leg report has.  The other three segments are exact:
`easy` is a CPU decode in <=2 LDPC iterations (the model can at best tie), `self_hard` is a CPU decode in >=3 (the
cliff), and `KO` is a unit the classical chain never decoded (every model bit is net gain).

Usage:
  segment_ruler.py <arm.csv> <ruler_index.csv> [--corpus <dir>]

With --corpus the tool also cross-tabulates the SELF_HARD segment by modulation and by width, because that is the one
segment that carries the model's deficit (easy ties by construction, KO is net gain, harq needs a donor pass).
"""
import csv
import os
import sys


WIDTH_BUCKETS = (("<=3", 0, 3), ("<=8", 4, 8), ("<=24", 9, 24), (">24", 25, 10**9))


def geometry(corpus, unit):
    mod, rb = "?", 0
    try:
        with open(os.path.join(corpus, unit + ".txt")) as handle:
            for line in handle:
                if line.startswith("modulation="):
                    mod = line.split("=", 1)[1].strip()
                elif line.startswith("alloc_nof_rb="):
                    rb = int(line.split("=", 1)[1])
    except OSError:
        pass
    return mod, rb


def width_bucket(rb):
    for name, lo, hi in WIDTH_BUCKETS:
        if lo <= rb <= hi:
            return name
    return "?"


def main():
    argv = list(sys.argv[1:])
    corpus = ""
    if "--corpus" in argv:
        k = argv.index("--corpus")
        corpus = argv[k + 1]
        del argv[k:k + 2]
    arm_path, index_path = argv[0], argv[1]
    index = {r["unit"]: r for r in csv.DictReader(open(index_path))}
    arm = {r["unit"]: int(r["bits"] or 0) for r in csv.DictReader(open(arm_path)) if r["status"] == "OK"}
    segments = {"easy": {"units": 0, "cpu": 0, "model": 0},
                "self_hard": {"units": 0, "cpu": 0, "model": 0},
                "harq": {"units": 0, "cpu": 0, "model": 0},
                "KO": {"units": 0, "cpu": 0, "model": 0}}
    for unit, row in index.items():
        if unit not in arm and row.get("crc") != "OK":
            # A unit the arm did not run (should not happen for a complete ruler) is not counted as a model failure.
            pass
        if row.get("crc") == "OK":
            segment = "easy" if int(float(row.get("iterations") or 0)) <= 2 else "self_hard"
            cpu = int(float(row.get("tbs_bytes") or 0)) * 8
        else:
            segment = "KO"
            cpu = 0
        entry = segments[segment]
        entry["units"] += 1
        entry["cpu"] += cpu
        entry["model"] += arm.get(unit, 0)
    print(f"{'segment':10s} {'units':>6s} {'cpu bits':>12s} {'model bits':>12s} {'delta':>12s}")
    total_cpu = total_model = 0
    for name in ("easy", "self_hard", "harq", "KO"):
        entry = segments[name]
        total_cpu += entry["cpu"]
        total_model += entry["model"]
        note = "  (not in a self-only ruler)" if name == "harq" else ""
        print(f"{name:10s} {entry['units']:6d} {entry['cpu']:12d} {entry['model']:12d} "
              f"{entry['model'] - entry['cpu']:+12d}{note}")
    print(f"{'total':10s} {'':>6s} {total_cpu:12d} {total_model:12d} {total_model - total_cpu:+12d}")
    if corpus:
        # THE DEFICIT'S OWN SHAPE. Only self_hard can carry it (easy ties, KO is gain), so the cross-tab answers the
        # question the total cannot: is it 256QAM x <=8 PRB, or spread over modulations?
        for axis in ("modulation", "width", "prb"):
            groups = {}
            for unit, row in index.items():
                if row.get("crc") != "OK" or int(float(row.get("iterations") or 0)) <= 2:
                    continue
                mod, rb = geometry(corpus, unit)
                if axis == "modulation":
                    key = mod
                elif axis == "width":
                    key = width_bucket(rb)
                else:
                    # THE EXACT PRB SPLIT.  The tool's width buckets are 0-3 / 4-8 / 9-24 / >24, so `<=8` does NOT
                    # mean "1-8 inclusive"; this axis is what disambiguates the Layer-1 expert cut (<=8) from the
                    # bucket label.  Printed only for self_hard, the one segment that can carry a deficit.
                    key = f"{rb} PRB" if rb <= 8 else ("9-24 PRB" if rb <= 24 else ">24 PRB")
                entry = groups.setdefault(key, {"units": 0, "cpu": 0, "model": 0})
                entry["units"] += 1
                entry["cpu"] += int(float(row.get("tbs_bytes") or 0)) * 8
                entry["model"] += arm.get(unit, 0)
            print(f"  self_hard by {axis}:")
            for key in sorted(groups):
                entry = groups[key]
                print(f"    {key:8s} {entry['units']:6d} units  cpu {entry['cpu']:10d}  model {entry['model']:10d}  "
                      f"delta {entry['model'] - entry['cpu']:+10d}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
