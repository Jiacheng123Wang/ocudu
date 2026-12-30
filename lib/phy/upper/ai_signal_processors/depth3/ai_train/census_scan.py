#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""Fine census of a mother set: PRB x SNR x modulation x iterations x population.

WHY IT LIVES HERE. The extraction memo (s2w2v1_dataset_extraction_memo.md) has always named
`scan_w2.py` / `scan_s2_amc.py` as the tool that measures per-bin availability before a draw, and those
were /tmp throwaways: they are gone, and the only surviving copy of the logic is the `scan_meta()` /
`scan()` function embedded in make_s2w2v1.py / make_s2w2v4.py, which cannot be run on its own. The
quota step (memo section 11) needs availability per bin, including the iteration tier, so this tool
takes over that job and lives in the tree.

BANDS ARE THE s2w2v5 ONES. 11 SNR bands (<0 / 0-6 / 6-10 / 10-14 / 14-18 / 18-20 / 20-22 / 22-24 /
24-26 / 26-30 / >=30) and the 4 widths (<=3 / 4-8 / 9-24 / >24 PRB), exactly the definition the
extraction and every table in memo sections 9 and 11 use. Iterations are split into the difficulty
tiers the memo names (1-6 easy, 7-10, 11-15, 16-20 hard); `--iter-exact` gives the raw histogram.

USAGE
  census_scan.py [--dir DIR] [--pattern GLOB] [--csv OUT] [--json OUT] [--prb exact|width] [--iter-exact] [--tables]

  --dir        mother-set directory (default /mnt/corpus/datasets_full_s2_mcs)
  --pattern    which npz files to read (default *.npz)
  --csv        one row per (modulation, width, iterations, SNR, population)
  --json       the same counts plus totals, for a quota script to read
  --prb exact  bin by the literal PRB count (1..51) instead of the 4 width bands
  --tables     print the 176-cell self/harq table for each iteration tier

Population comes from the file-name suffix (`_self.npz` / `_harq.npz`); the npz `source` field is 0
for every sample. The mother set has already passed the ingest quality gate, so this census counts
what a draw can actually see; extraction still applies quality_gates.py on top.
"""
import argparse
import collections
import csv
import glob
import json
import os
import sys

import numpy as np

SNR_BANDS = [("<0", None, 0.0), ("0-6", 0.0, 6.0), ("6-10", 6.0, 10.0), ("10-14", 10.0, 14.0),
             ("14-18", 14.0, 18.0), ("18-20", 18.0, 20.0), ("20-22", 20.0, 22.0),
             ("22-24", 22.0, 24.0), ("24-26", 24.0, 26.0), ("26-30", 26.0, 30.0), (">=30", 30.0, None)]
WIDTHS = [("<=3", 1, 3), ("4-8", 4, 8), ("9-24", 9, 24), (">24", 25, 51)]
ITER_TIERS = [("1-6", 1, 6), ("7-10", 7, 10), ("11-15", 11, 15), ("16-20", 16, 20)]
MODS = {2: "QPSK", 4: "16QAM", 6: "64QAM", 8: "256QAM"}


def snr_band(v):
    for name, lo, hi in SNR_BANDS:
        if (lo is None or v >= lo) and (hi is None or v < hi):
            return name
    return ">=30"


def width_band(prb):
    for name, lo, hi in WIDTHS:
        if lo <= prb <= hi:
            return name
    return ">24"


def iter_band(it, exact):
    if exact:
        return str(it)
    for name, lo, hi in ITER_TIERS:
        if lo <= it <= hi:
            return name
    return "<1" if it < 1 else ">20"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dir", default="/mnt/corpus/datasets_full_s2_mcs")
    ap.add_argument("--pattern", default="*.npz")
    ap.add_argument("--csv", default="")
    ap.add_argument("--json", default="")
    ap.add_argument("--prb", choices=("width", "exact"), default="width")
    ap.add_argument("--iter-exact", action="store_true")
    ap.add_argument("--tables", action="store_true")
    args = ap.parse_args()

    files = sorted(glob.glob(os.path.join(args.dir, args.pattern)))
    if not files:
        raise SystemExit(f"no .npz matching {args.pattern} in {args.dir}")

    bins = collections.Counter()          # (mod, prb_key, iter_key, snr, pop) -> n
    per_pop = collections.Counter()
    per_mod = collections.Counter()
    per_iter = collections.Counter()
    per_prb = collections.Counter()
    skipped = 0
    for i, path in enumerate(files, 1):
        name = os.path.basename(path)
        pop = "harq" if name.endswith("_harq.npz") else "self"
        try:
            with np.load(path, allow_pickle=False) as z:
                qm = np.asarray(z["qm"], dtype=np.int64)
                prb = np.asarray(z["alloc_nof_prb"], dtype=np.int64)
                snr = np.asarray(z["snr_nominal"], dtype=np.float64)
                it = np.asarray(z["iterations"], dtype=np.int64)
        except Exception as exc:                     # noqa: BLE001 - a broken file must not stop the census
            print(f"SKIP {name}: {exc}", file=sys.stderr)
            skipped += 1
            continue
        for q, p, s, n in zip(qm, prb, snr, it):
            mod = MODS.get(int(q))
            if mod is None or not np.isfinite(s):
                continue
            pk = str(int(p)) if args.prb == "exact" else width_band(int(p))
            ik = iter_band(int(n), args.iter_exact)
            bins[(mod, pk, ik, snr_band(float(s)), pop)] += 1
            per_pop[pop] += 1
            per_mod[mod] += 1
            per_iter[ik] += 1
            per_prb[pk] += 1
        if i % 200 == 0:
            print(f"  {i}/{len(files)} files", file=sys.stderr)

    total = sum(per_pop.values())
    print(f"files {len(files)}  skipped {skipped}  samples {total:,}")
    print("population: " + "  ".join(f"{p} {per_pop[p]:,}" for p in ("self", "harq")))
    print("modulation: " + "  ".join(f"{m} {per_mod[m]:,}" for m in MODS.values()))
    print("iterations: " + "  ".join(f"{k} {v:,}" for k, v in sorted(per_iter.items())))
    print("width:      " + "  ".join(f"{k} {per_prb[k]:,}" for k, _lo, _hi in WIDTHS))

    if args.tables:
        iters = [k for k in sorted(per_iter) if k not in ("<1", ">20")]
        for ik in iters:
            print(f"\nbin table for iterations {ik} (self/harq)")
            print(f"{'mod':6s} {'width':5s} " + " ".join(f"{s[0]:>15s}" for s in SNR_BANDS))
            for mod in MODS.values():
                for wname, _lo, _hi in WIDTHS:
                    cells = []
                    for sname, _a, _b in SNR_BANDS:
                        a = bins.get((mod, wname, ik, sname, "self"), 0)
                        b = bins.get((mod, wname, ik, sname, "harq"), 0)
                        cells.append(f"{a:>7,d}/{b:<7,d}")
                    print(f"{mod:6s} {wname:5s} " + " ".join(cells))

    if args.csv:
        with open(args.csv, "w", newline="") as fh:
            out = csv.writer(fh)
            out.writerow(["modulation", "width", "iterations", "snr", "population", "samples"])
            for k in sorted(bins):
                out.writerow([*k, bins[k]])
        print(f"wrote {args.csv}")

    if args.json:
        payload = {"total": total, "per_pop": dict(per_pop), "per_mod": dict(per_mod),
                   "per_iter": dict(per_iter), "per_width": dict(per_prb),
                   "bins": [{"mod": k[0], "width": k[1], "iterations": k[2], "snr": k[3],
                             "population": k[4], "samples": v} for k, v in sorted(bins.items())]}
        with open(args.json, "w") as fh:
            json.dump(payload, fh)
        print(f"wrote {args.json}")


if __name__ == "__main__":
    main()
