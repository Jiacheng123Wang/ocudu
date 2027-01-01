#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""Check the s2w2v10 dataset: selection vs arrays, plan vs the built histogram, the supplement.

The v10 plan has 352 rows (floor 300 target), the first pass fills them, and the 25 bins the mother
set cannot fill are topped up from the adjacent bins. The built histogram therefore differs from
plan.csv's drawn column by the supplement: for every bin,

    built histogram == drawn (first pass, this bin's own rows) + donated (this bin's spare used elsewhere)
    quota           == drawn + supplement (this bin's gap filled from its neighbours)

and the total must be the target (179,984). Run after make_s2w2v10.py's write and before training.

Usage: check_s2w2v10.py <dataset_dir>
"""
import collections
import csv
import json
import os
import sys

import numpy as np

import make_s2w2v10 as M

O = sys.argv[1].rstrip("/")
rows = list(csv.DictReader(open(O + "/selection.csv")))
plan = list(csv.DictReader(open(O + "/plan.csv")))
qm = np.load(O + "/qm.npy")
prb = np.load(O + "/alloc_nof_prb.npy")
snr = np.load(O + "/snr_nominal.npy")
it = np.load(O + "/iterations.npy")
itmax = np.load(O + "/iterations_max.npy")
ish = np.load(O + "/is_harq.npy")
n = len(qm)
print("rows", n, "selection rows", len(rows), "plan bins", len(plan), flush=True)

bad = 0
for i, r in enumerate(rows):
    if (int(r["qm"]) != int(qm[i]) or int(r["prb"]) != int(prb[i])
            or int(r["iterations"]) != int(it[i]) or int(r["iterations_max"]) != int(itmax[i])
            or (r["kind"] == "harq") != bool(ish[i])):
        bad += 1
print("selection/array mismatches", bad, flush=True)

mods = M.MODIDX[np.clip(qm, 0, 8)]
bi = M.P2B[np.clip(prb.astype(int), 0, 51)]
sb = M.sbin_vec(snr)
hist = collections.Counter()
for i in range(n):
    hist[(M.MOD_NAMES[int(mods[i])], int(M.BUCKETS[int(bi[i])]), M.SNR_NAMES[int(sb[i])])] += 1

miss = 0
for r in plan:
    k = (r["mod"], int(r["bucket"]), r["snr_band"])
    got = hist.get(k, 0)
    exp = int(r["drawn"]) + int(r["donated"])
    if got != exp:
        miss += 1
        if miss <= 10:
            print("  mismatch", k, "hist", got, "drawn+donated", exp, flush=True)
    if int(r["quota"]) != int(r["drawn"]) + int(r["supplement"]):
        print("  WARN quota != drawn+supplement", k, flush=True)
print("plan bins differing from histogram", miss, flush=True)
print("quota", sum(int(r["quota"]) for r in plan),
      "supplement", sum(int(r["supplement"]) for r in plan),
      "donated", sum(int(r["donated"]) for r in plan),
      "short", sum(int(r["short"]) for r in plan), flush=True)
print("origin", dict(collections.Counter(r["origin"] for r in rows)), flush=True)
print("kind", dict(collections.Counter(r["kind"] for r in rows)), flush=True)
print("supplement_for on", sum(1 for r in rows if r["supplement_for"]), "rows", flush=True)
man = json.load(open(O + "/manifest.json"))
print("manifest selected", man.get("selected"), "origin", man.get("origin_counts"),
      "supplement_total", man.get("supplement_total"), flush=True)
ok = bad == 0 and miss == 0 and n == sum(int(r["quota"]) for r in plan) and man.get("selected") == n
print("RESULT", "PASS" if ok else "FAIL", flush=True)
