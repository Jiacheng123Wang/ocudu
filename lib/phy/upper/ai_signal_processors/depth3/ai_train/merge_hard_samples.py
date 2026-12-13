#!/usr/bin/env python3
"""Merge per-leg hard-sample npz into one file per population, plus a manifest that traces every row.

WHY ONE FILE PER POPULATION. A leg yields a handful of hard samples (often one), and a per-leg file per leg would be a
directory of one-row npz. The batch instead collects the per-leg builds as parts and this tool concatenates them, writing
hard_samples_self.npz and hard_samples_harq.npz plus _manifest.csv: one row per sample with the leg, unit, modulation,
iterations, iterations_max, transport-block size and SNR, which is what a later audit or a targeted re-check needs.

Usage:
  merge_hard_samples.py --parts <dir of <leg>_<MOD>_<pop>.npz> --out <dir> [--manifest <csv>]
"""
import argparse
import csv
import glob
import os

import numpy as np


def load_part(path):
    with np.load(path, allow_pickle=True) as z:
        return {k: np.asarray(z[k]) for k in z.files}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--parts", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--manifest", default="")
    args = ap.parse_args()

    parts = sorted(glob.glob(os.path.join(args.parts, "*.npz")))
    if not parts:
        raise SystemExit(f"no parts in {args.parts}")
    os.makedirs(args.out, exist_ok=True)

    by_pop = {"self": [], "harq": []}
    for path in parts:
        base = os.path.basename(path)[:-4]
        pop = "harq" if base.endswith("_harq") else "self"
        by_pop[pop].append((base, load_part(path)))

    manifest_rows = []
    for pop, items in by_pop.items():
        if not items:
            continue
        keys = [k for k in items[0][1] if not items[0][1][k].dtype.kind == "O"]
        out = {}
        for k in keys:
            arrs = [d[k] for _, d in items]
            if arrs[0].ndim == 1:
                out[k] = np.concatenate(arrs, axis=0)
                continue
            # THE ARRAYS ARE PER-FILE PADDED (X/H/bits to that file's widest sample), so parts can differ in their
            # trailing dimensions. Pad every part to the widest and concatenate; the padding is zeros that no row's
            # own nof_* field references.
            target = list(arrs[0].shape)
            for a in arrs[1:]:
                for i in range(1, a.ndim):
                    target[i] = max(target[i], a.shape[i])
            padded = []
            for a in arrs:
                pad = [(0, 0)] + [(0, target[i] - a.shape[i]) for i in range(1, a.ndim)]
                padded.append(np.pad(a, pad, mode="constant"))
            out[k] = np.concatenate(padded, axis=0)
        units = [str(u) for _, d in items for u in d["unit"]]
        out["unit"] = np.array(units, dtype=object)
        path = os.path.join(args.out, f"hard_samples_{pop}.npz")
        np.savez(path, **out)
        print(f"wrote {path}: {len(units)} row(s) from {len(items)} part(s)")
        for base, d in items:
            leg = base.rsplit("_", 2)[0]
            for i, u in enumerate([str(x) for x in d["unit"]]):
                manifest_rows.append({
                    "leg": leg,
                    "population": pop,
                    "unit": u.split("@")[0],
                    "modulation": {2: "QPSK", 4: "16QAM", 6: "64QAM", 8: "256QAM"}.get(int(d["qm"][i]), "?"),
                    "iterations": int(d["iterations"][i]),
                    "iterations_max": int(d["iterations_max"][i]),
                    "nof_tb_bits": int(d["nof_tb_bits"][i]),
                    "snr_db": round(float(d["snr_nominal"][i]), 2),
                })
    manifest = args.manifest or os.path.join(args.out, "_manifest.csv")
    cols = ["leg", "population", "unit", "modulation", "iterations", "iterations_max", "nof_tb_bits", "snr_db"]
    with open(manifest, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=cols)
        w.writeheader()
        w.writerows(manifest_rows)
    print(f"wrote {manifest}: {len(manifest_rows)} row(s)")


if __name__ == "__main__":
    main()
