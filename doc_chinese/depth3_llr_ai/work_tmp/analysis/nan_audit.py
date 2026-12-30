#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

"""Full NaN/Inf audit of a depth3 dataset (run BEFORE training, not after).

The s2w2v4 NaN incident (2026-12-06) was found only after a 40-epoch run: two rows had a NaN
snr_nominal, which poisoned the SNR-weighted loss from epoch 1.  This script checks every
array -- including X/H, which are read in chunks so a 50 GiB float16 plane does not have to fit
in RAM -- and prints the offending rows' units.

Usage: nan_audit.py <dataset_dir>
"""
import sys
import numpy as np

O = sys.argv[1].rstrip("/")
N = int(np.load(O + "/qm.npy", mmap_mode="r").shape[0])
units = np.load(O + "/units.npy", allow_pickle=True)
print(f"rows {N}", flush=True)
problems = 0
for name in ("snr_nominal", "sigma2_over_r2"):
    a = np.load(O + "/" + name + ".npy", mmap_mode="r")
    nan = int(np.isnan(a).sum()); inf = int(np.isinf(a).sum())
    print(f"{name:16s} nan={nan} inf={inf} min={float(np.nanmin(a)):.4g} max={float(np.nanmax(a)):.4g}", flush=True)
    if nan or inf:
        problems += nan + inf
        bad = np.where(~np.isfinite(a))[0][:10]
        print("  bad units:", [str(units[i]) for i in bad], flush=True)
for name in ("iterations", "iterations_max", "nof_bits", "nof_tb_bits", "qm", "alloc_nof_prb"):
    a = np.load(O + "/" + name + ".npy", mmap_mode="r")
    print(f"{name:16s} min={int(a.min())} max={int(a.max())} zeros={int((a==0).sum())} neg={int((a<0).sum())}", flush=True)
    if name in ("nof_bits", "nof_tb_bits") and int(a.min()) <= 0:
        problems += 1
    if name.startswith("iterations") and int(a.min()) < 0:
        problems += 1
empty = sum(1 for x in units if not str(x))
print("units empty", empty, flush=True)
problems += empty
for name in ("X", "H"):
    a = np.load(O + "/" + name + ".npy", mmap_mode="r")
    ch = 5000; nan = inf = 0; bad_rows = []
    for i in range(0, N, ch):
        c = np.asarray(a[i:i + ch])
        n = int(np.isnan(c).sum()); f = int(np.isinf(c).sum())
        if n or f:
            nan += n; inf += f
            bad_rows += [i + r for r in range(c.shape[0]) if not np.isfinite(c[r]).all()]
    print(f"{name}: nan={nan} inf={inf} bad_rows={bad_rows[:20]}", flush=True)
    problems += nan + inf
print("AUDIT OK" if problems == 0 else f"AUDIT FAILED ({problems} problems)", flush=True)
raise SystemExit(0 if problems == 0 else 1)
