#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

"""Build the s2w2v1 training set at 3x w2v3c (550,872 rows) from the w2 + s2_amc Cap20 mother sets.

3x budget:
  * full-band base   485,872  -- w2v3c's qm/PRB/SNR cell distribution, all modulations/widths
  * cliff band        20,000  -- 4-5 PRB x 24-26 dB x 256QAM; iterations 7-20 at >=50%
  * hard band         10,000  -- all PRB, iterations 7-10/11-15/16-20 at 3:2:1
  * >8 PRB            20,000  -- 256QAM 9-51 PRB, w2v3c's >8 distribution
  * easy anchors      15,000  -- iterations 1-6, no repeat
  * total            550,872  -- = 3 x w2v3c (183,624)

The two mother sets are different capture batches (no cross-set duplicates); rows are
de-duplicated by unit inside each set. Output is written to datasets_s2w2v1, one .npy per
array, plus manifest.json and selection.csv.
"""
import collections
import csv
import glob
import json
import os

import numpy as np

W = "/mnt/corpus/datasets_full_w2"
S = "/mnt/corpus/datasets_full_s2_amc"
V = "/home/jwang/work/ai_phy_train/data/datasets_train_w2v3c"
O = "/home/jwang/work/ai_phy_train/data/datasets_s2w2v1"
TOTAL = 550_872
BASE = 485_872
CLIFF = 20_000
HARD = 10_000
WIDE = 20_000
EASY = 15_000
SEED = 20261204

BANDS = [(-1e9, 20, "<20"), (20, 22, "20-22"), (22, 24, "22-24"),
         (24, 26, "24-26"), (26, 28, "26-28"), (28, 1e9, "28+")]


def band(s):
    for lo, hi, name in BANDS:
        if lo <= s < hi:
            return name
    return "28+"


def it_band(i):
    if i <= 6:
        return "1-6"
    if i <= 10:
        return "7-10"
    if i <= 15:
        return "11-15"
    return "16-20"


MOD = {2: "QPSK", 4: "16QAM", 6: "64QAM", 8: "256QAM"}


def scan_meta(root):
    """Return one record per row: (set, file, row, qm, prb, snr_band, iter_band, src).

    Also returns the numeric SNR, `pilot_ls_ratio` and `sigma2_over_r2`, aligned with the
    records, so the quality gates (quality_gates.py) can filter the pool before selection.
    """
    recs = []; snr_num = []; plrs = []; sigmas = []
    for f in sorted(glob.glob(root + "/*.npz")):
        z = np.load(f, allow_pickle=True)
        q = np.asarray(z["qm"]); p = np.asarray(z["alloc_nof_prb"]).astype(int)
        s = np.asarray(z["snr_nominal"], dtype=float)
        it = np.asarray(z["iterations"]).astype(int)
        sv = np.asarray(z["source"]).astype(str) if "source" in z else np.array(["?"] * len(q))
        zplr = np.asarray(z["pilot_ls_ratio"], dtype=float)
        zsg = np.asarray(z["sigma2_over_r2"], dtype=float)
        for r in range(len(q)):
            recs.append((root, os.path.basename(f), r, int(q[r]), int(p[r]), band(s[r]), it_band(it[r]), sv[r]))
            snr_num.append(float(s[r])); plrs.append(float(zplr[r])); sigmas.append(float(zsg[r]))
        z.close()
        if len(recs) % 500_000 < 5_000:
            print(f"scan {root}: {len(recs)} rows", flush=True)
    return recs, snr_num, plrs, sigmas


print("scanning w2 ...", flush=True)
rw, snrw, plrw, sigw = scan_meta(W)
print("scanning s2_amc ...", flush=True)
rs, snrs, plrs, sigs = scan_meta(S)
recs = rw + rs; snr_num = snrw + snrs; plrs = plrw + plrs; sigmas = sigw + sigs
print("total rows", len(recs), flush=True)

# QUALITY GATES (2026-12-07, incident m139): reject TB/capture-mismatched rows before any
# candidate pool is built.  Both fields are in the mother, so this needs no rebuild.
import quality_gates as QG
mods = [MOD[r[3]] for r in recs]; prbs = [r[4] for r in recs]
calib = QG.calibrate(mods, prbs, snr_num, plrs, sigmas)
print("quality calib:", QG.describe(calib), flush=True)
ok = QG.gate_mask(mods, prbs, snr_num, plrs, sigmas, calib)
n_all = len(ok); n_rej = int((~ok).sum())
recs = [r for r, k in zip(recs, ok) if k]
snr_num = [x for x, k in zip(snr_num, ok) if k]
plrs = [x for x, k in zip(plrs, ok) if k]
sigmas = [x for x, k in zip(sigmas, ok) if k]
print(f"quality gates: rejected {n_rej}/{n_all} rows, kept {len(recs)}", flush=True)

# --- w2v3c cell distribution (the deployment reference) ---
qw = np.load(V + "/qm.npy"); pw = np.load(V + "/alloc_nof_prb.npy"); sw = np.load(V + "/snr_nominal.npy")
cell_ref = collections.Counter()
for i in range(len(qw)):
    cell_ref[(int(pw[i]), band(float(sw[i])), int(qw[i]))] += 1
n_ref = len(qw)

# --- bucket rows by cell and difficulty ---
by_cell = collections.defaultdict(list)
for idx, (root, f, r, q, p, b, ib, sc) in enumerate(recs):
    by_cell[(p, b, q)].append((idx, ib))
rng = np.random.default_rng(SEED)
chosen = set()


def take(candidates, k):
    if not candidates or k <= 0:
        return []
    if len(candidates) <= k:
        return list(candidates)
    return list(rng.choice(np.array(candidates, dtype=np.int64), size=k, replace=False))


# A. full-band base: scale the w2v3c cell distribution to BASE
for cell, ref in cell_ref.items():
    k = int(round(BASE * ref / n_ref))
    if k <= 0:
        continue
    cand = [idx for idx, _ in by_cell.get(cell, [])]
    for idx in take(cand, k):
        chosen.add(int(idx))

# B. cliff: 4-5 PRB x 24-26 x 256, iterations 7-20 at >=50%
cliff_cell = (4, "24-26", 8)
cliff_hard = [idx for idx, ib in by_cell.get(cliff_cell, []) if ib != "1-6"]
cliff_easy = [idx for idx, ib in by_cell.get(cliff_cell, []) if ib == "1-6"]
k_hard = min(len(cliff_hard), CLIFF // 2)
k_easy = CLIFF - k_hard
for idx in take(cliff_hard, k_hard) + take(cliff_easy, k_easy):
    chosen.add(int(idx))
# also allow PRB 5 (the same cliff band)
cliff5 = (5, "24-26", 8)
h5 = [idx for idx, ib in by_cell.get(cliff5, []) if ib != "1-6"]
e5 = [idx for idx, ib in by_cell.get(cliff5, []) if ib == "1-6"]
need = CLIFF - sum(1 for idx in chosen if recs[idx][4] in (4, 5) and recs[idx][5] == "24-26" and recs[idx][3] == 8)
if need > 0:
    for idx in take(h5, min(len(h5), need // 2)) + take(e5, max(0, need - min(len(h5), need // 2))):
        chosen.add(int(idx))

# C. hard band: all PRB, iterations 7-20, 3:2:1, 10K
hard_by = collections.defaultdict(list)
for idx, (root, f, r, q, p, b, ib, sc) in enumerate(recs):
    if ib != "1-6":
        hard_by[ib].append(idx)
for ib, share in (("7-10", 5), ("11-15", 3), ("16-20", 2)):
    k = HARD * share // 10
    for idx in take(hard_by[ib], k):
        chosen.add(int(idx))

# D. >8 PRB 256QAM, w2v3c's >8 distribution
wide_cell = collections.Counter()
for i in range(len(qw)):
    if int(qw[i]) == 8 and int(pw[i]) > 8:
        wide_cell[(int(pw[i]), band(float(sw[i])))] += 1
n_wide = sum(wide_cell.values()) or 1
wide_by = collections.defaultdict(list)
for idx, (root, f, r, q, p, b, ib, sc) in enumerate(recs):
    if q == 8 and p > 8:
        wide_by[(p, b)].append(idx)
for cell, ref in wide_cell.items():
    k = int(round(WIDE * ref / n_wide))
    if k <= 0:
        continue
    for idx in take(wide_by.get(cell, []), k):
        chosen.add(int(idx))

# E. easy anchors
easy_pool = [idx for idx, (root, f, r, q, p, b, ib, sc) in enumerate(recs) if ib == "1-6"]
for idx in take(easy_pool, min(EASY, len(easy_pool))):
    chosen.add(int(idx))

# de-duplicate by unit inside each set
uniq = {}
for idx in sorted(chosen):
    root, f, r, q, p, b, ib, sc = recs[idx]
    key = (root, f, r)
    uniq[key] = idx
sel = sorted(uniq.values())
print("selected", len(sel), flush=True)

# --- write ---
ARRAYS = ["X", "H", "bits", "tb_bits", "nof_bits", "nof_tb_bits", "alloc_first_prb", "alloc_nof_prb",
          "dmrs_bitmap", "qm", "sigma2_over_r2", "snr_nominal", "rnti", "n_id", "rv",
          "uci_nof_harq_ack", "uci_ack_re", "uci_ack_rvd_re", "uci_csi1_re", "iterations", "iterations_max"]
os.makedirs(O, exist_ok=True)
# per source-set and per file row lists
by_file = collections.defaultdict(list)
for idx in sel:
    root, f, r, q, p, b, ib, sc = recs[idx]
    by_file[(root, f)].append(r)

# THE VARIABLE-LENGTH ARRAYS NEED A GLOBAL WIDTH. `bits`/`tb_bits` carry one row per sample whose
# second dimension is nof_tb_bits, which differs between captures (1440 vs 1080). Preallocating on the
# first file's shape fails on every later file with a different length, so the width is the max over all
# selected files and the short rows are zero-padded to it (the valid length is still `nof_bits`/
# `nof_tb_bits`, which the trainer reads).
VLEN = {}
for a in ("bits", "tb_bits"):
    mx = 0
    for (root, f) in by_file:
        z = np.load(os.path.join(root, f), allow_pickle=True)
        if a in z:
            mx = max(mx, int(np.asarray(z[a]).shape[1]))
        z.close()
    VLEN[a] = mx
    print("global width", a, mx, flush=True)
# stream the arrays: for each output array, read each source npz and copy the selected rows
for a in ARRAYS:
    written = 0
    out = None
    for (root, f), rows in by_file.items():
        z = np.load(os.path.join(root, f), allow_pickle=True)
        if a not in z:
            z.close()
            continue
        vals = np.asarray(z[a])[rows]
        if out is None:
            width = (VLEN[a],) if a in VLEN else vals.shape[1:]
            out = np.lib.format.open_memmap(os.path.join(O, a + ".npy"), mode="w+", dtype=vals.dtype,
                                            shape=(len(sel),) + width)
        if a in VLEN:
            out[written:written + len(rows), :vals.shape[1]] = vals   # zero-padded to the global width
        else:
            out[written:written + len(rows)] = vals
        written += len(rows)
        z.close()
    if out is not None:
        out.flush()
    print("wrote", a, "rows", written, flush=True)
# units: the source unit for each selected row (position map, not a linear scan)
pos = {recs[idx][:3]: i for i, idx in enumerate(sel)}
units = np.empty(len(sel), dtype=object)
for (root, f), rows in by_file.items():
    z = np.load(os.path.join(root, f), allow_pickle=True)
    u = np.asarray(z["unit"])[rows]
    for j, r in enumerate(rows):
        units[pos[(root, f, r)]] = u[j]
    z.close()
np.save(os.path.join(O, "units.npy"), units)
json.dump({"total": len(sel), "budget": TOTAL, "base": BASE, "cliff": CLIFF, "hard": HARD,
           "wide": WIDE, "easy": EASY, "seed": SEED,
           "sources": {"w2": len(rw), "s2_amc": len(rs)}},
          open(os.path.join(O, "manifest.json"), "w"), indent=1)
with open(os.path.join(O, "selection.csv"), "w", newline="") as fh:
    wr = csv.writer(fh)
    wr.writerow(["source", "file", "row", "qm", "prb", "snr_band", "iter_band"])
    for idx in sel:
        root, f, r, q, p, b, ib, sc = recs[idx]
        wr.writerow([os.path.basename(root), f, r, q, p, b, ib])
print("DONE", len(sel), flush=True)
