# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

import csv, collections
import numpy as np
V4 = "/home/jwang/work/ai_phy_train/data/datasets_s2w2v4"
OUT = "/home/jwang/work/ai_phy_train/data/datasets_s2w2v4a"
old = list(csv.DictReader(open(V4 + "/selection.csv")))
rows = list(csv.DictReader(open(OUT + "/selection.csv")))[len(old):]
it = np.load(OUT + "/iterations.npy"); v4n = len(old)
print("new rows", len(rows))
def wb(p): return "<=3" if p <= 3 else "4-8"
c = collections.Counter()
for k, r in enumerate(rows):
    i = v4n + k
    src = "w2" if "datasets_full_w2" in r["source"] else "s2"
    stratum = "h4" if (r["kind"] == "harq" and int(it[i]) >= 4) else ("h3" if r["kind"] == "harq" else "self")
    c[(wb(int(r["prb"])), r["snr_band"], stratum, src)] += 1
print(f"{'bin':12s} {'self w2':>7s} {'self s2':>7s} {'h4 w2':>6s} {'h4 s2':>6s} {'h3 w2':>6s} {'h3 s2':>6s}")
for w in ["<=3", "4-8"]:
    for s in ["20-22", "22-24", "24-26"]:
        print(f"{w+' '+s:12s} {c.get((w,s,'self','w2'),0):7d} {c.get((w,s,'self','s2'),0):7d} "
              f"{c.get((w,s,'h4','w2'),0):6d} {c.get((w,s,'h4','s2'),0):6d} "
              f"{c.get((w,s,'h3','w2'),0):6d} {c.get((w,s,'h3','s2'),0):6d}")
