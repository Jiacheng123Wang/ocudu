#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""Per-deployment-bucket census across the three mother corpora.

bucket(PRB) = smallest of {108,180,252,324,396,468,540,612} covering 12*PRB+96.
Reports, per corpus and per bucket: rows, 256QAM rows, 256QAM x 24-30 dB,
and that with rv=0.  Metadata only (mmap); never reads X/H.
"""
import glob, os, json
import numpy as np

BUCKETS = [108, 180, 252, 324, 396, 468, 540, 612]
CORPORA = {
    "w2":     "/mnt/corpus/datasets_full_w2",
    "s2_amc": "/mnt/corpus/datasets_full_s2_amc",
    "s2_mcs": "/mnt/corpus/datasets_full_s2_mcs",
}

def bucket_of(prb):
    need = 12 * prb + 96
    for b in BUCKETS:
        if b >= need:
            return b
    return 612

# map PRB 1..51 -> bucket index, then bincount per file with that mapping
P2B = np.array([bucket_of(n) for n in range(0, 52)], dtype=np.int64)
BIDX = {b: i for i, b in enumerate(BUCKETS)}
P2I = np.array([BIDX[P2B[min(n, 51)]] for n in range(0, 52)], dtype=np.int64)

out = {}
for name, d in CORPORA.items():
    acc = np.zeros((len(BUCKETS), 4), dtype=np.int64)
    files = sorted(glob.glob(os.path.join(d, "*.npz")))
    print(f"# {name}: {len(files)} npz", flush=True)
    for i, f in enumerate(files, 1):
        try:
            z = np.load(f, mmap_mode="r")
            prb = np.asarray(z["alloc_nof_prb"]).astype(np.int64)
            qm = np.asarray(z["qm"])
            snr = np.asarray(z["snr_nominal"])
            rv = np.asarray(z["rv"])
            idx = P2I[np.clip(prb, 0, 51)]
            m8 = qm == 8
            mhi = (snr >= 24.0) & (snr <= 30.0)
            mrv = rv == 0
            acc[:, 0] += np.bincount(idx, minlength=len(BUCKETS))
            acc[:, 1] += np.bincount(idx[m8], minlength=len(BUCKETS))
            acc[:, 2] += np.bincount(idx[m8 & mhi], minlength=len(BUCKETS))
            acc[:, 3] += np.bincount(idx[m8 & mhi & mrv], minlength=len(BUCKETS))
        except Exception as e:
            print(f"  ERR {os.path.basename(f)}: {str(e)[:80]}", flush=True)
        if i % 200 == 0:
            print(f"  {name}: {i}/{len(files)}", flush=True)
    out[name] = acc.tolist()
    print(f"{name} total rows {int(acc[:,0].sum())}", flush=True)

json.dump({"buckets": BUCKETS, "data": out}, open(os.path.expanduser("~/work/ai_phy_train/census_prb_buckets.json"), "w"), indent=1)
print("BUCKET  " + "  ".join(f"{b:>8}" for b in BUCKETS), flush=True)
for name in CORPORA:
    a = np.array(out[name])
    for col, lab in enumerate(("rows", "256QAM", "q8x24-30", "q8x24-30xrv0")):
        print(f"{name:6s} {lab:14s} " + "  ".join(f"{int(v):>8}" for v in a[:, col]), flush=True)
