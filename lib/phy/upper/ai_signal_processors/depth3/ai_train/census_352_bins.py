#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""Census the mother corpora into modulation x deployment-bucket x SNR bins (352) x self/harq.

WHY THE BUCKET AXIS AND NOT PRB. The runtime picks the smallest CoreML bucket that covers
12*PRB + 96 subcarriers (train_depth3.py, the export comment states the same rule). Every PRB
value inside one bucket therefore yields the SAME input width, so splitting PRB further adds no
geometric diversity -- it only re-splits identical tensors. Splitting at the bucket boundaries
does: each bin is one deployment geometry.

SNR edges and labels are imported from census_176_bins.py, so this table and the memo's 176-bin
tables agree by construction. self/harq comes from the file suffix (`_self` / `_harq`), which is
the only reliable marker: the npz `source` field is all zeros.

Usage:
  census_352_bins.py --dir <mother> [--dir <mother> ...] [--json OUT] [--jobs N]
"""
import argparse
import glob
import json
import os
from multiprocessing import Pool

import numpy as np

from census_176_bins import SNR_EDGES, SNR_LABELS

BUCKETS = [108, 180, 252, 324, 396, 468, 540, 612]
PRB_RANGES = ["1", "2-7", "8-13", "14-19", "20-25", "26-31", "32-37", "38-51"]
MODS = ["QPSK", "16QAM", "64QAM", "256QAM"]
QM_TO_MOD = {2: 0, 4: 1, 6: 2, 8: 3}
NOF_BINS = len(MODS) * len(BUCKETS) * len(SNR_LABELS)
HARD_LO, HARD_HI = 7, 20   # the hard band of the v1/v5 design: iterations 7-20
EASY_HARD = False          # set by --easy-hard


def bucket_index(prb):
    """Deployment bucket index for one PRB count: smallest bucket covering 12*prb + 96."""
    need = 12 * int(prb) + 96
    for i, b in enumerate(BUCKETS):
        if b >= need:
            return i
    return len(BUCKETS) - 1


# PRB 0..51 -> bucket index, so the per-file work is one clip + one gather
PRB_TO_BUCKET = np.array([bucket_index(n) for n in range(0, 52)], dtype=np.int64)
# SNR band index per edge pair
SNR_LO = np.array([-np.inf if lo is None else lo for lo, _ in SNR_EDGES], dtype=np.float64)
SNR_HI = np.array([hi for _, hi in SNR_EDGES], dtype=np.float64)


def snr_index(snr_db):
    """Band index: first band whose [lo, hi) holds the value; >=30 for anything past the last.

    Non-finite values are NOT banded here: searchsorted would send NaN past the last edge and it
    would land in ">=30", which is exactly how the v3/v4 NaN incident hid a bad sample behind a
    "high SNR" label (memo section 9). The caller filters them out and reports the count.
    """
    idx = np.searchsorted(SNR_LO, snr_db, side="right") - 1
    return np.clip(idx, 0, len(SNR_LABELS) - 1)


def census_file(path):
    """Return (self_counts, harq_counts, rows, note) for one npz, without touching X/H.

    With EASY_HARD the returned counts are [easy, hard] pairs interleaved as
    [easy_count, hard_count] per bin, so the caller can split the popu lation further.
    """
    name = os.path.basename(path)
    if name.endswith("_self.npz"):
        col = 0
    elif name.endswith("_harq.npz"):
        col = 1
    else:
        col = -1
    try:
        z = np.load(path, mmap_mode="r")
        prb = np.asarray(z["alloc_nof_prb"]).astype(np.int64)
        qm = np.asarray(z["qm"]).astype(np.int64)
        snr = np.asarray(z["snr_nominal"]).astype(np.float64)
    except Exception as error:  # noqa: BLE001 - a broken file must not stop the census
        return None, None, -1, f"{name}: {str(error)[:80]}"
    mod = np.zeros(qm.shape, dtype=np.int64)
    for value, index in QM_TO_MOD.items():
        mod[qm == value] = index
    finite = np.isfinite(snr)
    flat = (mod[finite] * len(BUCKETS) + PRB_TO_BUCKET[np.clip(prb[finite], 0, 51)]) * len(SNR_LABELS) + snr_index(snr[finite])
    counts = np.bincount(flat, minlength=NOF_BINS)
    if EASY_HARD:
        it = np.asarray(z["iterations"]).astype(np.int64)
        itmax = np.asarray(z["iterations_max"]).astype(np.int64)
        hard = (it >= HARD_LO) & (it <= HARD_HI) & (it <= itmax)
        hard_counts = np.bincount(flat[hard[finite]], minlength=NOF_BINS)
        easy_counts = counts - hard_counts
        counts = np.stack([easy_counts, hard_counts], axis=1).reshape(-1)
    invalid = int((~finite).sum())
    note = f"{name}: {invalid} non-finite SNR row(s) excluded" if invalid else None
    if col == 0:
        return counts, np.zeros_like(counts), len(prb), note
    if col == 1:
        return np.zeros_like(counts), counts, len(prb), note
    return None, None, len(prb), f"{name}: neither _self nor _harq"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--dir", action="append", default=[], help="mother set directory (repeatable)")
    parser.add_argument("--dataset", action="append", default=[],
                        help="BUILT dataset directory (qm/alloc_nof_prb/snr_nominal/is_harq npy); "
                             "censuses what the extractor actually selected")
    parser.add_argument("--json", default="")
    parser.add_argument("--jobs", type=int, default=8)
    parser.add_argument("--easy-hard", action="store_true",
                        help="also split every bin into iterations 1-6 (easy) and 7-20 (hard)")
    args = parser.parse_args()
    global EASY_HARD
    EASY_HARD = args.easy_hard

    files = []
    per_corpus = {}

    if args.dataset:
        # THE BUILT DATASET: the same 352 bins, but over the extracted rows. Reading the npy
        # arrays is enough -- no zip decompression, so this is seconds even for v7's 720k rows.
        width = 2 if EASY_HARD else 1
        self_counts = np.zeros(NOF_BINS * width, dtype=np.int64)
        harq_counts = np.zeros(NOF_BINS * width, dtype=np.int64)
        rows = 0
        for directory in args.dataset:
            d = os.path.expanduser(directory)
            q = np.load(d + "/qm.npy")
            prb = np.asarray(np.load(d + "/alloc_nof_prb.npy")).astype(np.int64)
            snr = np.asarray(np.load(d + "/snr_nominal.npy"), dtype=np.float64)
            is_harq = np.asarray(np.load(d + "/is_harq.npy")).astype(bool)
            mod = np.zeros(q.shape, dtype=np.int64)
            for value, index in QM_TO_MOD.items():
                mod[q == value] = index
            flat = (mod * len(BUCKETS) + PRB_TO_BUCKET[np.clip(prb, 0, 51)]) * len(SNR_LABELS) + snr_index(snr)
            counts = np.bincount(flat, minlength=NOF_BINS)
            if EASY_HARD:
                it = np.asarray(np.load(d + "/iterations.npy")).astype(np.int64)
                hard = (it >= HARD_LO) & (it <= HARD_HI)
                hard_counts = np.bincount(flat[hard], minlength=NOF_BINS)
                easy_counts = counts - hard_counts
                sel = np.stack([easy_counts, hard_counts], axis=1).reshape(-1)
                harq_sel = np.stack([np.bincount(flat[is_harq & ~hard], minlength=NOF_BINS),
                                     np.bincount(flat[is_harq & hard], minlength=NOF_BINS)], axis=1).reshape(-1)
                self_counts += sel - harq_sel
                harq_counts += harq_sel
                rows += len(q)
                per_corpus[os.path.basename(os.path.normpath(d))] = len(q)
            else:
                self_counts += np.bincount(flat[~is_harq], minlength=NOF_BINS)
                harq_counts += np.bincount(flat[is_harq], minlength=NOF_BINS)
                rows += len(q)
                per_corpus[os.path.basename(os.path.normpath(d))] = len(q)
            print(f"# dataset {d}: rows {len(q)}", flush=True)
            del q, prb, snr, is_harq, mod, flat, counts
	    # fall through to the shared table printer
        table = {}
        for mi, modname in enumerate(MODS):
            for bi, bucket in enumerate(BUCKETS):
                for si, label in enumerate(SNR_LABELS):
                    flat_i = (mi * len(BUCKETS) + bi) * len(SNR_LABELS) + si
                    if EASY_HARD:
                        table[f"{modname}|{bucket}|{label}"] = [int(self_counts[flat_i * 2]),
                                                                int(self_counts[flat_i * 2 + 1]),
                                                                int(harq_counts[flat_i * 2]),
                                                                int(harq_counts[flat_i * 2 + 1])]
                    else:
                        table[f"{modname}|{bucket}|{label}"] = [int(self_counts[flat_i]), int(harq_counts[flat_i])]
        print(f"rows {rows:,}  self {int(self_counts.sum()):,}  harq {int(harq_counts.sum()):,}", flush=True)
        print("\n| 调制 | 桶(PRB) | " + " | ".join(SNR_LABELS) + " |")
        print("|---|---|" + "|".join(["---"] * len(SNR_LABELS)) + "|")
        for modname in MODS:
            for bucket, prb_range in zip(BUCKETS, PRB_RANGES):
                cells = []
                for label in SNR_LABELS:
                    cell = table[f"{modname}|{bucket}|{label}"]
                    if len(cell) == 4:
                        cells.append(f"{cell[0] + cell[1]:,}/{cell[2] + cell[3]:,}")
                    else:
                        cells.append(f"{cell[0]:,}/{cell[1]:,}")
                print(f"| {modname} | {bucket} ({prb_range}) | " + " | ".join(cells) + " |")
        if args.json:
            json.dump({"buckets": BUCKETS, "prb_ranges": PRB_RANGES, "mods": MODS,
                       "snr_labels": SNR_LABELS, "corpora": per_corpus, "rows": rows,
                       "bins": table}, open(os.path.expanduser(args.json), "w"), indent=1)
            print(f"\nwrote {args.json}", flush=True)
        return

    for directory in args.dir:
        found = sorted(glob.glob(os.path.join(directory, "*.npz")))
        per_corpus[os.path.basename(os.path.normpath(directory))] = len(found)
        files.extend(found)
        print(f"# {directory}: {len(found)} npz", flush=True)

    width = 2 if EASY_HARD else 1
    self_counts = np.zeros(NOF_BINS * width, dtype=np.int64)
    harq_counts = np.zeros(NOF_BINS * width, dtype=np.int64)
    rows = 0
    bad = []
    with Pool(args.jobs) as pool:
        for done, (a, b, n, err) in enumerate(pool.imap_unordered(census_file, files, chunksize=8), 1):
            if err:
                bad.append(err)
            if a is not None:
                self_counts += a
            if b is not None:
                harq_counts += b
            if n > 0:
                rows += n
            if done % 500 == 0:
                print(f"  {done}/{len(files)}", flush=True)

    print(f"rows {rows}  self {int(self_counts.sum())}  harq {int(harq_counts.sum())}  bad {len(bad)}", flush=True)
    for line in bad[:10]:
        print(f"  BAD {line}", flush=True)

    table = {}
    for mi, mod in enumerate(MODS):
        for bi, bucket in enumerate(BUCKETS):
            for si, label in enumerate(SNR_LABELS):
                flat = (mi * len(BUCKETS) + bi) * len(SNR_LABELS) + si
                if EASY_HARD:
                    table[f"{mod}|{bucket}|{label}"] = [int(self_counts[flat * 2]), int(self_counts[flat * 2 + 1]),
                                                        int(harq_counts[flat * 2]), int(harq_counts[flat * 2 + 1])]
                else:
                    table[f"{mod}|{bucket}|{label}"] = [int(self_counts[flat]), int(harq_counts[flat])]

    # markdown: one row per modulation x bucket, one column per SNR band, cell = self/harq
    print("\n| 调制 | 桶(PRB) | " + " | ".join(SNR_LABELS) + " |")
    print("|---|---|" + "|".join(["---"] * len(SNR_LABELS)) + "|")
    for mod in MODS:
        for bucket, prb_range in zip(BUCKETS, PRB_RANGES):
            cells = []
            for label in SNR_LABELS:
                cell = table[f"{mod}|{bucket}|{label}"]
                if len(cell) == 4:            # easy/hard mode: print self/harq totals
                    cells.append(f"{cell[0] + cell[1]:,}/{cell[2] + cell[3]:,}")
                else:
                    cells.append(f"{cell[0]:,}/{cell[1]:,}")
            print(f"| {mod} | {bucket} ({prb_range}) | " + " | ".join(cells) + " |")

    if args.json:
        json.dump({"buckets": BUCKETS, "prb_ranges": PRB_RANGES, "mods": MODS,
                   "snr_labels": SNR_LABELS, "corpora": per_corpus, "rows": rows,
                   "bins": table}, open(os.path.expanduser(args.json), "w"), indent=1)
        print(f"\nwrote {args.json}", flush=True)


if __name__ == "__main__":
    main()
