#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

"""Build datasets_s2w2v4: the s2w2v1 pool re-extracted with 176-bin quotas.

176 bins = 4 mod x 4 width x 11 SNR (`<0 / 0-6 / 6-10 / 10-14 / 14-18 / 18-20 /
20-22 / 22-24 / 24-26 / 26-30 / >=30`). Each bin gets a floor of FLOOR rows
(capped by availability), the remaining budget is spread in proportion to the
per-bin availability with two corrections: the 24-26 cliff bins get x2 and the
26-30 bins x0.5 (s2_amc has 547k in a single 256QAM 4-8 x 26-30 cell). The
256QAM 4-8 x 20-30 cell is capped at 20,000. Inside a bin the self/harq split
follows the bin's own availability ratio.
"""
import collections
import glob
import json
import math
import os

import numpy as np

W2 = "/mnt/corpus/datasets_full_w2"
S2 = "/mnt/corpus/datasets_full_s2_amc"
O = "/home/jwang/work/ai_phy_train/data/datasets_s2w2v4"
BUDGET = 137_718
FLOOR = 500
CAP_256_48_2030 = 5_000
SEED = 20261205
MOD = {2: "QPSK", 4: "16QAM", 6: "64QAM", 8: "256QAM"}
WIDTHS = [("<=3", 0, 3), ("4-8", 4, 8), ("9-24", 9, 24), (">24", 25, 10**9)]
SNRS = [("<0", -10**9, 0), ("0-6", 0, 6), ("6-10", 6, 10), ("10-14", 10, 14),
        ("14-18", 14, 18), ("18-20", 18, 20), ("20-22", 20, 22), ("22-24", 22, 24),
        ("24-26", 24, 26), ("26-30", 26, 30), (">=30", 30, 10**9)]


def wbin(p):
    for n, lo, hi in WIDTHS:
        if lo <= p <= hi:
            return n
    return ">24"


def sbin(s):
    for n, lo, hi in SNRS:
        if lo <= s < hi:
            return n
    return ">=30"


def scan(root):
    rows = []
    snr_num = []
    plrs = []
    sigmas = []
    for f in sorted(glob.glob(root + "/*.npz")):
        base = os.path.basename(f)
        kind = "self" if "_self" in base else ("harq" if "_harq" in base else "?")
        z = np.load(f, allow_pickle=True)
        q = np.asarray(z["qm"]); p = np.asarray(z["alloc_nof_prb"]).astype(int)
        s = np.asarray(z["snr_nominal"], dtype=float)
        # The two quality fields the mother already stores (see quality_gates.py).
        zplr = np.asarray(z["pilot_ls_ratio"], dtype=float)
        zsg = np.asarray(z["sigma2_over_r2"], dtype=float)
        for r in range(len(q)):
            rows.append((root, base, r, int(q[r]), int(p[r]), sbin(float(s[r])), kind))
            snr_num.append(float(s[r])); plrs.append(float(zplr[r])); sigmas.append(float(zsg[r]))
        z.close()
    return rows, snr_num, plrs, sigmas


print("scan w2 ...", flush=True); rw, snrw, plrw, sigw = scan(W2)
print("scan s2_amc ...", flush=True); rs, snrs, plrs2, sigs2 = scan(S2)
rows = rw + rs; snr_num = snrw + snrs; plrs = plrw + plrs2; sigmas = sigw + sigs2
print("rows", len(rows), flush=True)

# QUALITY GATES (2026-12-07, incident m139): reject TB/capture-mismatched samples BEFORE
# any quota is allocated.  Both fields are in the mother, so this needs no rebuild.
import quality_gates as QG
mods = [MOD[r[3]] for r in rows]; prbs = [r[4] for r in rows]
calib = QG.calibrate(mods, prbs, snr_num, plrs, sigmas)
print("quality calib:", QG.describe(calib), flush=True)
ok = QG.gate_mask(mods, prbs, snr_num, plrs, sigmas, calib)
n_all = len(ok); n_rej = int((~ok).sum())
rows = [r for r, k in zip(rows, ok) if k]
snr_num = [x for x, k in zip(snr_num, ok) if k]
plrs = [x for x, k in zip(plrs, ok) if k]
sigmas = [x for x, k in zip(sigmas, ok) if k]
print(f"quality gates: rejected {n_rej}/{n_all} rows, kept {len(rows)}", flush=True)

avail = collections.defaultdict(lambda: [0, 0])   # (mod,width,snr) -> [self,harq]
for root, base, r, q, p, sn, kind in rows:
    avail[(MOD[q], wbin(p), sn)][0 if kind == "self" else 1] += 1

# floors first, capped by availability
target = {}
for k, (a, b) in avail.items():
    target[k] = min(a + b, FLOOR)
floor_total = sum(target.values())
remaining = max(0, BUDGET - floor_total)
weights = {}
for k in avail:
    w = 1.0
    if k[2] == "24-26":
        w = 2.0
    elif k[2] == "26-30":
        w = 0.5
    weights[k] = w * (sum(avail[k]))
denom = sum(weights.values()) or 1
for k in target:
    extra = int(round(remaining * weights[k] / denom))
    target[k] = min(sum(avail[k]), target[k] + extra)
for _k in (("256QAM", "4-8", "20-22"), ("256QAM", "4-8", "22-24"), ("256QAM", "4-8", "24-26")):
    if _k in target:
        target[_k] = min(target[_k], CAP_256_48_2030)
print("floor total", floor_total, "remaining", remaining, "target total", sum(target.values()), flush=True)

# select per bin: split self/harq by availability ratio, shuffle within each pool
rng = np.random.default_rng(SEED)
by_bin = collections.defaultdict(lambda: {"self": [], "harq": []})
for i, (root, base, r, q, p, sn, kind) in enumerate(rows):
    k = (MOD[q], wbin(p), sn)
    if k in target:
        by_bin[k][kind].append(i)

sel = []
for k, t in target.items():
    a, b = avail[k]
    tot = a + b
    if tot == 0 or t <= 0:
        continue
    # harq gets at least 10% of the target; a bin with less than that gives all its harq
    min_h = math.ceil(0.10 * t)
    nh = max(min_h, int(round(t * b / tot)))
    nh = min(nh, b)
    if b < min_h:
        nh = b
    ns = min(a, t - nh)
    if ns + nh < t:
        nh = min(b, t - ns)
    pool_s = by_bin[k]["self"]; pool_h = by_bin[k]["harq"]
    if ns:
        sel.extend(rng.choice(np.array(pool_s), size=min(ns, len(pool_s)), replace=False).tolist())
    if nh:
        sel.extend(rng.choice(np.array(pool_h), size=min(nh, len(pool_h)), replace=False).tolist())
sel = sorted(set(int(x) for x in sel))
print("selected", len(sel), flush=True)

# write
ARRAYS = ["X", "H", "bits", "tb_bits", "nof_bits", "nof_tb_bits", "alloc_first_prb", "alloc_nof_prb",
          "dmrs_bitmap", "qm", "sigma2_over_r2", "snr_nominal", "rnti", "n_id", "rv",
          "uci_nof_harq_ack", "uci_ack_re", "uci_ack_rvd_re", "uci_csi1_re", "iterations", "iterations_max"]
os.makedirs(O, exist_ok=True)
by_file = collections.defaultdict(list)
for i in sel:
    root, base, r, q, p, sn, kind = rows[i]
    by_file[(root, base)].append(r)
VLEN = {"bits": 7344, "tb_bits": 6787}   # known widths; avoid re-reading 1208 npz
print("VLEN", VLEN, flush=True)
for a in ARRAYS:
    out = None
    written = 0
    for (root, base), rr in by_file.items():
        z = np.load(os.path.join(root, base), allow_pickle=True)
        if a not in z:
            z.close(); continue
        vals = np.asarray(z[a])[rr]
        if out is None:
            width = (VLEN[a],) if a in VLEN else vals.shape[1:]
            out = np.lib.format.open_memmap(os.path.join(O, a + ".npy"), mode="w+", dtype=vals.dtype,
                                            shape=(len(sel),) + width)
        if a in VLEN:
            out[written:written + len(rr), :vals.shape[1]] = vals
        else:
            out[written:written + len(rr)] = vals
        written += len(rr)
        z.close()
    if out is not None:
        out.flush()
    print("wrote", a, written, flush=True)
units = np.empty(len(sel), dtype=object)
pos = {rows[i][:3]: j for j, i in enumerate(sel)}
for (root, base), rr in by_file.items():
    z = np.load(os.path.join(root, base), allow_pickle=True)
    u = np.asarray(z["unit"])[rr]
    for r, uu in zip(rr, u):
        units[pos[(root, base, r)]] = uu
    z.close()
np.save(os.path.join(O, "units.npy"), units)
# per-sample provenance: 0 = self, 1 = harq (from the `_self`/`_harq` file name)
is_harq = np.array([1 if rows[i][6] == "harq" else 0 for i in sel], dtype=np.uint8)
np.save(os.path.join(O, "is_harq.npy"), is_harq)
json.dump({"source": "w2+s2_amc", "budget": BUDGET, "floor": FLOOR,
           "cap_256qam_4_8_2030": CAP_256_48_2030, "selected": len(sel),
           "target_total": sum(target.values()), "snr_bins": [n for n, _, _ in SNRS]},
          open(os.path.join(O, "manifest.json"), "w"), indent=1)
with open(os.path.join(O, "selection.csv"), "w", newline="") as fh:
    fh.write("source,file,row,qm,prb,snr_band,kind\n")
    for i in sel:
        root, base, r, q, p, sn, kind = rows[i]
        fh.write(f"{os.path.basename(root)},{base},{r},{q},{p},{sn},{kind}\n")
print("DONE", len(sel), flush=True)
