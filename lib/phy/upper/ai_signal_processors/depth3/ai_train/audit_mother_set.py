#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""Screen a BUILT mother set for the bad-sample signatures, without needing the dumps.

WHY. A mother set is the root of every training set, so a wrong sample is not a local defect. The two ways a sample can be
wrong are visible in different places: a label borrowed from the wrong transport block shows up as a size that cannot be
right (tb_bits vs the capture's tbs) or as a block the dump never wrote, and a wrong codeword shows up only against the
live dump. This tool covers everything the arrays alone can say, at roughly a minute per million rows; the per-leg
cross-check against the dump archives (audit_dataset_vs_dump.py) covers the rest.

CHECKS per file (the arrays the builder wrote):
  * unit present, non-empty, unique within the file -- the key the dump cross-check joins on;
  * nof_tb_bits > 0 and a multiple of 8;
  * the packed transport block is not all zeros (the zero codeword passes CRC-24A and is not a payload);
  * snr_nominal / pilot_ls_ratio / sigma2_over_r2 finite, and the two quality fields inside a loose window (the strict gate
    is the build's, this only catches values no gate could have passed);
  * source=0 rows carry iterations >= 1 (a CRC-OK row cannot have taken zero);
  * nof_bits > nof_tb_bits (a coded block carries more bits than the payload).

Usage:
  audit_mother_set.py --dir <datasets dir> [--pattern '*.npz'] [--json out.json] [--quiet]
Exit code 0 only when every file passes.
"""
import argparse
import glob
import json
import os
import sys

import numpy as np


def audit_file(path):
    bad = []
    with np.load(path, allow_pickle=True) as z:
        # n from the unit list: reading z["X"] to get its shape loads the whole grid (GBs) under an npz
        units = [str(u) for u in z["unit"]]
        n = len(units)
        tb = np.asarray(z["nof_tb_bits"])
        coded = np.asarray(z["nof_bits"])
        src = np.asarray(z["source"])
        it = np.asarray(z["iterations"])
        itm = np.asarray(z["iterations_max"])
        snr = np.asarray(z["snr_nominal"], dtype=np.float64)
        plr = np.asarray(z["pilot_ls_ratio"], dtype=np.float64)
        sg2 = np.asarray(z["sigma2_over_r2"], dtype=np.float64)
        packed = np.asarray(z["tb_bits"])

        if len(set(units)) != len(units):
            bad.append(("units", "duplicate unit names in the file"))
        if any(not u for u in units):
            bad.append(("units", "empty unit name"))
        if (tb <= 0).any():
            bad.append(("nof_tb_bits", f"{(tb <= 0).sum()} row(s) with nof_tb_bits <= 0"))
        if (tb % 8 != 0).any():
            bad.append(("nof_tb_bits", f"{(tb % 8 != 0).sum()} row(s) not a multiple of 8"))
        # all-zero transport block: check the packed bytes each row actually uses
        used = (tb + 7) // 8
        zero = 0
        for i in range(n):
            row = packed[i, :used[i]]
            if row.size and not row.any():
                zero += 1
        if zero:
            bad.append(("tb_bits", f"{zero} all-zero transport block(s)"))
        for name, arr in (("snr_nominal", snr), ("pilot_ls_ratio", plr), ("sigma2_over_r2", sg2)):
            nf = int((~np.isfinite(arr)).sum())
            if nf:
                bad.append((name, f"{nf} non-finite value(s)"))
        win = int(((plr < 0.5) | (plr > 2.0)).sum())
        if win:
            bad.append(("pilot_ls_ratio", f"{win} value(s) outside 0.5..2.0"))
        win = int(((sg2 < 0.0) | (sg2 > 5.0)).sum())
        if win:
            bad.append(("sigma2_over_r2", f"{win} value(s) outside 0..5"))
        zero_it = int(((src == 0) & (it < 1)).sum())
        if zero_it:
            bad.append(("iterations", f"{zero_it} CRC-OK row(s) with iterations < 1"))
        if (coded <= tb).any():
            bad.append(("nof_bits", f"{(coded <= tb).sum()} row(s) with nof_bits <= nof_tb_bits"))
    return n, units, bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dir", required=True)
    ap.add_argument("--pattern", default="*.npz")
    ap.add_argument("--json", default="")
    ap.add_argument("--quiet", action="store_true")
    args = ap.parse_args()

    files = sorted(glob.glob(os.path.join(args.dir, args.pattern)))
    if not files:
        raise SystemExit(f"no .npz matching {args.pattern} in {args.dir}")
    report = {"files": [], "total_rows": 0, "bad_files": 0}
    total = 0
    for path in files:
        n, units, bad = audit_file(path)
        total += n
        name = os.path.basename(path)
        report["files"].append({"file": name, "rows": n, "problems": [{"check": c, "detail": d} for c, d in bad]})
        if bad:
            report["bad_files"] += 1
        if bad and not args.quiet:
            print(f"{name}: {n} rows")
            for c, d in bad:
                print(f"  {c}: {d}")
    report["total_rows"] = total
    print(f"audited {len(files)} file(s), {total:,} row(s); files with problems: {report['bad_files']}")
    if args.json:
        with open(args.json, "w") as fh:
            json.dump(report, fh)
        print(f"wrote {args.json}")
    return 1 if report["bad_files"] else 0


if __name__ == "__main__":
    sys.exit(main())
