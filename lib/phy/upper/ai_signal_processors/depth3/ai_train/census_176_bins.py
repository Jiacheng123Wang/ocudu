#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""Census a mother set into the extraction memo's 176 bins: modulation x width x SNR band x population.

WHY IT LIVES HERE. It started as a throwaway in /tmp while the s2_mcs numbers were being put into
`s2w2v1_dataset_extraction_memo.md` section 9.3, and /tmp is wiped on reboot. The memo is the artefact
the collection and draw decisions are read from, so the tool behind its table has to be in the tree.

THE BANDS ARE THE MEMO'S, NOT census_bins.py's. census_bins.py (and census_mother_set.py, which
imports its edges) uses 4 widths x 7 SNR bands = 28 bins, coarse enough for collection coverage. The
memo's tables use 4 widths x **11** SNR bands = 176 bins, because the extraction strategy needs the
24-26 DB reward band separated from 20-22 and 26-30. The two schemes must not be mixed: a table
counted with the wrong one looks right and is not comparable with the memo.

USAGE
  census_176_bins.py [--dir DIR] [--json OUT] [--pattern GLOB]
  --dir      mother-set directory holding the *_<MOD>_<self|harq>.npz files
             (default /mnt/corpus/datasets_full_s2_mcs)
  --json     write the per-bin, per-modulation and per-batch counts as JSON
  --pattern  which npz to include (default s2_mcs*.npz; use "*.npz" for a whole directory)

The per-batch split comes from the leg name (`s2_mcs<NN>_...`); self/harq from the file-name suffix,
because the npz `source` field is 0 for every sample.
"""
import argparse
import collections
import glob
import json
import os
import re
import sys

import numpy as np

# THE MEMO'S ELEVEN BANDS. Keep them in this order: the JSON and the table both index by position, and
# the memo's section 9 tables list them in the same order.
SNR_EDGES = [(None, 0.0), (0.0, 6.0), (6.0, 10.0), (10.0, 14.0), (14.0, 18.0), (18.0, 20.0),
             (20.0, 22.0), (22.0, 24.0), (24.0, 26.0), (26.0, 30.0), (30.0, None)]
SNR_LABELS = ["<0", "0-6", "6-10", "10-14", "14-18", "18-20",
              "20-22", "22-24", "24-26", "26-30", ">=30"]
WIDTH_EDGES = [3, 8, 24]          # <=3 / 4-8 / 9-24 / >24
WIDTH_LABELS = ["<=3", "4-8", "9-24", ">24"]
MODS = ("QPSK", "16QAM", "64QAM", "256QAM")


def width_band(prb):
    for label, edge in zip(WIDTH_LABELS, WIDTH_EDGES):
        if prb <= edge:
            return label
    return WIDTH_LABELS[-1]


def snr_band(snr_db):
    for label, (lo, hi) in zip(SNR_LABELS, SNR_EDGES):
        if (lo is None or snr_db >= lo) and (hi is None or snr_db < hi):
            return label
    return SNR_LABELS[-1]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dir", default="/mnt/corpus/datasets_full_s2_mcs")
    ap.add_argument("--json", default="")
    ap.add_argument("--pattern", default="s2_mcs*.npz")
    args = ap.parse_args()

    files = sorted(glob.glob(os.path.join(args.dir, args.pattern)))
    if not files:
        raise SystemExit(f"no .npz matching {args.pattern} in {args.dir}")

    bins = collections.Counter()          # (mod, width, snr, pop) -> n
    per_mod = collections.defaultdict(lambda: {"self": 0, "harq": 0})
    per_group = collections.defaultdict(lambda: {"self": 0, "harq": 0, "legs": set()})
    skipped = 0
    for i, path in enumerate(files, 1):
        name = os.path.basename(path)[:-4]
        m = re.match(r"(.+?)_(QPSK|16QAM|64QAM|256QAM)_(self|harq)$", name)
        if not m:
            skipped += 1
            continue
        leg, mod, pop = m.groups()
        g = re.match(r"s2_mcs(\d+)_", leg)
        grp = g.group(1) if g else "other"
        try:
            with np.load(path, allow_pickle=False) as z:
                snr = np.asarray(z["snr_nominal"], dtype=np.float64)
                nof = np.asarray(z["alloc_nof_prb"], dtype=np.int64)
        except Exception as exc:                       # noqa: BLE001 - a broken file must not stop the census
            print(f"SKIP {name}: {exc}", file=sys.stderr)
            skipped += 1
            continue
        for s, n in zip(snr, nof):
            if not np.isfinite(s):
                continue
            bins[(mod, width_band(int(n)), snr_band(float(s)), pop)] += 1
        k = int(len(snr))
        per_mod[mod][pop] += k
        per_group[grp]["self" if pop == "self" else "harq"] += k
        per_group[grp]["legs"].add(leg)
        if i % 200 == 0:
            print(f"  {i}/{len(files)} files", file=sys.stderr)

    tot_s = sum(v["self"] for v in per_mod.values())
    tot_h = sum(v["harq"] for v in per_mod.values())
    print(f"files {len(files)}  skipped {skipped}  legs {sum(len(v['legs']) for v in per_group.values())}")
    print(f"samples {tot_s + tot_h:,}  (self {tot_s:,} / harq {tot_h:,})")

    print("\nmodulation: " + "  ".join(
        f"{m} {per_mod[m]['self'] + per_mod[m]['harq']:,}" for m in MODS))
    print("\nbin table (self/harq)")
    print(f"{'mod':6s} {'width':5s} " + " ".join(f"{s:>15s}" for s in SNR_LABELS))
    for mod in MODS:
        for width in WIDTH_LABELS:
            cells = []
            for snr in SNR_LABELS:
                a = bins.get((mod, width, snr, "self"), 0)
                b = bins.get((mod, width, snr, "harq"), 0)
                cells.append(f"{a:>7,d}/{b:<7,d}")
            print(f"{mod:6s} {width:5s} " + " ".join(cells))

    if args.json:
        out = {"per_group": {g: {"self": v["self"], "harq": v["harq"], "legs": len(v["legs"])}
                             for g, v in sorted(per_group.items())},
               "per_mod": dict(per_mod),
               "snr_labels": SNR_LABELS, "width_labels": WIDTH_LABELS,
               "bins": [{"mod": k[0], "width": k[1], "snr": k[2], "pop": k[3], "n": v}
                        for k, v in sorted(bins.items())]}
        with open(args.json, "w") as fh:
            json.dump(out, fh)
        print(f"\nwrote {args.json}")


if __name__ == "__main__":
    main()
