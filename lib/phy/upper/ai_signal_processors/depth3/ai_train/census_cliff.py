#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""Count the cliff band (256QAM x 4-5 PRB x 24-26 dB) and its hard share (iterations 7-20) in a mother set.

WHY IT LIVES HERE. Same reason as census_176_bins.py: it was a /tmp throwaway used to fill the memo's
section 2 row for the s2_mcs mother set, and /tmp does not survive a reboot.

THE BAND IS EXACT, NOT A WIDTH BIN. The memo defines the cliff as **PRB 4-5**, which sits inside the
"4-8" width bin and cannot be recovered from it (the 176-bin table therefore overstates the cliff).
That is why this tool reads `alloc_nof_prb` per sample instead of reusing a census.

USAGE
  census_cliff.py [--dir DIR] [--json OUT] [--pattern GLOB]
"""
import argparse
import collections
import glob
import json
import os
import re

import numpy as np


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dir", default="/mnt/corpus/datasets_full_s2_mcs")
    ap.add_argument("--json", default="")
    ap.add_argument("--pattern", default="s2_mcs*.npz")
    args = ap.parse_args()

    files = sorted(glob.glob(os.path.join(args.dir, args.pattern)))
    if not files:
        raise SystemExit(f"no .npz matching {args.pattern} in {args.dir}")

    per_group = collections.defaultdict(lambda: {"cliff": 0, "cliff_hard": 0, "legs": set()})
    total = {"cliff": 0, "cliff_hard": 0}
    for i, path in enumerate(files, 1):
        name = os.path.basename(path)[:-4]
        m = re.match(r"(.+?)_(QPSK|16QAM|64QAM|256QAM)_(self|harq)$", name)
        if not m:
            continue
        leg, mod, _pop = m.groups()
        if mod != "256QAM":
            continue
        g = re.match(r"s2_mcs(\d+)_", leg)
        grp = g.group(1) if g else "other"
        try:
            with np.load(path, allow_pickle=False) as z:
                snr = np.asarray(z["snr_nominal"], dtype=np.float64)
                nof = np.asarray(z["alloc_nof_prb"], dtype=np.int64)
                it = np.asarray(z["iterations"], dtype=np.int64)
        except Exception:                    # noqa: BLE001 - a broken file must not stop the count
            continue
        cliff = np.isin(nof, (4, 5)) & (snr >= 24) & (snr < 26)
        hard = cliff & (it >= 7) & (it <= 20)
        per_group[grp]["cliff"] += int(cliff.sum())
        per_group[grp]["cliff_hard"] += int(hard.sum())
        per_group[grp]["legs"].add(leg)
        total["cliff"] += int(cliff.sum())
        total["cliff_hard"] += int(hard.sum())
        if i % 400 == 0:
            print(f"  {i}/{len(files)} files", flush=True)

    print("source files:", len(files))
    print("per batch (cliff / hard):")
    for g, v in sorted(per_group.items()):
        print(f"  mcs{g}: {v['cliff']:,} / {v['cliff_hard']:,}  ({len(v['legs'])} legs)")
    print(f"total: {total['cliff']:,} / {total['cliff_hard']:,}")

    if args.json:
        with open(args.json, "w") as fh:
            json.dump({"total": total, "per_group": {g: {k: (len(v["legs"]) if k == "legs" else v[k])
                                                       for k in ("cliff", "cliff_hard", "legs")}
                                                    for g, v in sorted(per_group.items())}}, fh)
        print(f"wrote {args.json}")


if __name__ == "__main__":
    main()
