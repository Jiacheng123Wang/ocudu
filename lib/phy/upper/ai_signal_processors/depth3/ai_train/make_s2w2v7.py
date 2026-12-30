#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""s2w2v7 / s2w2v8: uniform per-deployment-bin base plus the cliff and A10-region supplements.

WHY THE BUCKET AXIS. The runtime picks the smallest CoreML bucket covering 12*PRB + 96
subcarriers, so every PRB inside one bucket produces the SAME input width. Binning by bucket is
therefore "one bin per geometry"; binning by PRB would split identical tensors.

THE WITHIN-BIN ORDER is rare first, with a cap so a rare class cannot take over its parent:
  harq: hard-harq up to 50% of the bin's harq share (14% of the quota), easy-harq fills the
        rest of that share;
  self: hard-self up to 30% of the bin's self remainder, easy-self fills the rest;
  if the bin is still short after easy-self, the remaining harq samples fill it (the 14% share
  is a PREFERENCE, not a cap on the total).
Excluded samples (the earlier sets) are reused only when a bin cannot otherwise reach its quota.

Usage:
  make_s2w2v7.py --version v7 [--dry-run] [--workers N] [--limit-files N]
"""
import argparse
import collections
import csv
import glob
import json
import math
import os
import sys
import time
import zipfile
from multiprocessing import Pool

import numpy as np

import quality_gates as QG

W2 = "/mnt/corpus/datasets_full_w2"
S2 = "/mnt/corpus/datasets_full_s2_amc"
MCS = "/mnt/corpus/datasets_full_s2_mcs"
V5 = "/home/jwang/work/ai_phy_train/data/datasets_s2w2v5"
V7 = "/home/jwang/work/ai_phy_train/data/datasets_s2w2v7"
V7A = "/home/jwang/work/ai_phy_train/data/datasets_s2w2v7a"
V6 = "/home/jwang/work/ai_phy_train/data/datasets_s2w2v6"

BUCKETS = [108, 180, 252, 324, 396, 468, 540, 612]
MOD = {2: "QPSK", 4: "16QAM", 6: "64QAM", 8: "256QAM"}
SNRS = [("<0", -1e9, 0), ("0-6", 0, 6), ("6-10", 6, 10), ("10-14", 10, 14), ("14-18", 14, 18),
        ("18-20", 18, 20), ("20-22", 20, 22), ("22-24", 22, 24), ("24-26", 24, 26),
        ("26-30", 26, 30), (">=30", 30, 1e12)]
# the cells that get a supplement on top of the base, and its size per version
CLIFF_BINS = [("256QAM", 180, "24-26")]
REGION_BINS = [("256QAM", 612, "24-26"), ("256QAM", 612, "26-30")]
PLANS = {
    # `add` is the per-cell supplement: (modulation, bucket width, snr band, extra rows). It is part of
    # the budget, not on top of it. v8 is a quarter-scale v7 PLUS the v7a cells -- same shape, 180k.
    "v7": dict(budget=720_000, floor=1_300,
               add=[("256QAM", 180, "24-26", 30_000), ("256QAM", 612, "24-26", 20_000),
                    ("256QAM", 612, "26-30", 20_000)]),
    "v8": dict(budget=180_000, floor=300,
               add=[("256QAM", 180, "24-26", 7_500), ("256QAM", 612, "24-26", 5_000),
                    ("256QAM", 612, "26-30", 5_000), ("256QAM", 612, "22-24", 2_500),
                    ("256QAM", 612, "20-22", 1_250)]),
    # v7a: the incremental supplement. The 59 measured regressions of A10/A11 fall in
    # 256QAM x 38-51 PRB, and 5 of them BELOW 24 dB (22-24: 4, 20-22: 1), which the v7 plan left
    # unsupplemented. This set adds only those cells, to be trained as the union "v7,v7a".
    # Only the cells that the measurements point at. `file_pool` keeps the draw inside the files
    # that actually hold those cells: 15k rows spread over 2 800 files would decompress every leg in
    # the corpus for a handful of rows each (measured: ~8 h), while the candidates are concentrated
    # -- two files already hold 15,474 of them.
    "v7a": dict(budget=15_000, floor=0, cliff=0, region=0, file_pool=2.0,
                explicit={"256QAM|612|22-24": 10_000, "256QAM|612|20-22": 5_000}),
}
# the gain-per-unit weights of memo sections 16.4 / 19.3 P2, on the bucket axis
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


def allocate(avail, budget, floor):
    """Floor per bin, then the remainder proportional to spare availability x cell weight."""
    quota = {k: min(v, floor) for k, v in avail.items()}
    remaining = budget - sum(quota.values())
    for _ in range(40):
        if remaining <= 0:
            break
        spare = {k: avail[k] - quota[k] for k in avail if avail[k] > quota[k]}
        if not spare:
            break
        weighted = {}
        for k in spare:
            mod, bucket, snr = k.split("|")
            weighted[k] = spare[k] * cell_weight(mod, int(bucket), snr)
        total_w = sum(weighted.values())
        if total_w <= 0:
            break
        granted = 0
        for k, w in weighted.items():
            add = min(int(remaining * w / total_w), spare[k])
            if add > 0:
                quota[k] += add
                granted += add
        remaining -= granted
        if granted == 0:
            break
    return quota
HARQ_SHARE = 0.14
HARD_HARQ_CAP = 0.50
HARD_SELF_CAP = 0.30
SEED = 20261211
SMALL = {"nof_bits": np.int32, "nof_tb_bits": np.int32, "alloc_first_prb": np.uint8,
         "alloc_nof_prb": np.uint8, "dmrs_bitmap": np.uint16, "qm": np.uint8,
         "snr_nominal": np.float32, "rnti": np.uint16, "n_id": np.uint16, "rv": np.uint8,
         "uci_nof_harq_ack": np.int32, "uci_ack_re": np.int32, "uci_ack_rvd_re": np.int32,
         "uci_csi1_re": np.int32, "sigma2_over_r2": np.float32, "iterations": np.int64,
         "iterations_max": np.int64}


def bucket_index(prb):
    need = 12 * int(prb) + 96
    for i, b in enumerate(BUCKETS):
        if b >= need:
            return i
    return len(BUCKETS) - 1


P2B = np.array([bucket_index(n) for n in range(0, 52)], dtype=np.int64)


def sbin(snr):
    for name, lo, hi in SNRS:
        if lo <= snr < hi:
            return name
    return ">=30"


def plan_bin(quota, se, sh, he, hh):
    """Per-bin class targets under the rare-first order and the hard caps."""
    share = int(HARQ_SHARE * quota)
    hh_draw = min(hh, int(HARD_HARQ_CAP * share))
    he_draw = min(he, share - hh_draw)
    harq = hh_draw + he_draw
    self_quota = max(0, min(quota - harq, se + sh))
    hsd = min(sh, int(HARD_SELF_CAP * self_quota))
    es = min(se, self_quota - hsd)
    short = quota - (harq + hsd + es)
    if short > 0 and (he + hh) > harq:          # all-harq bins: the leftover harq fills the bin
        extra = min(short, he + hh - harq)
        allow = max(0, int(HARD_HARQ_CAP * (harq + extra)) - hh_draw)
        add_h = min(allow, hh - hh_draw, extra)
        add_e = min(extra - add_h, he - he_draw)
        hh_draw += add_h
        he_draw += add_e
        harq += add_h + add_e
        short = quota - (harq + hsd + es)
    return hh_draw, he_draw, hsd, es, short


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


def load_excluded(dirs):
    """Keys (source, file, row) of the earlier sets a new draw avoids when it can."""
    have = set()
    for directory in dirs:
        path = os.path.join(directory, "selection.csv")
        if not os.path.exists(path):
            print(f"  WARN no selection manifest at {path}", flush=True)
            continue
        for row in csv.DictReader(open(path)):
            source = row["source"]
            if not source.startswith("datasets_full_"):
                source = {"w2": "datasets_full_w2", "s2_amc": "datasets_full_s2_amc",
                          "s2_mcs": "datasets_full_s2_mcs"}.get(source, source)
            have.add((source, row["file"], int(row["row"])))
    return have


# THE WRITE CONTEXT. `write_part` must live at module level: a Pool worker pickles the function
# by reference, and a function defined inside main() cannot be pickled (that was the first v7
# crash -- "Can't pickle local object 'main.<locals>.write_part'").
FILES = []
PARTS_DIR = ""


def write_part(job):
    fi, items = job
    d = f"{PARTS_DIR}/{fi:05d}"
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
    zu = z["unit"]
    z.close()
    rows_out = []
    for ii, (row, kind, origin) in enumerate(items):
        for k in SMALL:
            small[k][ii] = zs[k][row]
        units[ii] = zu[row]
        is_harq[ii] = 1 if kind == "harq" else 0
        rows_out.append((src, base, row, int(zs["qm"][row]), int(zs["alloc_nof_prb"][row]),
                         sbin(float(zs["snr_nominal"][row])), kind, origin))
    tgt = sorted([(row, ii) for ii, (row, kind, origin) in enumerate(items)])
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
        w.writerow(["source", "file", "row", "qm", "prb", "snr_band", "kind", "origin"])
        w.writerows(rows_out)
    return fi, n

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--version", choices=sorted(PLANS), required=True)
    parser.add_argument("--dry-run", action="store_true")
    parser.add_argument("--workers", type=int, default=6)
    parser.add_argument("--limit-files", type=int, default=0, help="debug: cap the file count")
    parser.add_argument("--unit-dedupe", action="store_true",
                        help="keep one row per (source, unit, kind); OFF by default because a "
                             "repeated unit is the same TB replayed under another channel/noise/PRB "
                             "-- a different sample, and the diversity is wanted")
    parser.add_argument("--out", default="")
    args = parser.parse_args()

    plan = PLANS[args.version]
    out = os.path.expanduser(args.out or f"/home/jwang/work/ai_phy_train/data/datasets_s2w2{args.version}")

    excluded_dirs = {"v7": [V5], "v8": [V5, V6, V7, V7A], "v7a": [V5, V6, V7]}[args.version]
    have = load_excluded(excluded_dirs)
    print(f"excluded keys from {[os.path.basename(d) for d in excluded_dirs]}: {len(have):,}", flush=True)

    files = []
    for directory in (W2, S2, MCS):
        found = sorted(glob.glob(directory + "/*.npz"))
        if args.limit_files:
            found = found[:args.limit_files]
        files += [(os.path.basename(directory), p) for p in found]
    print(f"files {len(files)}", flush=True)
    file_index = {(src, os.path.basename(path)): fi for fi, (src, path) in enumerate(files)}

    # gate calibration over the metadata only
    Q, P, S, R, G = [], [], [], [], []
    for _, path in files:
        z = np.load(path, allow_pickle=True)
        Q.extend(np.asarray(z["qm"]).tolist())
        P.extend(np.asarray(z["alloc_nof_prb"]).astype(int).tolist())
        S.extend(np.asarray(z["snr_nominal"], dtype=float).tolist())
        R.extend(np.asarray(z["pilot_ls_ratio"], dtype=float).tolist())
        G.extend(np.asarray(z["sigma2_over_r2"], dtype=float).tolist())
        z.close()
    calib = QG.calibrate(Q, P, S, R, G)
    del Q, P, S, R, G
    print(f"gate calib groups {len(calib)}", flush=True)

    # one pass: collect the qualified candidates per bin/class, and remember excluded ones for reuse
    pref = collections.defaultdict(list)
    fallback = collections.defaultdict(list)
    unit_seen = set()      # only used with --unit-dedupe
    for fi, (src, path) in enumerate(files):
        base = os.path.basename(path)
        kind = "self" if base.endswith("_self.npz") else ("harq" if base.endswith("_harq.npz") else None)
        if kind is None:
            continue
        z = np.load(path, allow_pickle=True)
        qm = np.asarray(z["qm"])
        prb = np.asarray(z["alloc_nof_prb"]).astype(int)
        snr = np.asarray(z["snr_nominal"], dtype=float)
        plr = np.asarray(z["pilot_ls_ratio"], dtype=float)
        sg = np.asarray(z["sigma2_over_r2"], dtype=float)
        it = np.asarray(z["iterations"]).astype(int)
        itmax = np.asarray(z["iterations_max"]).astype(int)
        ok = QG.gate_mask(qm, prb, snr, plr, sg, calib) & np.isfinite(snr) & (it <= itmax)
        bidx = P2B[np.clip(prb, 0, 51)]
        units_arr = z["unit"]
        for i in np.where(ok)[0]:
            mod = MOD.get(int(qm[i]))
            if mod is None:
                continue
            if args.unit_dedupe:
                ukey = (src, str(units_arr[i]), kind)
                if ukey in unit_seen:
                    continue
                unit_seen.add(ukey)
            sb = sbin(float(snr[i]))
            hard = 1 if 7 <= it[i] <= 20 else 0
            code = fi * 2_000_000 + int(i)
            key = (mod, int(bidx[i]), sb, kind, hard)
            if (src, base, int(i)) in have:
                fallback[key].append((src, base, int(i)))
            else:
                pref[key].append(code)
        z.close()
    total_pref = sum(len(v) for v in pref.values())
    print(f"preferred candidates {total_pref:,}", flush=True)

    # THE FILE POOL OF AN EXPLICIT PLAN. Candidates for a single cell cluster in a few legs, and the
    # write cost is per FILE (four zip members are decompressed to reach the selected rows), not per
    # row. Keeping the draw inside the densest files turns an eight-hour build into minutes.
    if plan.get("explicit"):
        cells = set(plan["explicit"])
        per_file = collections.Counter()
        for (mod, bi, sb, kind, hard), codes in pref.items():
            if f"{mod}|{BUCKETS[bi]}|{sb}" in cells:
                for code in codes:
                    per_file[code // 2_000_000] += 1
        need = int(sum(plan["explicit"].values()) * plan.get("file_pool", 2.0))
        allowed, acc = set(), 0
        for fi, count in per_file.most_common():
            allowed.add(fi)
            acc += count
            if acc >= need or len(allowed) >= 40:
                break
        for key in list(pref):
            mod, bi, sb, kind, hard = key
            if f"{mod}|{BUCKETS[bi]}|{sb}" in cells:
                pref[key] = [code for code in pref[key] if code // 2_000_000 in allowed]
        print(f"file pool {len(allowed)} files holding {acc:,} candidates for {sum(plan['explicit'].values()):,} rows",
              flush=True)

    # availability per bin, then the quota plan
    bins = collections.defaultdict(lambda: [0, 0, 0, 0])   # self_easy, self_hard, harq_easy, harq_hard
    for (mod, bi, sb, kind, hard), rows in pref.items():
        idx = 0 if kind == "self" and not hard else 1 if kind == "self" else 2 if not hard else 3
        bins[(mod, bi, sb)][idx] += len(rows)

    # the allocator's keys must carry the bucket WIDTH, exactly like the per-cell lookups below
    avail = {f"{mod}|{BUCKETS[bi]}|{sb}": sum(v) for (mod, bi, sb), v in bins.items()}
    if plan.get("explicit"):
        quota_str = dict(plan["explicit"])
    else:
        supplement = sum(add[3] for add in plan.get("add", []))
        quota_str = allocate(avail, plan["budget"] - supplement, plan["floor"])
    quota = {}
    for key, (se, sh, he, hh) in bins.items():
        mod, bi, sb = key
        k = f"{mod}|{BUCKETS[bi]}|{sb}"     # the plan keys carry the bucket WIDTH, not its index
        q = quota_str.get(k, 0)
        if plan.get("explicit"):
            quota[key] = min(q, se + sh + he + hh)
            continue
        extra = sum(add[3] for add in plan.get("add", [])
                    if add[0] == mod and add[1] == BUCKETS[bi] and add[2] == sb)
        if extra:
            q = min(se + sh + he + hh, q + extra)
        quota[key] = q

    rng = np.random.default_rng(SEED)
    selected = []
    targets_rows = []
    short_total = 0
    for key in sorted(quota):
        mod, bi, sb = key
        q = quota[key]
        se, sh, he, hh = bins[key]
        hh_d, he_d, sh_d, se_d, short = plan_bin(q, se, sh, he, hh)
        drawn = hh_d + he_d + sh_d + se_d
        short_total += short
        for kind, hard, want in (("harq", 1, hh_d), ("harq", 0, he_d),
                                 ("self", 1, sh_d), ("self", 0, se_d)):
            if want <= 0:
                continue
            pool = pref.get((mod, bi, sb, kind, hard), [])
            take = min(want, len(pool))
            if take:
                picked = rng.choice(len(pool), size=take, replace=False) if take < len(pool) else range(len(pool))
                for j in picked:
                    selected.append((kind, pool[j] // 2_000_000, pool[j] % 2_000_000, "new"))
            missing = want - take
            if missing > 0:            # reuse an excluded row of the same bin/class
                for src0, f0, row0 in fallback.get((mod, bi, sb, kind, hard), [])[:missing]:
                    selected.append((kind, file_index[(src0, f0)], int(row0), "reused"))
        targets_rows.append(dict(mod=mod, bucket=BUCKETS[bi], snr_band=sb, quota=q, drawn=drawn,
                                 short=short, self_easy=se, self_hard=sh, harq_easy=he, harq_hard=hh,
                                 drew_self_easy=se_d, drew_self_hard=sh_d,
                                 drew_harq_easy=he_d, drew_harq_hard=hh_d))
    N = len(selected)
    print(f"selected {N:,} short {short_total:,}", flush=True)
    if args.dry_run:
        print("DRY RUN, not writing", flush=True)
        return

    # write, one worker per file group (same layout as make_s2w2v6.py)
    os.makedirs(out, exist_ok=True)
    groups = collections.defaultdict(list)
    for kind, fi, row, origin in selected:
        groups[fi].append((row, kind, origin))
    parts = out + "/_parts"
    os.makedirs(parts, exist_ok=True)
    global FILES, PARTS_DIR
    FILES = files
    PARTS_DIR = parts


    tasks = list(groups.items())
    if not tasks:
        raise SystemExit("nothing selected: check that the quota keys match the plan "
                         "(bucket WIDTH in the key, not the bucket index)")
    t0 = time.time()
    with Pool(args.workers) as pool:
        results = dict(pool.map(write_part, tasks))
    print(f"parts done in {round(time.time() - t0)} s", flush=True)

    total = sum(results.values())
    X = np.lib.format.open_memmap(out + "/X.npy", mode="w+", dtype=np.float16, shape=(total, 612, 64))
    H = np.lib.format.open_memmap(out + "/H.npy", mode="w+", dtype=np.float16, shape=(total, 612, 14, 2))
    bits = np.lib.format.open_memmap(out + "/bits.npy", mode="w+", dtype=np.uint8, shape=(total, 7344))
    tbits = np.lib.format.open_memmap(out + "/tb_bits.npy", mode="w+", dtype=np.uint8, shape=(total, 6787))
    small_acc = {k: [] for k in SMALL}
    ish, units, rows_all = [], [], []
    off = 0
    for fi in sorted(results):
        d = f"{parts}/{fi:05d}"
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
        # free each part as soon as it is merged: at v7's ~87 GB the parts plus the final
        # arrays would otherwise need twice the disk (211's home has ~179 GB free)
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
        w = csv.DictWriter(fh, fieldnames=["source", "file", "row", "qm", "prb", "snr_band", "kind", "origin"])
        w.writeheader()
        w.writerows(rows_all)
    with open(out + "/plan.csv", "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=list(targets_rows[0]))
        w.writeheader()
        w.writerows(targets_rows)
    json.dump(dict(dataset=f"s2w2{args.version}", plan=plan, selected=total,
                   origin_counts=dict(collections.Counter(r["origin"] for r in rows_all)),
                   kind_counts=dict(collections.Counter(r["kind"] for r in rows_all)),
                   source_counts=dict(collections.Counter(r["source"] for r in rows_all))),
              open(out + "/manifest.json", "w"), indent=1)
    import shutil
    shutil.rmtree(parts, ignore_errors=True)
    print(f"{args.version.upper()} DONE {total:,}", flush=True)


if __name__ == "__main__":
    main()
