#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

"""Extract a narrow-band 256QAM training set from the Cap6Save mother sets.

THE CELL.  qm == 8 (256QAM) and alloc_nof_prb <= 8.  The receiver's narrow expert is exactly this cell, and the
e20 diagnosis put essentially all of the deficit in 256QAM x 4-5 PRB x 24-26 dB.

THE SELECTION (user's rules, 2026-11-29):
  * HARQ first, then self with iterations >= 4, then the rest of the self samples;
  * balance PRB and SNR: a uniform cap per (PRB, SNR-band) cell, so no cell is drowned by 2 PRB or 6-8 PRB;
  * no oversampling; hard total cap (default 200 000);
  * the cap is the largest C with sum_cell min(unique_count_cell, C) <= cap, so the budget is used where data exists
    and the rare 3/4/5-PRB cells are kept whole.

THE OUTPUT.  An mmap-friendly directory (one .npy per array) that `train_depth3.Batches` reads directly, plus
selection.csv / manifest.json for the audit.  Written on the training host; rsync it to the Mac afterwards.
"""
import argparse, csv, glob, json, os, pickle, re, sys
import numpy as np

DIRS = ["/mnt/corpus/datasets_full_s2_amc_Cap6Save",
        "/mnt/corpus/datasets_full_s2_mcs_Cap6Save",
        "/mnt/corpus/datasets_full_w2_Cap6Save"]
BANDS = [(-1e9, 20.0, "<20"), (20.0, 22.0, "20-22"), (22.0, 24.0, "22-24"),
         (24.0, 26.0, "24-26"), (26.0, 28.0, "26-28"), (28.0, 1e9, "28+")]
# The arrays the trainer reads (ARRAYS + UCI), plus the audit columns.
# THE TWO VARIABLE-WIDTH TARGET ARRAYS.  `bits` and `tb_bits` are per-file widths (the coded/TB bit count of that
# leg's samples); the trainer reads them at the corpus-wide maximum, exactly like datasets_train_w2v3c.  A file whose
# width is shorter is zero-padded on the right and `nof_bits` / `nof_tb_bits` still mask the valid columns.
WIDTHS = {"bits": 7344, "tb_bits": 6787}
ARRAYS = [("X", np.float16), ("H", np.float16), ("bits", np.uint8), ("nof_bits", np.int32),
          ("alloc_first_prb", np.uint8), ("alloc_nof_prb", np.uint8), ("dmrs_bitmap", np.uint16),
          ("qm", np.uint8), ("sigma2_over_r2", np.float32), ("snr_nominal", np.float32),
          ("tb_bits", np.uint8), ("nof_tb_bits", np.int32), ("rnti", np.uint16), ("n_id", np.uint16),
          ("rv", np.uint8)]
UCI = [("uci_nof_harq_ack", np.int32), ("uci_ack_re", np.int32), ("uci_ack_rvd_re", np.int32),
       ("uci_csi1_re", np.int32)]


def band(snr):
    for lo, hi, name in BANDS:
        if lo <= snr < hi:
            return name
    return "28+"


def scan(dirs, prb_max):
    # THE LAST MODULATION TOKEN IS THE SAMPLE'S.  `<leg>_<capture modulation>_..._<sample modulation>_<self|harq>.npz`;
    # the earlier token is the PUSCH modulation used while capturing (e.g. w2_harq_256QAM_ping_1030a_64QAM_self.npz
    # holds 64QAM samples).  Match the token just before _self/_harq, and still filter on the per-sample `qm` column.
    files = []
    for d in dirs:
        for path in glob.glob(d + "/*.npz"):
            if re.search(r"_256QAM_(?:self|harq)\.npz$", os.path.basename(path)):
                files.append(path)
    files = sorted(files)
    pool = []          # (file_idx, row, unit, source, prb, band, iterations, bits)
    for fi, path in enumerate(files):
        z = np.load(path, allow_pickle=True)
        qm = np.asarray(z["qm"]); prb = np.asarray(z["alloc_nof_prb"]).astype(int)
        snr = np.asarray(z["snr_nominal"], dtype=np.float32)
        it = np.asarray(z["iterations"]).astype(int)
        bits = np.asarray(z["nof_tb_bits"]).astype(np.int64)
        units = np.asarray(z["unit"]).astype(str)
        rv = np.asarray(z["rv"]).astype(int)
        src = 1 if path.endswith("_harq.npz") else 0
        # RV0 ONLY.  The HARQ captures keep the RV0 first transmission and use RV1-3 only to decode that RV0 to
        # ground truth; a sample that needs RV1-3 is not a training sample (its ground truth is not established).
        # The 2026-11-29 v1 had rv==0 for all 199 998 rows; this filter keeps a future re-extraction honest.
        rows = np.where((qm == 8) & (prb <= prb_max) & (rv == 0))[0]
        for r in rows:
            pool.append((fi, int(r), units[r], src, int(prb[r]), band(float(snr[r])), int(it[r]), int(bits[r])))
        z.close()
        if (fi + 1) % 25 == 0:
            print(f"scan {fi+1}/{len(files)} pool {len(pool)}", flush=True)
    return files, pool


def pick_class(records, quota, rng):
    """Uniform per-(PRB, SNR) cap inside ONE class; the cap is the largest that fits the class quota."""
    by_cell = {}
    for rec in records:
        by_cell.setdefault((rec[4], rec[5]), []).append(rec)
    def total(c):
        return sum(min(len(v), c) for v in by_cell.values())
    lo, hi = 1, max(len(v) for v in by_cell.values())
    while lo < hi:
        mid = (lo + hi + 1) // 2
        if total(mid) <= quota:
            lo = mid
        else:
            hi = mid - 1
    C = lo
    chosen = []
    for cell, items in sorted(by_cell.items()):
        idx = rng.permutation(len(items))[:C]
        chosen.extend(items[i] for i in idx)
    return chosen, C, by_cell, total(C)


def select(pool, cap, seed, quotas):
    """Dedupe by (unit, source), then CLASS QUOTAS with a uniform per-cell cap inside each class.

    HARQ gets the largest quota, self-critical the next, self-norm the rest.  A class that cannot fill its quota
    hands the remainder to the next one, so the hard cells are never starved by an allocation formula.  This is the
    user's priority order expressed as shares instead of a strict priority, which would let HARQ in the low-SNR
    cells crowd out every self-critical sample.
    """
    rng = np.random.default_rng(seed)
    seen = set()
    classes = {0: [], 1: [], 2: []}      # harq, self-crit, self-norm
    for rec in pool:
        key = (rec[2], rec[3])          # unit, source: the same reception must not enter twice
        if key in seen:
            continue
        seen.add(key)
        cls = 0 if rec[3] == 1 else (1 if rec[6] >= 4 else 2)
        classes[cls].append(rec)
    shares = [quotas["harq"], quotas["crit"], quotas["norm"]]
    q = [int(cap * s) for s in shares]
    q[-1] += cap - sum(q)
    chosen, caps, carry, used_by_class = [], {}, 0, {}
    for cls in (0, 1, 2):
        quota = q[cls] + carry
        sel, C, by_cell, used = pick_class(classes[cls], quota, rng)
        chosen.extend(sel)
        caps[cls] = C
        carry = max(0, quota - used)
        used_by_class[cls] = used
    return chosen, caps, used_by_class, classes


def write(files, chosen, out, seed):
    os.makedirs(out, exist_ok=True)
    N = len(chosen)
    by_file = {}
    for rec in chosen:
        by_file.setdefault(rec[0], []).append(rec[1])
    # preallocate the memmaps from the first file that has a selected row
    first = files[chosen[0][0]]
    z0 = np.load(first, allow_pickle=True)
    shapes, dtypes = {}, {}
    for name, dt in ARRAYS + UCI:
        if name in z0.files:
            shapes[name] = ((N, WIDTHS[name]) if name in WIDTHS else (N,) + z0[name].shape[1:])
            dtypes[name] = z0[name].dtype
    z0.close()
    outmaps = {name: np.lib.format.open_memmap(os.path.join(out, name + ".npy"), mode="w+",
                                               dtype=dtypes[name], shape=shapes[name])
               for name in shapes}
    units = np.empty(N, dtype=f"<U{max(len(r[2]) for r in chosen)}")
    offsets = {}
    pos = 0
    for fi, rows in sorted(by_file.items()):
        z = np.load(files[fi], allow_pickle=True)
        k = len(rows)
        sl = slice(pos, pos + k)
        for name in outmaps:
            if name in WIDTHS:
                outmaps[name][sl, :] = 0
                w = z[name].shape[1]
                if w > WIDTHS[name]:
                    raise SystemExit(f"{name} width {w} exceeds the corpus maximum {WIDTHS[name]}")
                outmaps[name][sl, :w] = z[name][rows]
            else:
                outmaps[name][sl] = z[name][rows]
        units[sl] = [str(z["unit"][r]) for r in rows]
        pos += k
        z.close()
        if pos % 20000 < k:
            print(f"write {pos}/{N}", flush=True)
    np.save(os.path.join(out, "units.npy"), units)
    for name in outmaps:
        outmaps[name].flush()
    with open(os.path.join(out, "selection.csv"), "w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["file", "row", "unit", "source", "prb", "snr_band", "iterations", "nof_tb_bits"])
        for rec in chosen:
            w.writerow([os.path.basename(files[rec[0]]), rec[1], rec[2], "harq" if rec[3] else "self",
                        rec[4], rec[5], rec[6], rec[7]])
    return N


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    ap.add_argument("--cap", type=int, default=200000)
    ap.add_argument("--prb-max", type=int, default=8)
    ap.add_argument("--seed", type=int, default=20261129)
    ap.add_argument("--dirs", nargs="+", default=DIRS)
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--pool-cache", default="")
    ap.add_argument("--quota-harq", type=float, default=0.50)
    ap.add_argument("--quota-crit", type=float, default=0.25)
    ap.add_argument("--quota-norm", type=float, default=0.25)
    args = ap.parse_args()

    if args.pool_cache and os.path.exists(args.pool_cache):
        with open(args.pool_cache, "rb") as fh:
            files, pool = pickle.load(fh)
        print("pool cache", len(pool), flush=True)
    else:
        files, pool = scan(args.dirs, args.prb_max)
        if args.pool_cache:
            with open(args.pool_cache, "wb") as fh:
                pickle.dump((files, pool), fh, protocol=4)
    quotas = {"harq": args.quota_harq, "crit": args.quota_crit, "norm": args.quota_norm}
    chosen, caps, used_by_class, classes = select(pool, args.cap, args.seed, quotas)
    cells = {}
    for r in chosen:
        cells[f"{r[4]}|{r[5]}"] = cells.get(f"{r[4]}|{r[5]}", 0) + 1
    cells = dict(sorted(cells.items()))
    cls = {"harq": sum(1 for r in chosen if r[3] == 1),
           "self_crit": sum(1 for r in chosen if r[3] == 0 and r[6] >= 4),
           "self_norm": sum(1 for r in chosen if r[3] == 0 and r[6] < 4)}
    stats = {"pool": len(pool), "chosen": len(chosen), "cap": args.cap,
             "quota_share": quotas, "class_caps": {"harq": caps[0], "self_crit": caps[1], "self_norm": caps[2]},
             "class_used": {"harq": used_by_class[0], "self_crit": used_by_class[1], "self_norm": used_by_class[2]},
             "class_pool": {"harq": len(classes[0]), "self_crit": len(classes[1]), "self_norm": len(classes[2])},
             "classes": cls, "cells": cells, "seed": args.seed,
             "prb_max": args.prb_max, "dirs": args.dirs}
    print(json.dumps(stats, indent=1), flush=True)
    if args.dry_run:
        return
    N = write(files, chosen, args.out, args.seed)
    stats["written"] = N
    with open(os.path.join(args.out, "manifest.json"), "w") as fh:
        json.dump(stats, fh, indent=1)
    print("WROTE", N, args.out, flush=True)


if __name__ == "__main__":
    main()
