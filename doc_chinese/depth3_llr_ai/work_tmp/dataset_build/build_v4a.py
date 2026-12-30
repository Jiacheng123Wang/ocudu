#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

"""datasets_s2w2v4a = v4 (137687) + 12000 targeted 256QAM narrow samples.

Per bin (256QAM x {<=3,4-8} x {20-22,22-24,24-26}): 1600 self + 400 harq; the harq>=4 quota goes
first and any shortfall moves to harq<=3 (the mother has only 0-158 such samples per bin), then to
self.  Self comes from the small w2 files; s2_amc is touched only for the tiny harq>=4 pools and the
one h3 pool w2 cannot fill (<=3 24-26), because one s2_amc 256QAM file can exceed 1 GB.
"""
import csv, glob, json, os, random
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
print("v4 rows", len(excl), flush=True)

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
    zplr = np.asarray(z["pilot_ls_ratio"], dtype=float)
    zsg = np.asarray(z["sigma2_over_r2"], dtype=float)
    for i in range(len(qm)):
        if int(qm[i]) != 8: continue
        k = sbin(int(prb[i]), float(snr[i]))
        if k is None or (src, base, i) in excl: continue
        e = (fi, i, int(prb[i]), float(snr[i]), float(zplr[i]), float(zsg[i]))
        p = pools[k]
        if kind == "self":
            if src == "datasets_full_w2": p["self_w2"].append(e)
        elif int(it[i]) >= 4: p["h4"].append(e)
        elif src == "datasets_full_w2": p["h3_w2"].append(e)
        else: p["h3_s2"].append(e)
    z.close()
print("pools", {k: {kk: len(vv) for kk, vv in v.items()} for k, v in pools.items()}, flush=True)

# QUALITY GATES (2026-12-07, incident m139): the six target bins must not repeat the v4a
# mistake.  Both fields are in the mother; filter the pools before any quota transfer.
import quality_gates as QG
all_e = [e for p in pools.values() for pool in p.values() for e in pool]
calib = QG.calibrate(["256QAM"] * len(all_e), [e[2] for e in all_e], [e[3] for e in all_e],
                     [e[4] for e in all_e], [e[5] for e in all_e])
print("quality calib:", QG.describe(calib), flush=True)
n_raw = len(all_e); n_kept = 0
for k in pools:
    for key in pools[k]:
        ent = pools[k][key]
        if not ent: continue
        m = QG.gate_mask(["256QAM"] * len(ent), [e[2] for e in ent], [e[3] for e in ent],
                         [e[4] for e in ent], [e[5] for e in ent], calib)
        pools[k][key] = [e for e, kk in zip(ent, m) if kk]
        n_kept += len(pools[k][key])
print(f"quality gates: kept {n_kept}/{n_raw} candidates", flush=True)

selected = []
alloc = {}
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
        if len(take_h3_s2) < rest_h3: print(f"WARN {k}: h3 short by {rest_h3-len(take_h3_s2)}", flush=True)
    n_self = min(1600, len(p["self_w2"]))
    take_self = rng.sample(p["self_w2"], n_self) if n_self else []
    fill = 1600 - n_self
    if fill > 0:
        print(f"WARN {k}: self short by {fill}; filling from harq", flush=True)
        used = set(take_h4) | set(take_h3) | set(take_h3_s2)
        cand = [x for x in p["h4"] + p["h3_w2"] + p["h3_s2"] if x not in used]
        rng.shuffle(cand); take_h3 += cand[:fill]
    for e in take_h4: selected.append((k, "harq", e[0], e[1]))
    for e in take_h3: selected.append((k, "harq", e[0], e[1]))
    for e in take_h3_s2: selected.append((k, "harq", e[0], e[1]))
    for e in take_self: selected.append((k, "self", e[0], e[1]))
    alloc[k] = dict(h4=n_h4, h3=len(take_h3) + len(take_h3_s2), self=n_self, fill=fill)
print("alloc", alloc, "total", len(selected), flush=True)

NEW = len(selected)
X = np.zeros((NEW, 612, 64), np.float16); H = np.zeros((NEW, 612, 14, 2), np.float16)
bits = np.zeros((NEW, 7344), np.uint8); tbits = np.zeros((NEW, 6787), np.uint8)
units = np.empty(NEW, dtype=object); is_harq = np.zeros(NEW, np.uint8)
small = {k: np.zeros(NEW, d) for k, d in {"nof_bits": np.int32, "nof_tb_bits": np.int32, "alloc_first_prb": np.uint8,
    "alloc_nof_prb": np.uint8, "dmrs_bitmap": np.uint16, "qm": np.uint8, "snr_nominal": np.float32, "rnti": np.uint16,
    "n_id": np.uint16, "rv": np.uint8, "uci_nof_harq_ack": np.int32, "uci_ack_re": np.int32, "uci_ack_rvd_re": np.int32,
    "uci_csi1_re": np.int32, "sigma2_over_r2": np.float32, "iterations": np.int64, "iterations_max": np.int64}.items()}
by_file = {}
for j, (k, kind, fi, row) in enumerate(selected):
    by_file.setdefault(fi, []).append((j, row, kind))
sel_rows = []
for fi, items in by_file.items():
    src, path, _ = files[fi]; base = os.path.basename(path)
    z = np.load(path, allow_pickle=True)
    zX = z["X"]; zH = z["H"]; zbits = z["bits"]; ztb = z["tb_bits"]
    znb = z["nof_bits"]; znt = z["nof_tb_bits"]
    zsmall = {key: z[key] for key in small}; zunit = z["unit"]
    for j, row, kind in items:
        X[j] = zX[row]; H[j] = zH[row]
        nb = (int(znb[row]) + 7) // 8; bits[j, :nb] = zbits[row, :nb]
        nt = (int(znt[row]) + 7) // 8; tbits[j, :nt] = ztb[row, :nt]
        for key in small: small[key][j] = zsmall[key][row]
        units[j] = zunit[row]; is_harq[j] = 1 if kind == "harq" else 0
        sb = sbin(int(zsmall["alloc_nof_prb"][row]), float(zsmall["snr_nominal"][row]))
        sel_rows.append((src, base, row, int(zsmall["qm"][row]), int(zsmall["alloc_nof_prb"][row]), sb[1], kind))
    z.close()
print("extracted", NEW, "from", len(by_file), "files", flush=True)

os.makedirs(OUT, exist_ok=True)
v4_n = len(np.load(os.path.join(V4, "units.npy"), allow_pickle=True))
total = v4_n + NEW
def merge_big(name, new_data):
    src = np.load(os.path.join(V4, name + ".npy"), mmap_mode="r")
    out = np.lib.format.open_memmap(os.path.join(OUT, name + ".npy"), mode="w+", dtype=src.dtype, shape=(total,) + src.shape[1:])
    for st in range(0, v4_n, 4096):
        end = min(st + 4096, v4_n)  # the last chunk is short: bound BOTH sides by v4_n, not 4096
        out[st:end] = np.asarray(src[st:end])
    out[v4_n:] = new_data; out.flush(); del out
    print("wrote", name, flush=True)
merge_big("X", X); merge_big("H", H); merge_big("bits", bits); merge_big("tb_bits", tbits)
for name in ["nof_bits","nof_tb_bits","alloc_first_prb","alloc_nof_prb","dmrs_bitmap","qm","snr_nominal","rnti","n_id","rv",
             "uci_nof_harq_ack","uci_ack_re","uci_ack_rvd_re","uci_csi1_re","sigma2_over_r2","iterations","iterations_max"]:
    old = np.load(os.path.join(V4, name + ".npy"), allow_pickle=True)
    np.save(os.path.join(OUT, name + ".npy"), np.concatenate([old, small[name]]))
old_h = np.load(os.path.join(V4, "is_harq.npy")); np.save(os.path.join(OUT, "is_harq.npy"), np.concatenate([old_h, is_harq]))
old_u = np.load(os.path.join(V4, "units.npy"), allow_pickle=True); np.save(os.path.join(OUT, "units.npy"), np.concatenate([old_u, units]))
with open(os.path.join(OUT, "selection.csv"), "w", newline="") as fh:
    w = csv.writer(fh); w.writerow(["source","file","row","qm","prb","snr_band","kind"])
    with open(os.path.join(V4, "selection.csv")) as src:
        for line in src: fh.write(line)
    for r in sel_rows: w.writerow(r)
man = json.load(open(os.path.join(V4, "manifest.json")))
man["selected"] = total; man["target_total"] = total
man["addendum"] = "v4a: +12000 targeted 256QAM narrow (<=3/4-8 x 20-22/22-24/24-26), seed 20261206"
json.dump(man, open(os.path.join(OUT, "manifest.json"), "w"), indent=1)
print("wrote sidecars, total", total, flush=True)

u = np.load(os.path.join(OUT, "units.npy"), allow_pickle=True); s = np.load(os.path.join(OUT, "snr_nominal.npy"))
q = np.load(os.path.join(OUT, "qm.npy")); p = np.load(os.path.join(OUT, "alloc_nof_prb.npy")).astype(int)
h = np.load(os.path.join(OUT, "is_harq.npy")); it = np.load(os.path.join(OUT, "iterations.npy"))
print("VERIFY total", len(u), "nonfinite snr", int((~np.isfinite(s)).sum()))
def sbin2(v):
    return "20-22" if 20<=v<22 else "22-24" if 22<=v<24 else "24-26" if 24<=v<26 else "other"
ss = np.array([sbin2(v) for v in s])
print(f"{'bin':12s} {'self':>5s} {'harq>=4':>7s} {'harq<=3':>7s} {'total':>5s}")
for w_, sn, lo, hi, slo, shi in BINS:
    m = (q == 8) & (p >= lo) & (p <= hi) & (ss == sn); m[:v4_n] = False
    print(f"{w_+' '+sn:12s} {int((m&(h==0)).sum()):5d} {int((m&(h==1)&(it>=4)).sum()):7d} {int((m&(h==1)&(it<=3)).sum()):7d} {int(m.sum()):5d}")
