#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""Validate a built s2w2 dataset against its plan, the mother set and the deployment set.

WHY. make_s2w2v7.py writes what the quota asks for, but "asked" is not "got": a bin can come up
short, a gate can reject more than expected, and the drawn sample can drift away from the
deployment distribution. This tool answers the four questions the memo (section 26.5) requires:

  1. does every one of the 352 bins reach what plan.csv asked for?
  2. is the EXACT PRB distribution close to the earlier sets (no hidden skew inside a bucket)?
  3. are the 1,956 ruler units with 256QAM and <=8 PRB represented?
  4. does the modulation x width x SNR distribution match the deployment set (w2v3c)?

It also reports the self/harq and easy/hard composition, duplicate (file,row) keys, and how many
drawn units are the same TB replayed under another channel (expected and wanted, not an error).

Usage:
  validate_dataset.py --dataset <dir> [--plan <plan.csv>] [--reference <selection.csv> ...]
                      [--ruler-corpus <dir>] [--report out.md]
"""
import argparse
import collections
import csv
import glob
import os
import sys

import numpy as np

BUCKETS = [108, 180, 252, 324, 396, 468, 540, 612]
MODS = ["QPSK", "16QAM", "64QAM", "256QAM"]
SNRS = [("<0", -1e9, 0), ("0-6", 0, 6), ("6-10", 6, 10), ("10-14", 10, 14), ("14-18", 14, 18),
        ("18-20", 18, 20), ("20-22", 20, 22), ("22-24", 22, 24), ("24-26", 24, 26),
        ("26-30", 26, 30), (">=30", 30, 1e12)]
WIDTHS = [("<=3", 1, 3), ("4-8", 4, 8), ("9-24", 9, 24), (">24", 25, 51)]
SNR_INDEX = {name: i for i, (name, _, _) in enumerate(SNRS)}
HARD = (7, 20)


def bucket_index(prb):
    need = 12 * int(prb) + 96
    for i, b in enumerate(BUCKETS):
        if b >= need:
            return i
    return len(BUCKETS) - 1


def sbin(snr):
    for name, lo, hi in SNRS:
        if lo <= snr < hi:
            return name
    return ">=30"


def wbin(prb):
    for name, lo, hi in WIDTHS:
        if lo <= prb <= hi:
            return name
    return ">24"


def load_arrays(dataset, names):
    """memmap the numeric arrays; load `units` whole (it is an object array, not mappable)."""
    out = {}
    for name in names:
        path = os.path.join(dataset, name + ".npy")
        if name == "units":
            out[name] = np.load(path, allow_pickle=True)
        else:
            out[name] = np.load(path, mmap_mode="r")
    return out


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--dataset", required=True)
    parser.add_argument("--plan", default="")
    parser.add_argument("--reference", action="append", default=[],
                        help="earlier dataset dir with selection.csv (repeatable)")
    parser.add_argument("--deploy", default="", help="deployment dataset dir with selection.csv")
    parser.add_argument("--ruler-corpus", default="",
                        help="ruler corpus dir; checks the 1,956 units with 256QAM and <=8 PRB")
    parser.add_argument("--ruler-units", default="",
                        help="file with one ruler unit name per line (precomputed 256QAM<=8 list)")
    parser.add_argument("--report", default="")
    args = parser.parse_args()

    lines = []
    ok = True

    def say(text=""):
        print(text, flush=True)
        lines.append(text)

    arrays = load_arrays(args.dataset, ["qm", "alloc_nof_prb", "snr_nominal", "iterations",
                                        "is_harq", "units"])
    qm = np.asarray(arrays["qm"])
    prb = np.asarray(arrays["alloc_nof_prb"]).astype(int)
    snr = np.asarray(arrays["snr_nominal"], dtype=float)
    it = np.asarray(arrays["iterations"]).astype(int)
    is_harq = np.asarray(arrays["is_harq"])
    units = np.asarray(arrays["units"]).astype(str)
    n = len(qm)
    say(f"# dataset {args.dataset}")
    say(f"- rows **{n:,}**  harq {int(is_harq.sum()):,} ({is_harq.mean() * 100:.1f}%)  "
        f"self {int((1 - is_harq).sum()):,}")
    hard = (it >= HARD[0]) & (it <= HARD[1])
    say(f"- hard (iterations {HARD[0]}-{HARD[1]}) {int(hard.sum()):,} ({hard.mean() * 100:.2f}%)")
    finite = np.isfinite(snr)
    say(f"- non-finite SNR rows **{int((~finite).sum())}**")
    if (~finite).any():
        ok = False

    # 1. the 352 bins against plan.csv
    bidx = np.array([bucket_index(p) for p in prb]) if n < 200000 else None
    if bidx is None:
        uniq = np.unique(prb)
        mapping = {int(p): bucket_index(p) for p in uniq}
        bidx = np.array([mapping[int(p)] for p in prb])
    midx = np.zeros(n, dtype=int)
    for i, value in enumerate((2, 4, 6, 8)):
        midx[qm == value] = i
    sidx = np.array([SNR_INDEX[sbin(s)] for s in snr]) if n < 200000 else None
    if sidx is None:
        uniq = np.unique(np.round(snr, 3))
        mapping = {float(s): SNR_INDEX[sbin(float(s))] for s in uniq}
        sidx = np.array([mapping[float(round(s, 3))] for s in snr])
    flat = (midx * len(BUCKETS) + bidx) * len(SNRS) + sidx
    drawn = np.bincount(flat, minlength=len(MODS) * len(BUCKETS) * len(SNRS))
    say("")
    say("## 1. 352-bin coverage")
    if args.plan and os.path.exists(args.plan):
        plan = {}
        for row in csv.DictReader(open(args.plan)):
            key = (row["mod"], int(row["bucket"]), row["snr_band"])
            plan[key] = (int(row["quota"]), int(row["drawn"]), int(row["short"]))
        missed = []
        worst = []
        for (mod, bucket, sb), (q, d, s) in plan.items():
            i = MODS.index(mod) * len(BUCKETS) * len(SNRS) + BUCKETS.index(bucket) * len(SNRS) + SNR_INDEX[sb]
            got = int(drawn[i])
            if got < q:
                missed.append((mod, bucket, sb, q, got))
            worst.append((abs(got - q), mod, bucket, sb, q, got))
        say(f"- plan bins {len(plan)}; bins below quota **{len(missed)}**; "
            f"sum quota {sum(v[0] for v in plan.values()):,} vs built {n:,}")
        worst.sort(reverse=True)
        for w in worst[:5]:
            say(f"  - {w[1]}|{w[2]}|{w[3]}: plan {w[4]:,} built {w[5]:,}")
    else:
        say("- no plan.csv given; only the distribution is reported")

    # 2. exact PRB distribution vs the references
    say("")
    say("## 2. exact PRB distribution")
    hist = np.bincount(prb, minlength=52)[1:52]
    say("- this set: " + " ".join(f"{i + 1}:{v}" for i, v in enumerate(hist) if v))
    for ref in args.reference:
        path = os.path.join(ref, "selection.csv")
        if not os.path.exists(path):
            continue
        other = np.zeros(52, dtype=int)
        for row in csv.DictReader(open(path)):
            other[int(row["prb"])] += 1
        a = hist / max(hist.sum(), 1)
        b = other[1:52] / max(other[1:52].sum(), 1)
        say(f"- vs {os.path.basename(ref)}: max |dPRB| = {np.abs(a - b).max() * 100:.2f} pp")

    # 3. the 1,956 ruler units
    say("")
    say("## 3. 1,956 units with 256QAM and <=8 PRB")
    def bare(name):
        return str(name).split("@")[0]

    if args.ruler_units:
        want = [l.strip() for l in open(args.ruler_units) if l.strip()]
        have = {bare(u) for u in units.tolist()}
        covered = sum(1 for u in want if u in have)
        say(f"- ruler units {len(want)}; covered **{covered}** "
            f"({covered / max(len(want), 1) * 100:.1f}%)")
    elif args.ruler_corpus:
        want = []
        for f in sorted(glob.glob(os.path.join(args.ruler_corpus, "*.txt"))):
            mod = prb0 = None
            for line in open(f):
                if line.startswith("modulation="):
                    mod = line.split("=", 1)[1].strip()
                elif line.startswith("alloc_nof_rb="):
                    prb0 = int(line.split("=", 1)[1])
            if mod == "256QAM" and prb0 is not None and prb0 <= 8:
                want.append(os.path.basename(f)[:-4])
        have = {bare(u) for u in units.tolist()}
        covered = sum(1 for u in want if u in have)
        say(f"- ruler units {len(want)}; covered **{covered}** "
            f"({covered / max(len(want), 1) * 100:.1f}%)")
    else:
        say("- no --ruler-corpus given")

    # 4. deployment distribution
    say("")
    say("## 4. modulation x width x SNR vs the deployment set")
    if args.deploy:
        dep = collections.Counter()
        qm_to_mod = {2: "QPSK", 4: "16QAM", 6: "64QAM", 8: "256QAM"}
        path = os.path.join(args.deploy, "selection.csv")
        if os.path.exists(path):
            for row in csv.DictReader(open(path)):
                mod = row.get("mod") or qm_to_mod.get(int(row["qm"]), "")
                dep[(mod, wbin(int(row["prb"])), row["snr_band"])] += 1
        else:                      # older sets have the arrays but no manifest
            arrays = load_arrays(args.deploy, ["qm", "alloc_nof_prb", "snr_nominal"])
            q2 = np.asarray(arrays["qm"]); p2 = np.asarray(arrays["alloc_nof_prb"]).astype(int)
            s2 = np.asarray(arrays["snr_nominal"], dtype=float)
            for i in range(len(q2)):
                dep[(qm_to_mod.get(int(q2[i]), ""), wbin(int(p2[i])), sbin(float(s2[i])))] += 1
        mine = collections.Counter()
        for i in range(n):
            mine[(MODS[midx[i]], wbin(int(prb[i])), SNRS[sidx[i]][0])] += 1
        keys = set(mine) | set(dep)
        a = np.array([mine.get(k, 0) for k in keys], dtype=float)
        b = np.array([dep.get(k, 0) for k in keys], dtype=float)
        a /= max(a.sum(), 1)
        b /= max(b.sum(), 1)
        say(f"- cells {len(keys)}; max |d| = {np.abs(a - b).max() * 100:.2f} pp; "
            f"L1 = {np.abs(a - b).sum() * 50:.1f} pp")
    else:
        say("- no --deploy given")

    # 5. integrity
    say("")
    say("## 5. integrity")
    sel = os.path.join(args.dataset, "selection.csv")
    if os.path.exists(sel):
        keys = set()
        dup = 0
        for row in csv.DictReader(open(sel)):
            k = (row["source"], row["file"], int(row["row"]))
            if k in keys:
                dup += 1
            keys.add(k)
        say(f"- selection rows {len(keys):,}; duplicate (source,file,row) **{dup}**")
        if dup:
            ok = False
        kinds = collections.Counter(r["kind"] for r in csv.DictReader(open(sel)))
        origins = collections.Counter(r["origin"] for r in csv.DictReader(open(sel)))
        say(f"- kind {dict(kinds)}; origin {dict(origins)}")
    repeats = len(units) - len(set(units.tolist()))
    say(f"- repeated unit names {repeats:,} (same TB replayed under another channel; expected)")

    say("")
    say("**RESULT: " + ("PASS" if ok else "FAIL") + "**")
    if args.report:
        open(os.path.expanduser(args.report), "w").write("\n".join(lines) + "\n")
        print(f"wrote {args.report}")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
