#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

"""QC an existing s2w2-style dataset for TB/capture-mismatched and noise-mismatched rows.

WHY.  The 2026-12-07 v4a incident showed that rows built from a wrong TB/capture pair
(pilot_ls_ratio 0.80-0.92, sigma2/r^2 0.5-1.2) had passed into the mother set and then into
the training sets, because every selector read only snr_nominal.  This script checks a built
dataset after the fact:

  Gate A (the reliable TB-mismatch detector).  For 256QAM 2-PRB 20-26 dB rows, map
  (source,file,row) from selection.csv back to the mother npz and require
  pilot_ls_ratio in [0.98, 1.02].  Needs selection.csv; a dataset without one (v2) cannot
  be Gate-A checked here.

  Gate B (broader noise/label mismatch).  delta_db = -10*log10(sigma2_over_r2) - snr_nominal;
  per (source,mod,width) median/MAD, flag |delta - median| > max(6*MAD, 3 dB).  Also prints
  the calibration-free count delta_db < -10 dB (TB mismatch lands near -20 dB).

Usage:
  dataset_qc.py <dataset_dir> [<dataset_dir> ...]
"""
import collections, csv, os, sys
import numpy as np

MOD = {2: "QPSK", 4: "16QAM", 6: "64QAM", 8: "256QAM"}


def width_of(p):
    return "<=3" if p <= 3 else "4-8" if p <= 8 else "9-24" if p <= 24 else ">24"


def check(name, d):
    q = np.load(d + "/qm.npy"); p = np.load(d + "/alloc_nof_prb.npy").astype(int)
    s = np.load(d + "/snr_nominal.npy").astype(float); sg = np.load(d + "/sigma2_over_r2.npy").astype(float)
    n = len(q)
    selpath = d + "/selection.csv"
    sel = list(csv.DictReader(open(selpath))) if os.path.exists(selpath) else None
    def _src(r):
        if not r:
            return "?"
        name = r["source"]
        for known in ("w2", "s2_amc", "s2_mcs"):
            if known in name:
                return known
        return name

    source = np.array([_src(r) for r in sel]) if sel else np.array(["?"] * n)
    delta = -10.0 * np.log10(np.clip(sg, 1e-8, None)) - s
    ok_b = np.ones(n, bool)
    groups = collections.defaultdict(list)
    for i in range(n):
        key = (source[i], MOD[int(q[i])], width_of(int(p[i]))) if sel else (MOD[int(q[i])], width_of(int(p[i])))
        groups[key].append(i)
    for key, idxs in groups.items():
        if len(idxs) < 100:
            continue
        v = delta[idxs]; med = float(np.median(v)); mad = float(np.median(np.abs(v - med)))
        m = np.zeros(n, bool); m[idxs] = True
        ok_b &= ~m | (np.abs(delta - med) <= max(6.0 * mad, 3.0))
    bad_a = np.zeros(n, bool); n_a = 0
    if sel:
        idx = [i for i in range(n) if q[i] == 8 and p[i] == 2 and 20 <= s[i] < 26]
        n_a = len(idx)
        by_file = collections.defaultdict(list)
        for i in idx:
            r = sel[i]; by_file[(r["source"], r["file"])].append((i, int(r["row"])))
        cache = {}
        for (src, f), items in by_file.items():
            key = (src, f)
            if key not in cache:
                try:
                    z = np.load("/mnt/corpus/" + src + "/" + f, allow_pickle=True)
                    cache[key] = np.asarray(z["pilot_ls_ratio"], float); z.close()
                except OSError:
                    cache[key] = None
            plr = cache[key]
            if plr is None:
                continue
            for i, r in items:
                if not (0.98 <= float(plr[r]) <= 1.02):
                    bad_a[i] = True
    large = delta < -10.0
    print(f"=== {name}: N={n}  GateA(256Q 2PRB, {n_a} rows)={int(bad_a.sum())}  GateB={int((~ok_b).sum())}  delta<-10dB={int(large.sum())}")
    if n_a:
        print("   GateA by source:", dict(collections.Counter(source[i] for i in np.where(bad_a)[0])))
    if (~ok_b).any():
        by = collections.Counter((MOD[int(q[i])], width_of(int(p[i])), source[i]) for i in np.where(~ok_b)[0])
        for k, v in sorted(by.items(), key=lambda x: -x[1])[:6]:
            print(f"   GateB {k[0]:6s} {k[1]:5s} {k[2]:6s} {v}")
    return dict(name=name, n=n, gate_a=int(bad_a.sum()), gate_b=int((~ok_b).sum()), large=int(large.sum()))


if __name__ == "__main__":
    for d in sys.argv[1:]:
        check(os.path.basename(d.rstrip("/")), d)
