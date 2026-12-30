#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

"""Targeted narrow-256QAM fine-tune set (~150K) cut from the 259K mix.

KEEP the w2v3c narrow 59 297 whole (in-domain + replay).
From the v1 old legs keep only the deployment-shaped cells:
  * 2-3 PRB: all (the old's 56 439; the w2v3c only has 30 659);
  * 4-5 PRB: 24-26 dB all + 3x the w2v3c's 4-5 count of the rest;
  * 6-7 PRB: 2x the w2v3c's 6-7 count;
  * 8 PRB: 3.5x the w2v3c's 8 count;
  * 28+ dB: all (9 830);
  * HARQ 10%, self>=4 10%, the rest self; hard cap 150 000 rows.
The v1 rows come from the mix's tail; the class labels come from the v1
selection.csv (source / iterations), which is the same order as the v1 arrays.
"""
import csv
import json
import os

import numpy as np

M = "/home/jwang/work/ai_phy_train/data/datasets_narrow_256QAM_mix"
V = "/home/jwang/work/ai_phy_train/data/datasets_narrow_256QAM"
O = "/home/jwang/work/ai_phy_train/data/datasets_narrow_256QAM_targeted"
CAP = 150_000
SEED = 20261204

man = json.load(open(os.path.join(M, "manifest.json")))
nw = int(man["w2v3c_narrow"])
sel = list(csv.DictReader(open(os.path.join(V, "selection.csv"))))
nv = len(sel)  # the old mix manifest stored v1 as a string; the selection.csv is the truth
assert len(sel) == nv, (len(sel), nv)

prb = np.load(os.path.join(M, "alloc_nof_prb.npy"), mmap_mode="r")
snr = np.load(os.path.join(M, "snr_nominal.npy"), mmap_mode="r")
wp, ws = np.asarray(prb[:nw]), np.asarray(snr[:nw])
vp, vs = np.asarray(prb[nw:]), np.asarray(snr[nw:])
src = np.array([r["source"] for r in sel])
it = np.array([int(r["iterations"]) for r in sel])

n45 = int(((wp == 4) | (wp == 5)).sum())
n67 = int(((wp == 6) | (wp == 7)).sum())
n8 = int((wp == 8).sum())
print(f"w2v3c {nw}: 4-5 {n45} 6-7 {n67} 8 {n8}", flush=True)

rng = np.random.default_rng(SEED)


def sample(idx, k):
    return rng.choice(idx, size=min(k, len(idx)), replace=False)


keep = [
    ("2-3", np.where((vp == 2) | (vp == 3))[0]),
    ("4-5 24-26", np.where(((vp == 4) | (vp == 5)) & (vs >= 24) & (vs <= 26))[0]),
    ("28+", np.where(vs >= 28)[0]),
    ("4-5 other 3x", sample(np.where(((vp == 4) | (vp == 5)) & ~((vs >= 24) & (vs <= 26)))[0], 3 * n45)),
    ("6-7 2x", sample(np.where((vp == 6) | (vp == 7))[0], 2 * n67)),
    ("8 3.5x", sample(np.where(vp == 8)[0], int(3.5 * n8))),
    ("harq 10%", sample(np.where(src == "harq")[0], int(0.10 * CAP))),
    ("self4 10%", sample(np.where((src == "self") & (it >= 4))[0], int(0.10 * CAP))),
]
sel_idx = np.unique(np.concatenate([k for _, k in keep]))
print("v1 selected", len(sel_idx), flush=True)
if len(sel_idx) > CAP - nw:
    priority = np.concatenate([k for _, k in keep])
    uniq, first = np.unique(priority, return_index=True)
    order = uniq[np.argsort(first)]
    sel_idx = order[: CAP - nw]
print("v1 final", len(sel_idx), "total", nw + len(sel_idx), flush=True)

rows = np.concatenate([np.arange(nw), nw + np.sort(sel_idx)])
ARRAYS = ["X", "H", "bits", "tb_bits", "nof_bits", "nof_tb_bits", "alloc_first_prb", "alloc_nof_prb",
          "dmrs_bitmap", "qm", "sigma2_over_r2", "snr_nominal", "rnti", "n_id", "rv",
          "uci_nof_harq_ack", "uci_ack_re", "uci_ack_rvd_re", "uci_csi1_re"]
os.makedirs(O, exist_ok=True)
for a in ARRAYS:
    sa = np.load(os.path.join(M, a + ".npy"), mmap_mode="r")
    out = np.lib.format.open_memmap(os.path.join(O, a + ".npy"), mode="w+", dtype=sa.dtype,
                                    shape=(len(rows),) + sa.shape[1:])
    out[:] = sa[rows]
    out.flush()
    print("wrote", a, out.shape, flush=True)
units = np.load(os.path.join(M, "units.npy"), allow_pickle=True)
np.save(os.path.join(O, "units.npy"), units[rows])
json.dump({"w2v3c": nw, "v1": int(len(sel_idx)), "total": int(len(rows)),
           "cells": {k: int(len(v)) for k, v in keep},
           "cap": CAP, "seed": SEED,
           "rule": "keep w2v3c narrow all; v1 2-3 all, 4-5 24-26 all + 3x w2v3c 4-5 other, "
                   "6-7 2x w2v3c, 8 3.5x w2v3c, 28+ all, HARQ 10%, self>=4 10%, cap 150k"},
          open(os.path.join(O, "manifest.json"), "w"), indent=1)
print("DONE", len(rows), flush=True)
