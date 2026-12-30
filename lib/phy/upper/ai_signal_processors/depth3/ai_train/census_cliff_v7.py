#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""Cliff/hard census for the v7/v8 targeted supplement.

cliff  = 256QAM x PRB 4-5 x 24-26 dB   (the BLER cliff band of the v1/v5 design)
hard   = the same band with iterations in 7-10 / 11-15 / 16-20
region = 256QAM x PRB 38-51 x 24-30 dB  (the A10 regression region)
Also reports the same cells by exact PRB 4,5,6 and by iterations bins 1-6.
"""
import glob, json, os
import numpy as np

CORPORA = {"w2": "/mnt/corpus/datasets_full_w2",
           "s2_amc": "/mnt/corpus/datasets_full_s2_amc",
           "s2_mcs": "/mnt/corpus/datasets_full_s2_mcs"}
acc = {}

def add(key, value):
    acc[key] = acc.get(key, 0) + int(value)

for name, d in CORPORA.items():
    for f in sorted(glob.glob(os.path.join(d, "*.npz"))):
        try:
            z = np.load(f, mmap_mode="r")
            prb = np.asarray(z["alloc_nof_prb"]).astype(np.int64)
            qm = np.asarray(z["qm"])
            snr = np.asarray(z["snr_nominal"]).astype(np.float64)
            it = np.asarray(z["iterations"]).astype(np.int64)
            itmax = np.asarray(z["iterations_max"]).astype(np.int64)
            rv = np.asarray(z["rv"])
        except Exception:
            continue
        ok = np.isfinite(snr) & (it <= itmax)
        q8 = (qm == 8) & ok
        cliff = q8 & (prb >= 4) & (prb <= 5) & (snr >= 24) & (snr < 26)
        add("cliff_total", cliff.sum())
        for lo, hi in ((1, 6), (7, 10), (11, 15), (16, 20)):
            add(f"cliff_it{lo}-{hi}", (cliff & (it >= lo) & (it <= hi)).sum())
        for p in (4, 5, 6):
            m = q8 & (prb == p) & (snr >= 24) & (snr < 26)
            add(f"p{p}_24-26", m.sum())
            add(f"p{p}_24-26_hard", (m & (it >= 7) & (it <= 20)).sum())
        region = q8 & (prb >= 38) & (prb <= 51) & (snr >= 24) & (snr <= 30) & (rv == 0)
        add("region_total", region.sum())
        add("region_hard", (region & (it >= 7) & (it <= 20)).sum())
        add("region_p51", (q8 & (prb == 51) & (snr >= 24) & (snr <= 30) & (rv == 0)).sum())
print(json.dumps(acc, indent=1))
