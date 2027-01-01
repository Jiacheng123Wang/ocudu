#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""s2w2v10: the v8 quota plan over the expanded mother set, filled HARD FIRST, short bins filled
from adjacent bins.

THE DIFFERENCE FROM v8 IS THE ORDER INSIDE A BIN. v8 drew inside fixed class shares (14% harq,
hard-harq <= 50% of that share, hard-self <= 30% of the self part) with a random pick and could only
give a quota to the 313 of the 352 bins the mother set had rows for. v10:
  * computes the quotas with the v8 rule on the current mother set -- floor 300 as a TARGET for
    every one of the 352 bins, the rest of the 180,000 budget (after the five directed-supplement
    cells of 21,250) in proportion to spare x cell weight, then the five add cells on top;
  * fills each bin in this order until the quota is reached (or the whole pool is exhausted):
      1. every sample of the recovered hard set (datasets_w2s2_hard: invocations that needed 21-200
         LDPC iterations; both gate_ok=1 and gate_ok=0 enter, the flag stays in the selection);
      2. the harq population of w2 / s2_amc / s2_mcs / the cap200 s2_amc mother set, by
         iterations_max descending, then iterations descending;
      3. the self population of the same sources, by the same key;
  * reports the bins whose pool is smaller than their quota (short), and fills those gaps from the
    adjacent bins of the same modulation -- SNR-neighbours before PRB-neighbours within each
    Manhattan distance, taking the donor's spare (its sorted pool beyond its own quota) in the same
    hard -> harq -> self order; the supplement rows carry origin=supplement and the bin they fill in
    the supplement_for column;
  * keeps the rows already selected by v5/v6/v7/v7a/v8 out of the new pool and only reuses them, by
    the same order, when a bin's new rows are exhausted (origin=reused); w2s2_hard rows are
    origin=hard;
  * gates with v2 (quality_gates.py), calibrated over the four mother sets; the hard set is not
    re-gated. Everything else -- the bins, the SNR bands, the memmap layout, the small arrays and the
    selection manifest -- is the v7/v8 layout.

Usage:
  make_s2w2v10.py --dry-run [--save-selection FILE]   # scan + select + supplement, report, optionally save
  make_s2w2v10.py --write-from FILE [--workers N]     # write the dataset from a saved selection
  make_s2w2v10.py [--workers N]                       # scan + select + supplement + write in one go
"""
import argparse
import collections
import csv
import glob
import json
import os
import pickle
import sys
import time
import zipfile
from multiprocessing import Pool

import numpy as np

import quality_gates as QG

W2 = "/mnt/corpus/datasets_full_w2"
S2 = "/mnt/corpus/datasets_full_s2_amc"
MCS = "/mnt/corpus/datasets_full_s2_mcs"
CAP = "/mnt/corpus/data_s2amc_cap200/datasets_full_s2_amc"
HARD = "/mnt/corpus/datasets_w2s2_hard"
BASE = "/home/jwang/work/ai_phy_train/data"
V8_PLAN = BASE + "/datasets_s2w2v8/plan.csv"
OUT = BASE + "/datasets_s2w2v10"
OLD_SETS = [BASE + "/datasets_s2w2v5", BASE + "/datasets_s2w2v6", BASE + "/datasets_s2w2v7",
            BASE + "/datasets_s2w2v7a", BASE + "/datasets_s2w2v8"]
SOURCES = [(W2, "datasets_full_w2"), (S2, "datasets_full_s2_amc"), (MCS, "datasets_full_s2_mcs"),
           (CAP, "datasets_full_s2_amc_cap200")]
HARD_LABEL = "datasets_w2s2_hard"

BUCKETS = [108, 180, 252, 324, 396, 468, 540, 612]
MOD = {2: "QPSK", 4: "16QAM", 6: "64QAM", 8: "256QAM"}
MOD_NAMES = ["QPSK", "16QAM", "64QAM", "256QAM"]
MODIDX = np.full(9, -1, dtype=np.int64)
MODIDX[[2, 4, 6, 8]] = [0, 1, 2, 3]
SNRS = [("<0", -1e9, 0), ("0-6", 0, 6), ("6-10", 6, 10), ("10-14", 10, 14), ("14-18", 14, 18),
        ("18-20", 18, 20), ("20-22", 20, 22), ("22-24", 22, 24), ("24-26", 24, 26),
        ("26-30", 26, 30), (">=30", 30, 1e12)]
SNR_EDGES = np.array([-1e9, 0, 6, 10, 14, 18, 20, 22, 24, 26, 30], dtype=np.float64)
SNR_NAMES = [s[0] for s in SNRS]
SMALL = {"nof_bits": np.int32, "nof_tb_bits": np.int32, "alloc_first_prb": np.uint8,
         "alloc_nof_prb": np.uint8, "dmrs_bitmap": np.uint16, "qm": np.uint8,
         "snr_nominal": np.float32, "rnti": np.uint16, "n_id": np.uint16, "rv": np.uint8,
         "uci_nof_harq_ack": np.int32, "uci_ack_re": np.int32, "uci_ack_rvd_re": np.int32,
         "uci_csi1_re": np.int32, "sigma2_over_r2": np.float32, "iterations": np.int64,
         "iterations_max": np.int64}
SEED = 20270101
BITS_ROW = 20
BITS_FI = 12
BITS_RAND = 20
MASK_ROW = (1 << BITS_ROW) - 1
MASK_FI = (1 << BITS_FI) - 1
MASK_RAND = (1 << BITS_RAND) - 1
OFF_FI = BITS_ROW
OFF_RAND = OFF_FI + BITS_FI
OFF_IT = OFF_RAND + BITS_RAND
OFF_IMAX = OFF_IT + 8
OFF_CLS = OFF_IMAX + 8
OFF_EXCL = OFF_CLS + 2


def bucket_index(prb):
    need = 12 * int(prb) + 96
    for i, b in enumerate(BUCKETS):
        if b >= need:
            return i
    return len(BUCKETS) - 1


P2B = np.array([bucket_index(n) for n in range(0, 52)], dtype=np.int64)


def sbin_vec(snr):
    """Vectorised SNR band index (the same bands as the v7/v8 tool)."""
    idx = np.searchsorted(SNR_EDGES, np.asarray(snr, dtype=np.float64), side="right") - 1
    return np.clip(idx, 0, len(SNR_NAMES) - 1)


def sbin_scalar(snr):
    return SNR_NAMES[int(sbin_vec(np.asarray([snr]))[0])]


def read_v8_quotas():
    """The per-bin quota of v8, (modulation, bucket width, SNR band) -> rows (kept for reference)."""
    quotas = {}
    for row in csv.DictReader(open(V8_PLAN)):
        q = int(row["quota"])
        if q > 0:
            quotas[(row["mod"], int(row["bucket"]), row["snr_band"])] = q
    return quotas


# THE QUOTA PLAN. v8's rule on the expanded mother set: every one of the 352 bins gets the floor
# (300) as a TARGET -- v8 could only give the 39 bins it had no samples for a zero quota -- the rest
# of the budget is handed out in proportion to the spare availability x cell weight, and the five
# directed-supplement cells get their add on top. A bin whose pool is smaller than its target is
# short; the caller reports those and they are filled from the adjacent bins afterwards.
BUDGET = 180_000
FLOOR = 300
ADD = [("256QAM", 180, "24-26", 7_500), ("256QAM", 612, "24-26", 5_000),
       ("256QAM", 612, "26-30", 5_000), ("256QAM", 612, "22-24", 2_500),
       ("256QAM", 612, "20-22", 1_250)]


def cell_weight(mod, bucket, snr):
    if mod == "QPSK" and bucket == 612 and snr == "<0":
        return 3.0
    if mod == "256QAM" and bucket == 180 and snr in ("20-22", "22-24", "24-26"):
        return 2.0
    if mod == "256QAM" and bucket == 108 and snr == "24-26":
        return 0.5
    if snr == "26-30":
        return 0.25
    return 1.0


def plan_quotas(avail_total):
    """The 352-bin quota: floor target, proportional spare x weight, the five add cells."""
    bins = [(m, b, s) for m in MOD_NAMES for b in BUCKETS for s in SNR_NAMES]
    quota = {k: FLOOR for k in bins}
    supplement = sum(a[3] for a in ADD)
    remaining = BUDGET - supplement - FLOOR * len(bins)
    for _ in range(60):
        if remaining <= 0:
            break
        spare = {k: avail_total.get(k, 0) - quota[k] for k in bins
                 if avail_total.get(k, 0) > quota[k]}
        if not spare:
            break
        weighted = {k: spare[k] * cell_weight(*k) for k in spare}
        tw = sum(weighted.values())
        if tw <= 0:
            break
        granted = 0
        for k, w in weighted.items():
            add = min(int(remaining * w / tw), spare[k])
            if add > 0:
                quota[k] += add
                granted += add
        remaining -= granted
        if granted == 0:
            break
    for mod, b, s, n in ADD:
        quota[(mod, b, s)] += n
    return quota, remaining


def load_excluded():
    """Keys (source, file, row) of the earlier sets, which the new pool avoids."""
    have = set()
    for directory in OLD_SETS:
        path = os.path.join(directory, "selection.csv")
        if not os.path.exists(path):
            print("  WARN no selection manifest at", path, flush=True)
            continue
        for row in csv.DictReader(open(path)):
            source = row["source"]
            if not source.startswith("datasets_full_"):
                source = {"w2": "datasets_full_w2", "s2_amc": "datasets_full_s2_amc",
                          "s2_mcs": "datasets_full_s2_mcs"}.get(source, source)
            have.add((source, row["file"], int(row["row"])))
    return have


def list_files(limit=0):
    files = []
    for path_dir, label in SOURCES:
        found = sorted(glob.glob(path_dir + "/*.npz"))
        if limit:
            found = found[:limit]
        files += [(label, p) for p in found]
    files += [(HARD_LABEL, p) for p in sorted(glob.glob(HARD + "/*.npz"))]
    return files


def code_of(cls, excl, imax, it, rand, fi, row):
    """Pack the priority key (and the row's location) into one sortable integer.

    Ascending order is exactly the selection order: new before reused, hard set before harq before
    self, higher iterations_max first, higher iterations second, then the random tie break and the
    file/row (which only matters when both random draws coincide).
    """
    v = (excl << 2) | cls
    v = (v << 8) | (255 - min(imax, 255))
    v = (v << 8) | (255 - min(it, 255))
    v = (v << BITS_RAND) | rand
    v = (v << BITS_FI) | fi
    return (v << BITS_ROW) | row


def decode_code(code):
    row = code & MASK_ROW
    fi = (code >> OFF_FI) & MASK_FI
    rand = (code >> OFF_RAND) & MASK_RAND
    it = 255 - ((code >> OFF_IT) & 0xFF)
    imax = 255 - ((code >> OFF_IMAX) & 0xFF)
    cls = (code >> OFF_CLS) & 0x3
    excl = (code >> OFF_EXCL) & 0x1
    return row, fi, rand, it, imax, cls, excl


def scan(files, have, calib=None):
    """Calibrate the gate (once) and collect every candidate into per-bin priority lists."""
    t0 = time.time()
    if calib is None:
        Q, P, S, R, G = [], [], [], [], []
        for label, path in files:
            if label == HARD_LABEL:
                continue
            z = np.load(path, allow_pickle=True)
            Q.extend(np.asarray(z["qm"]).tolist())
            P.extend(np.asarray(z["alloc_nof_prb"]).astype(int).tolist())
            S.extend(np.asarray(z["snr_nominal"], dtype=float).tolist())
            R.extend(np.asarray(z["pilot_ls_ratio"], dtype=float).tolist())
            G.extend(np.asarray(z["sigma2_over_r2"], dtype=float).tolist())
            z.close()
        calib = QG.calibrate(Q, P, S, R, G)
        del Q, P, S, R, G
        print("gate calib groups %d after %.0f s" % (len(calib), time.time() - t0), flush=True)

    rng = np.random.default_rng(SEED)
    pools = collections.defaultdict(list)
    avail = collections.defaultdict(lambda: [0, 0, 0, 0, 0])   # hard, harq_new, self_new, harq_old, self_old
    t1 = time.time()
    for fi, (label, path) in enumerate(files):
        base = os.path.basename(path)
        kind = "harq" if "_harq" in base else "self"
        z = np.load(path, allow_pickle=True)
        qm = np.asarray(z["qm"])
        prb = np.asarray(z["alloc_nof_prb"]).astype(int)
        snr = np.asarray(z["snr_nominal"], dtype=float)
        it = np.asarray(z["iterations"]).astype(int)
        itmax = np.asarray(z["iterations_max"]).astype(int)
        if label == HARD_LABEL:
            ok = np.ones(len(qm), dtype=bool)
            cls = 0
        else:
            plr = np.asarray(z["pilot_ls_ratio"], dtype=float)
            sg = np.asarray(z["sigma2_over_r2"], dtype=float)
            ok = QG.gate_mask(qm, prb, snr, plr, sg, calib) & np.isfinite(snr) & (it <= itmax)
            cls = 1 if kind == "harq" else 2
        z.close()
        mods = MODIDX[np.clip(qm, 0, 8)]
        bi = P2B[np.clip(prb, 0, 51)]
        sb = sbin_vec(snr)
        rand = rng.integers(0, 1 << BITS_RAND, size=len(qm))
        for i in np.where(ok)[0]:
            mi = int(mods[i])
            if mi < 0:
                continue
            key = (MOD_NAMES[mi], int(BUCKETS[int(bi[i])]), SNR_NAMES[int(sb[i])])
            if label == HARD_LABEL:
                ex = 0
                avail[key][0] += 1
            else:
                ex = 1 if (label, base, int(i)) in have else 0
                if cls == 1:
                    avail[key][1 if ex == 0 else 3] += 1
                else:
                    avail[key][2 if ex == 0 else 4] += 1
            pools[key].append(code_of(cls, ex, int(itmax[i]), int(it[i]), int(rand[i]), fi, int(i)))
        if (fi + 1) % 250 == 0:
            print("  scanned %d/%d files, %.0f s" % (fi + 1, len(files), time.time() - t1), flush=True)
    print("candidates %d after %.0f s" % (sum(len(v) for v in pools.values()), time.time() - t1), flush=True)
    return calib, pools, avail


def kind_of(path):
    return "harq" if "_harq" in os.path.basename(path) else "self"


def summarise(files, selected, used_bins):
    """Aggregate the selection for the manifest."""
    kind_counts = collections.Counter()
    origin_counts = collections.Counter()
    source_counts = collections.Counter()
    hard_gate = collections.Counter()
    run_counts = collections.Counter()
    for fi, row, cls, excl, kind, origin, it, imax, gate, supp in selected:
        label, path = files[fi]
        kind_counts[kind] += 1
        origin_counts[origin] += 1
        source_counts[label] += 1
        if label == HARD_LABEL:
            hard_gate["gate_ok_%d" % gate] += 1
        run_counts[(cls, excl, kind)] += 1
    return dict(kind_counts=dict(kind_counts), origin_counts=dict(origin_counts),
                source_counts=dict(source_counts), hard_gate=dict(hard_gate),
                run_counts={"|".join(map(str, k)): v for k, v in run_counts.items()})


def select(files, pools, avail, quotas, limit_bins=0):
    rng = np.random.default_rng(SEED)
    selected = []
    plan = []
    short_total = 0
    short_rows = 0
    for n, key in enumerate(sorted(quotas)):
        if limit_bins and n >= limit_bins:
            break
        mod, bucket, sb = key
        q = quotas[key]
        codes = pools.get(key, [])
        codes.sort()
        take = codes[:q]
        a = avail.get(key, [0, 0, 0, 0, 0])
        drawn = len(take)
        short = q - drawn
        if short > 0:
            short_rows += 1
            short_total += short
        n_hard = n_harq = n_self = n_new = n_reused = n_lowsnr = 0
        itmax_vals = []
        for code in take:
            row, fi, rand, it, imax, cls, excl = decode_code(code)
            label, path = files[fi]
            kind = kind_of(path)
            if cls == 0:
                origin = "hard"
                gate = 0 if "lowSnr" in os.path.basename(path) else 1
                n_hard += 1
                if gate == 0:
                    n_lowsnr += 1
            elif excl:
                origin = "reused"
                gate = 1
                n_reused += 1
            else:
                origin = "new"
                gate = 1
                n_new += 1
            if cls == 1:
                n_harq += 1
            elif cls == 2:
                n_self += 1
            itmax_vals.append(imax)
            selected.append((fi, row, cls, excl, kind, origin, it, imax, gate, ""))
        itmax_vals.sort()
        imin = itmax_vals[0] if itmax_vals else 0
        imed = itmax_vals[len(itmax_vals) // 2] if itmax_vals else 0
        imax = itmax_vals[-1] if itmax_vals else 0
        plan.append(dict(mod=mod, bucket=bucket, snr_band=sb, quota=q, drawn=drawn, short=short,
                         hard=n_hard, harq=n_harq, self=n_self, new=n_new, reused=n_reused,
                         hard_lowSnr=n_lowsnr, itmax_min=imin, itmax_med=imed, itmax_max=imax,
                         avail_hard=a[0], avail_harq_new=a[1], avail_self_new=a[2],
                         avail_harq_reused=a[3], avail_self_reused=a[4], supplement=0, donated=0))
    print("selected %d short_total %d short_rows %d" % (len(selected), short_total, short_rows), flush=True)
    return selected, plan


_npy_header_cache = {}


def _npy_header(fp):
    ver = np.lib.format.read_magic(fp)
    if ver == (1, 0):
        return np.lib.format.read_array_header_1_0(fp)
    if ver == (2, 0):
        return np.lib.format.read_array_header_2_0(fp)
    return np.lib.format._read_array_header(fp, ver)


def _discard(fp, n, chunk=1 << 20):
    while n > 0:
        k = min(n, chunk)
        fp.read(k)
        n -= k


def stream_member(path, member, targets, cb):
    with zipfile.ZipFile(path) as zf, zf.open(member) as fp:
        shape, _, dt = _npy_header(fp)
        row_bytes = int(np.prod(shape[1:])) * dt.itemsize
        cur = 0
        for row, j in targets:
            _discard(fp, (row - cur) * row_bytes)
            data = fp.read(row_bytes)
            cb(j, np.frombuffer(data, dtype=dt).reshape(shape[1:]))
            cur = row + 1


FILES = []
PARTS_DIR = ""


def supplement_bins(pools, quotas, files, plan):
    """Fill every short bin from the spare of its adjacent bins (same modulation).

    Adjacency is the bin grid: within one Manhattan distance (|d SNR index| + |d bucket index|) the
    SNR neighbours go before the bucket (PRB) neighbours; then the next distance, and so on until
    the gap is closed. The donor's spare is its sorted pool after its own quota, so the same
    hard -> harq -> self order continues into the supplement. Each supplement row remembers the bin
    whose gap it fills (selection column supplement_for); the plan marks supplement (filled) and
    donated (given away).
    """
    by_key = {(r["mod"], int(r["bucket"]), r["snr_band"]): r for r in plan}
    shorts = [k for k in sorted(by_key) if by_key[k]["short"] > 0]
    out = []
    used = collections.defaultdict(int)   # how much of a donor's spare is already given away
    for key in shorts:
        mod, b, s = key
        gap = by_key[key]["short"]
        bi = BUCKETS.index(b)
        si = SNR_NAMES.index(s)
        target = "%s|%s|%s" % key
        for d in range(1, len(BUCKETS) + len(SNR_NAMES) + 1):
            if gap <= 0:
                break
            cand = []
            for db in range(-d, d + 1):
                ds = d - abs(db)
                for sg in ((0,) if ds == 0 else (-1, 1)):
                    b2 = bi + db
                    s2 = si + sg * ds
                    if 0 <= b2 < len(BUCKETS) and 0 <= s2 < len(SNR_NAMES):
                        cand.append((abs(db), abs(ds), db, sg, b2, s2))
            cand.sort()
            for _, _, db, sg, b2, s2 in cand:
                if gap <= 0:
                    break
                nk = (mod, BUCKETS[b2], SNR_NAMES[s2])
                nrow = by_key[nk]
                codes = pools.get(nk, [])
                start = quotas[nk] + used[nk]
                if len(codes) <= start:
                    continue
                spare = codes[start:]
                take = min(gap, len(spare))
                for code in spare[:take]:
                    row, fi, rand, it, imax, cls, excl = decode_code(code)
                    path = files[fi][1]
                    gate = 0 if (cls == 0 and "lowSnr" in os.path.basename(path)) else 1
                    out.append((fi, row, cls, excl, kind_of(path), "supplement", it, imax, gate,
                                target))
                used[nk] += take
                nrow["donated"] += take
                by_key[key]["supplement"] += take
                gap -= take
        if gap > 0:
            print("  WARN", key, "still short", gap, flush=True)
        by_key[key]["short"] = gap
    return out


def write_part(job):
    fi, items = job
    d = "%s/%05d" % (PARTS_DIR, fi)
    os.makedirs(d, exist_ok=True)
    n = len(items)
    X = np.lib.format.open_memmap(d + "/X.npy", mode="w+", dtype=np.float16, shape=(n, 612, 64))
    H = np.lib.format.open_memmap(d + "/H.npy", mode="w+", dtype=np.float16, shape=(n, 612, 14, 2))
    bits = np.lib.format.open_memmap(d + "/bits.npy", mode="w+", dtype=np.uint8, shape=(n, 7344))
    tbits = np.lib.format.open_memmap(d + "/tb_bits.npy", mode="w+", dtype=np.uint8, shape=(n, 6787))
    units = np.empty(n, dtype=object)
    is_harq = np.zeros(n, np.uint8)
    small = {k: np.zeros(n, dt) for k, dt in SMALL.items()}
    src, path = FILES[fi]
    base = os.path.basename(path)
    z = np.load(path, allow_pickle=True)
    zs = {k: z[k] for k in SMALL}
    gate = np.asarray(z["gate_ok"]) if "gate_ok" in z.files else None
    zu = z["unit"]
    z.close()
    rows_out = []
    for ii, (row, kind, origin, supp) in enumerate(items):
        for k in SMALL:
            small[k][ii] = zs[k][row]
        units[ii] = zu[row]
        is_harq[ii] = 1 if kind == "harq" else 0
        g = int(gate[row]) if gate is not None else 1
        rows_out.append((src, base, row, int(zs["qm"][row]), int(zs["alloc_nof_prb"][row]),
                         sbin_scalar(float(zs["snr_nominal"][row])), kind, origin,
                         int(zs["iterations"][row]), int(zs["iterations_max"][row]), g, supp))
    tgt = sorted([(row, ii) for ii, (row, kind, origin, supp) in enumerate(items)])
    stream_member(path, "X.npy", tgt, lambda jj, a: X.__setitem__(jj, a))
    stream_member(path, "H.npy", tgt, lambda jj, a: H.__setitem__(jj, a))

    def _bits(jj, a, rows_out=rows_out, zs=zs):
        row = rows_out[jj][2]
        nb = (int(zs["nof_bits"][row]) + 7) // 8
        bits[jj, :nb] = a[:nb]

    def _tb(jj, a, rows_out=rows_out, zs=zs):
        row = rows_out[jj][2]
        nt = (int(zs["nof_tb_bits"][row]) + 7) // 8
        tbits[jj, :nt] = a[:nt]

    stream_member(path, "bits.npy", tgt, _bits)
    stream_member(path, "tb_bits.npy", tgt, _tb)
    for a in (X, H, bits, tbits):
        a.flush()
    del X, H, bits, tbits
    for k, a in small.items():
        np.save(d + "/" + k + ".npy", a)
    np.save(d + "/is_harq.npy", is_harq)
    np.save(d + "/units.npy", units)
    with open(d + "/selection.csv", "w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["source", "file", "row", "qm", "prb", "snr_band", "kind", "origin",
                    "iterations", "iterations_max", "gate_ok", "supplement_for"])
        w.writerows(rows_out)
    return fi, n


def _part_ok(parts, fi, items):
    """True when a part directory holds exactly this item list (for --resume)."""
    d = "%s/%05d" % (parts, fi)
    selp = d + "/selection.csv"
    if not os.path.exists(selp):
        return False
    try:
        rows = list(csv.DictReader(open(selp)))
    except Exception:
        return False
    if len(rows) != len(items):
        return False
    for r, (row, kind, origin, supp) in zip(rows, items):
        if (int(r["row"]), r["kind"], r["origin"], r["supplement_for"]) != (row, kind, origin, supp):
            return False
    for name in ["X", "H", "bits", "tb_bits"]:
        p = d + "/" + name + ".npy"
        if not os.path.exists(p):
            return False
        try:
            if np.load(p, mmap_mode="r").shape[0] != len(items):
                return False
        except Exception:
            return False
    for name in SMALL:
        if not os.path.exists(d + "/" + name + ".npy"):
            return False
    return True


def write_dataset(files, selected, plan, manifest, out, workers, resume=False):
    if not selected:
        raise SystemExit("nothing selected")
    os.makedirs(out, exist_ok=True)
    groups = collections.defaultdict(list)
    for fi, row, cls, excl, kind, origin, it, imax, gate, supp in selected:
        groups[fi].append((row, kind, origin, supp))
    parts = out + "/_parts"
    os.makedirs(parts, exist_ok=True)
    global FILES, PARTS_DIR
    FILES = files
    PARTS_DIR = parts
    tasks = list(groups.items())
    kept = {}
    if resume:
        kept = {fi: len(items) for fi, items in tasks if _part_ok(parts, fi, items)}
        tasks = [(fi, items) for fi, items in tasks if fi not in kept]
        print("resume: %d parts kept, %d to write" % (len(kept), len(tasks)), flush=True)
    t0 = time.time()
    with Pool(workers) as pool:
        results = dict(pool.map(write_part, tasks)) if tasks else {}
    results.update(kept)
    print("parts done in %d s (%d files with rows)" % (round(time.time() - t0), len(tasks)), flush=True)
    total = sum(results.values())
    X = np.lib.format.open_memmap(out + "/X.npy", mode="w+", dtype=np.float16, shape=(total, 612, 64))
    H = np.lib.format.open_memmap(out + "/H.npy", mode="w+", dtype=np.float16, shape=(total, 612, 14, 2))
    bits = np.lib.format.open_memmap(out + "/bits.npy", mode="w+", dtype=np.uint8, shape=(total, 7344))
    tbits = np.lib.format.open_memmap(out + "/tb_bits.npy", mode="w+", dtype=np.uint8, shape=(total, 6787))
    small_acc = {k: [] for k in SMALL}
    ish, units, rows_all = [], [], []
    off = 0
    for fi in sorted(results):
        d = "%s/%05d" % (parts, fi)
        n = results[fi]
        for name, outm in (("X", X), ("H", H), ("bits", bits), ("tb_bits", tbits)):
            a = np.load(d + "/" + name + ".npy", mmap_mode="r")
            for i in range(0, n, 20000):
                outm[off + i:off + min(i + 20000, n)] = a[i:min(i + 20000, n)]
            del a
        for k in SMALL:
            small_acc[k].append(np.load(d + "/" + k + ".npy"))
        ish.append(np.load(d + "/is_harq.npy"))
        units.append(np.load(d + "/units.npy", allow_pickle=True))
        rows_all += list(csv.DictReader(open(d + "/selection.csv")))
        off += n
        import shutil as _shutil
        _shutil.rmtree(d, ignore_errors=True)
    for a in (X, H, bits, tbits):
        a.flush()
    del X, H, bits, tbits
    for k, a in small_acc.items():
        np.save(out + "/" + k + ".npy", np.concatenate(a))
    np.save(out + "/is_harq.npy", np.concatenate(ish))
    np.save(out + "/units.npy", np.concatenate(units))
    with open(out + "/selection.csv", "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=list(rows_all[0]))
        w.writeheader()
        w.writerows(rows_all)
    with open(out + "/plan.csv", "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=list(plan[0]))
        w.writeheader()
        w.writerows(plan)
    manifest = dict(manifest)
    manifest["selected"] = total
    manifest["origin_counts"] = dict(collections.Counter(r["origin"] for r in rows_all))
    manifest["kind_counts"] = dict(collections.Counter(r["kind"] for r in rows_all))
    manifest["source_counts"] = dict(collections.Counter(r["source"] for r in rows_all))
    json.dump(manifest, open(out + "/manifest.json", "w"), indent=1)
    import shutil
    shutil.rmtree(parts, ignore_errors=True)
    print("V10 DONE %d" % total, flush=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--save-selection", default="")
    ap.add_argument("--write-from", default="")
    ap.add_argument("--workers", type=int, default=6)
    ap.add_argument("--resume", action="store_true")
    ap.add_argument("--limit-files", type=int, default=0)
    ap.add_argument("--limit-bins", type=int, default=0)
    ap.add_argument("--out", default=OUT)
    args = ap.parse_args()

    if args.write_from:
        state = pickle.load(open(args.write_from, "rb"))
        write_dataset(state["files"], state["selected"], state["plan"], state["manifest"],
                      args.out, args.workers, args.resume)
        return

    have = load_excluded()
    print("excluded keys from %d earlier sets: %d" % (len(OLD_SETS), len(have)), flush=True)
    files = list_files(args.limit_files)
    print("files %d" % len(files), flush=True)
    calib, pools, avail = scan(files, have)
    avail_total = {k: sum(v) for k, v in avail.items()}
    quotas, leftover = plan_quotas(avail_total)
    short_bins = [k for k, q in quotas.items() if avail_total.get(k, 0) < q]
    print("quota plan: %d bins, target %d (budget %d, floor %d, add %d, leftover %d)" % (
        len(quotas), sum(quotas.values()), BUDGET, FLOOR, sum(a[3] for a in ADD), leftover), flush=True)
    print("bins whose pool is below the target: %d, total shortfall %d" % (
        len(short_bins), sum(quotas[k] - avail_total.get(k, 0) for k in short_bins)), flush=True)
    for k in sorted(short_bins, key=lambda k: -(quotas[k] - avail_total.get(k, 0)))[:20]:
        print("   short", k, "quota", quotas[k], "avail", avail_total.get(k, 0), flush=True)
    selected, plan = select(files, pools, avail, quotas, args.limit_bins)
    first_pass_rows = sum(1 for r in plan if r["short"] > 0)
    first_pass_total = sum(r["short"] for r in plan)
    supp = supplement_bins(pools, quotas, files, plan)
    print("supplement: %d rows from adjacent bins; still short %d rows / %d rows" % (
        len(supp), sum(1 for r in plan if r["short"] > 0),
        sum(r["short"] for r in plan)), flush=True)
    selected = selected + supp
    manifest = dict(dataset="s2w2v10", seed=SEED, order="hard -> harq (iterations_max desc) -> self "
                    "(iterations_max desc); new before reused",
                    quota_source="v8 plan rule on the expanded mother set: floor 300 target over all "
                    "352 bins, proportional spare x weight, the five add cells", quota_bins=len(quotas),
                    quota_total=sum(quotas.values()), gate="quality_gates v2 over w2,s2_amc,s2_mcs,"
                    "datasets_full_s2_amc_cap200", hard_set="datasets_w2s2_hard (all gate_ok)",
                    excluded_sets=[os.path.basename(d) for d in OLD_SETS],
                    excluded_keys=len(have))
    manifest.update(summarise(files, selected, quotas))
    manifest["first_pass_short_rows"] = first_pass_rows
    manifest["first_pass_short_total"] = first_pass_total
    manifest["supplement_total"] = len(supp)
    manifest["supplement_bins"] = sum(1 for r in plan if r["supplement"] > 0)
    manifest["short_rows"] = sum(1 for r in plan if r["short"] > 0)
    manifest["short_total"] = sum(r["short"] for r in plan)
    print({k: v for k, v in manifest.items() if k not in ("excluded_sets",)})
    # class composition of the selection
    comp = collections.Counter()
    for fi, row, cls, excl, kind, origin, it, imax, gate, supp in selected:
        comp["class%d_%s" % (cls, "reused" if excl else "new")] += 1
    print("composition:", dict(comp))
    # iterations distribution of the selection
    itmax = np.array([s[7] for s in selected])
    it = np.array([s[6] for s in selected])
    if itmax.size:
        print("iterations_max: min %d med %d max %d; >20: %d (%.1f%%); iterations: med %d"
              % (itmax.min(), np.median(itmax), itmax.max(), int((itmax > 20).sum()),
                 100.0 * (itmax > 20).mean(), np.median(it) if it.size else 0))
    for r in sorted(plan, key=lambda r: -r["quota"])[:8]:
        print("  bin", r["mod"], r["bucket"], r["snr_band"], "q", r["quota"], "drawn", r["drawn"],
              "hard", r["hard"], "harq", r["harq"], "self", r["self"], "itmax_med", r["itmax_med"])
    if args.save_selection:
        pickle.dump(dict(files=files, selected=selected, plan=plan, manifest=manifest,
                         avail_total=avail_total, quotas={k: v for k, v in quotas.items()}),
                    open(args.save_selection, "wb"))
        print("saved", args.save_selection, flush=True)
    if args.dry_run:
        print("DRY RUN, not writing", flush=True)
        return
    write_dataset(files, selected, plan, manifest, args.out, args.workers, args.resume)


if __name__ == "__main__":
    main()
