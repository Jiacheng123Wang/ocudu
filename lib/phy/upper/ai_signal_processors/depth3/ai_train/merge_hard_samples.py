#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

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
        # ONE OUTPUT PER (population, gate verdict). A hard sample rejected by the observation-level gate sits near the
        # cliff, where at negative SNR the gate cannot tell a noisy capture from a mismatched one; the caller asked to
        # keep those separately rather than drop them or mix them in.
        for gate_value, suffix in ((1, ""), (0, "_lowSnr")):
            picked = [(base, d) for base, d in items
                      if int((d.get("gate_ok") if "gate_ok" in d else np.ones(len(d["unit"]), dtype=np.uint8))[0]) == gate_value
                      or any(int(g) == gate_value for g in (d.get("gate_ok") if "gate_ok" in d else [1]))]
            # per-row selection is done below; the part list here is only a filter of files that contain the verdict
            if not picked:
                continue
            out = {}
            rows_idx = {}
            for k in keys:
                if k == "gate_ok":
                    continue
                pieces = []
                for base, d in picked:
                    g = d["gate_ok"] if "gate_ok" in d else np.ones(len(d["unit"]), dtype=np.uint8)
                    sel = g == gate_value
                    if not sel.any():
                        continue
                    rows_idx[base] = sel
                    pieces.append(d[k][sel])
                if not pieces:
                    continue
                if pieces[0].ndim == 1:
                    out[k] = np.concatenate(pieces, axis=0)
                    continue
                # THE ARRAYS ARE PER-FILE PADDED (X/H/bits to that file's widest sample), so parts can differ in their
                # trailing dimensions. Pad every part to the widest and concatenate; the padding is zeros that no row's
                # own nof_* field references.
                target = list(pieces[0].shape)
                for a in pieces[1:]:
                    for i in range(1, a.ndim):
                        target[i] = max(target[i], a.shape[i])
                padded = []
                for a in pieces:
                    pad = [(0, 0)] + [(0, target[i] - a.shape[i]) for i in range(1, a.ndim)]
                    padded.append(np.pad(a, pad, mode="constant"))
                out[k] = np.concatenate(padded, axis=0)
            units = []
            manifest_src = []
            for base, d in picked:
                g = d["gate_ok"] if "gate_ok" in d else np.ones(len(d["unit"]), dtype=np.uint8)
                sel = g == gate_value
                for i in np.where(sel)[0]:
                    units.append(str(d["unit"][i]))
                    manifest_src.append((base, d, i))
            if not units:
                continue
            out["unit"] = np.array(units, dtype=object)
            out["gate_ok"] = np.full(len(units), gate_value, dtype=np.uint8)
            path = os.path.join(args.out, f"hard_samples_{pop}{suffix}.npz")
            np.savez(path, **out)
            print(f"wrote {path}: {len(units)} row(s)")
            for base, d, i in manifest_src:
                leg = base.rsplit("_", 2)[0]
                manifest_rows.append({
                    "leg": leg,
                    "population": pop,
                    "gate_ok": gate_value,
                    "unit": str(d["unit"][i]).split("@")[0],
                    "modulation": {2: "QPSK", 4: "16QAM", 6: "64QAM", 8: "256QAM"}.get(int(d["qm"][i]), "?"),
                    "iterations": int(d["iterations"][i]),
                    "iterations_max": int(d["iterations_max"][i]),
                    "nof_tb_bits": int(d["nof_tb_bits"][i]),
                    "snr_db": round(float(d["snr_nominal"][i]), 2),
                })
    manifest = args.manifest or os.path.join(args.out, "_manifest.csv")
    cols = ["leg", "population", "gate_ok", "unit", "modulation", "iterations", "iterations_max", "nof_tb_bits", "snr_db"]
    with open(manifest, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=cols)
        w.writeheader()
        w.writerows(manifest_rows)
    print(f"wrote {manifest}: {len(manifest_rows)} row(s)")


if __name__ == "__main__":
    main()
