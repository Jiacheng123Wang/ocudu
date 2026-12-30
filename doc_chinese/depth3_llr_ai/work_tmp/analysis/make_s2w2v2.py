#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

"""Build datasets_s2w2v2 = a proportional 1/4 subsample of datasets_s2w2v1.

The strata are (PRB, SNR band, qm, iterations band), so every cell keeps its
share: the cliff band, the hard layers, and the width/modulation mix all shrink
by the same 4x. Sampling is without replacement inside each stratum and the
result is sorted by original row for locality. `bits`/`tb_bits` keep the
s2w2v1 global widths (7344 / 6787) and only the selected rows are copied.
"""
import collections
import json
import os

import numpy as np

V = "/home/jwang/work/ai_phy_train/data/datasets_s2w2v1"
O = "/home/jwang/work/ai_phy_train/data/datasets_s2w2v2"
FRAC = 0.25
SEED = 20261204
BANDS = [(-1e9, 20, "<20"), (20, 22, "20-22"), (22, 24, "22-24"),
         (24, 26, "24-26"), (26, 28, "26-28"), (28, 1e9, "28+")]
ARRAYS = ["X", "H", "bits", "tb_bits", "nof_bits", "nof_tb_bits", "alloc_first_prb", "alloc_nof_prb",
          "dmrs_bitmap", "qm", "sigma2_over_r2", "snr_nominal", "rnti", "n_id", "rv",
          "uci_nof_harq_ack", "uci_ack_re", "uci_ack_rvd_re", "uci_csi1_re", "iterations", "iterations_max"]


def band(x):
    for lo, hi, n in BANDS:
        if lo <= x < hi:
            return n
    return "28+"


def ib(i):
    return "1-6" if i <= 6 else ("7-10" if i <= 10 else ("11-15" if i <= 15 else "16-20"))


q = np.load(V + "/qm.npy"); p = np.load(V + "/alloc_nof_prb.npy"); s = np.load(V + "/snr_nominal.npy")
it = np.load(V + "/iterations.npy")
N = len(q)
# QUALITY GATE B (2026-12-07, incident m139): the v1 dataset carries sigma2_over_r2; when
# pilot_ls_ratio is absent Gate A is skipped (the field is not in the v1 array set), but the
# data-aided noise vs CE-SNR consistency is enough to drop TB/capture-mismatched rows.
import quality_gates as QG
sm = np.load(V + "/sigma2_over_r2.npy")
plr = np.load(V + "/pilot_ls_ratio.npy") if os.path.exists(V + "/pilot_ls_ratio.npy") else np.ones(N)
MOD = {2: "QPSK", 4: "16QAM", 6: "64QAM", 8: "256QAM"}
mods = [MOD[int(x)] for x in q]; prbs = [int(x) for x in p]; snrs = [float(x) for x in s]
calib = QG.calibrate(mods, prbs, snrs, plr, sm)
print("quality calib:", QG.describe(calib), flush=True)
ok = QG.gate_mask(mods, prbs, snrs, plr, sm, calib)
n_rej = int((~ok).sum())
keep = np.where(ok)[0]
print(f"quality gates: rejected {n_rej}/{N} rows, kept {len(keep)}", flush=True)
strata = collections.defaultdict(list)
for i in keep:
    strata[(int(p[i]), band(float(s[i])), int(q[i]), ib(int(it[i])))].append(int(i))

rng = np.random.default_rng(SEED)
sel = []
for key, idxs in strata.items():
    k = max(1, int(round(len(idxs) * FRAC)))
    k = min(k, len(idxs))
    sel.extend(int(x) for x in rng.choice(np.array(idxs), size=k, replace=False))
sel = np.array(sorted(sel), dtype=np.int64)
print("rows", N, "->", len(sel), "strata", len(strata), flush=True)

os.makedirs(O, exist_ok=True)
for a in ARRAYS:
    src = np.load(V + "/" + a + ".npy", mmap_mode="r")
    if a in ("X", "H", "bits", "tb_bits"):
        out = np.lib.format.open_memmap(O + "/" + a + ".npy", mode="w+", dtype=src.dtype,
                                        shape=(len(sel),) + src.shape[1:])
        step = 4096
        for i in range(0, len(sel), step):
            out[i:i + step] = src[sel[i:i + step]]
        out.flush()
    else:
        np.save(O + "/" + a + ".npy", np.asarray(src)[sel])
    print("wrote", a, flush=True)

units = np.load(V + "/units.npy", allow_pickle=True)[sel]
np.save(O + "/units.npy", units)
json.dump({"source": "datasets_s2w2v1", "fraction": FRAC, "seed": SEED,
           "source_rows": int(N), "selected": int(len(sel)),
           "strata": len(strata), "arrays": ARRAYS},
          open(O + "/manifest.json", "w"), indent=1)
print("DONE", len(sel), flush=True)
