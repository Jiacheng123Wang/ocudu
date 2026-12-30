# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

import csv, glob, os, random
import numpy as np
V4 = "/home/jwang/work/ai_phy_train/data/datasets_s2w2v4"
OUT = "/home/jwang/work/ai_phy_train/data/datasets_s2w2v4a"
W2, S2 = "/mnt/corpus/datasets_full_w2", "/mnt/corpus/datasets_full_s2_amc"
BINS = [("<=3","20-22",1,3,20.0,22.0),("<=3","22-24",1,3,22.0,24.0),("<=3","24-26",1,3,24.0,26.0),
        ("4-8","20-22",4,8,20.0,22.0),("4-8","22-24",4,8,22.0,24.0),("4-8","24-26",4,8,24.0,26.0)]
SEED = 20261206
rng = random.Random(SEED)
def sbin(prb, snr):
    for w,s,lo,hi,slo,shi in BINS:
        if lo<=prb<=hi and slo<=snr<shi: return (w,s)
    return None
excl = set()
for r in csv.DictReader(open(os.path.join(V4, "selection.csv"))):
    excl.add((r["source"], r["file"], int(r["row"])))
files = []
for d in (W2, S2):
    src = os.path.basename(d)
    for f in sorted(glob.glob(d + "/*256QAM*.npz")):
        files.append((src, f, os.path.getsize(f)))
pools = {b[:2]: {"self_w2": [], "h4": [], "h3_w2": [], "h3_s2": []} for b in BINS}
for fi, (src, path, size) in enumerate(files):
    base = os.path.basename(path)
    kind = "self" if base.endswith("_self.npz") else "harq"
    z = np.load(path, allow_pickle=True)
    qm = z["qm"]; prb = z["alloc_nof_prb"].astype(int); snr = z["snr_nominal"]; it = z["iterations"]
    for i in range(len(qm)):
        if int(qm[i]) != 8: continue
        k = sbin(int(prb[i]), float(snr[i]))
        if k is None or (src, base, i) in excl: continue
        p = pools[k]
        if kind == "self":
            if src == "datasets_full_w2": p["self_w2"].append((fi, i))
        elif int(it[i]) >= 4: p["h4"].append((fi, i))
        elif src == "datasets_full_w2": p["h3_w2"].append((fi, i))
        else: p["h3_s2"].append((fi, i))
    z.close()
selected = []
for w, s, lo, hi, slo, shi in BINS:
    k = (w, s); p = pools[k]
    n_h4 = min(200, len(p["h4"]))
    take_h4 = p["h4"][:] if n_h4 == len(p["h4"]) else rng.sample(p["h4"], n_h4)
    n_h3_need = 400 - n_h4
    n_h3_w2 = min(n_h3_need, len(p["h3_w2"]))
    take_h3 = rng.sample(p["h3_w2"], n_h3_w2) if n_h3_w2 else []
    rest_h3 = n_h3_need - n_h3_w2
    take_h3_s2 = []
    if rest_h3 > 0:
        cand = sorted(p["h3_s2"], key=lambda x: files[x[0]][2])
        take_h3_s2 = cand[:rest_h3]
    n_self = min(1600, len(p["self_w2"]))
    take_self = rng.sample(p["self_w2"], n_self) if n_self else []
    fill = 1600 - n_self
    if fill > 0:
        used = set(take_h4) | set(take_h3) | set(take_h3_s2)
        cand = [x for x in p["h4"] + p["h3_w2"] + p["h3_s2"] if x not in used]
        rng.shuffle(cand); take_h3 += cand[:fill]
    for fi, r in take_h4: selected.append((k, "harq", fi, r))
    for fi, r in take_h3: selected.append((k, "harq", fi, r))
    for fi, r in take_h3_s2: selected.append((k, "harq", fi, r))
    for fi, r in take_self: selected.append((k, "self", fi, r))
print("selected", len(selected), flush=True)
# rows of the current CSV, keyed by (source,file,row)
rows = {}
with open(os.path.join(OUT, "selection.csv")) as fh:
    for r in csv.DictReader(fh):
        rows[(r["source"], r["file"], int(r["row"]))] = r
# new rows are those not in excl
newrows = {k: r for k, r in rows.items() if k not in excl}
assert len(newrows) == len(selected), (len(newrows), len(selected))
with open(os.path.join(OUT, "selection.csv"), "w", newline="") as fh:
    w = csv.writer(fh); w.writerow(["source","file","row","qm","prb","snr_band","kind"])
    with open(os.path.join(V4, "selection.csv")) as src:
        for line in src: fh.write(line)
    for k, kind, fi, r in selected:
        src, path, _ = files[fi]; base = os.path.basename(path)
        z = np.load(path, allow_pickle=True)
        sb = sbin(int(z["alloc_nof_prb"][r]), float(z["snr_nominal"][r]))[1]
        w.writerow([src, base, r, int(z["qm"][r]), int(z["alloc_nof_prb"][r]), sb, kind])
        z.close()
print("rewrote selection.csv in array order")
