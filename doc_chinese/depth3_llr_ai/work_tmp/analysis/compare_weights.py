#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

"""Compare two depth3 checkpoints tensor by tensor.

WHY. Two runs of the same recipe with different seeds can deliver almost the same number of bits while
landing in different basins: convolution filters are permutation-symmetric, so raw weight distance is not
a measure of functional difference. This tool reports the distance anyway -- overall, by tensor rank and
for the worst tensors -- so "same recipe, different seed" can be stated with numbers instead of a guess.

USAGE
    python compare_weights.py A.keras B.keras

Prints the overall relative L2 (||A-B||/||A||) and cosine, the same grouped by tensor rank, and the ten
tensors with the largest relative difference. Importing train_depth3 is required for the custom layers.
"""
import math
import sys

import numpy as np

sys.path.insert(0, "/Users/jiachengwang/dev/ocudu/lib/phy/upper/ai_signal_processors/depth3/ai_train")
import train_depth3  # noqa: F401  (registers the custom layers)
import keras


def main(path_a, path_b):
    a = keras.models.load_model(path_a, compile=False)
    b = keras.models.load_model(path_b, compile=False)

    names_a = [layer.name for layer in a.layers]
    names_b = [layer.name for layer in b.layers]
    assert names_a == names_b, "the two files are not the same architecture"

    wa, wb = a.get_weights(), b.get_weights()
    assert len(wa) == len(wb)
    assert all(x.shape == y.shape for x, y in zip(wa, wb)), "weight shapes differ"

    groups = {}
    rows = []
    num = den = dot = na = nb = 0.0
    for index, (x, y) in enumerate(zip(wa, wb)):
        xf = x.astype(np.float64).ravel()
        yf = y.astype(np.float64).ravel()
        diff = float((xf - yf) @ (xf - yf))
        num += diff
        den += float(xf @ xf)
        dot += float(xf @ yf)
        na += float(xf @ xf)
        nb += float(yf @ yf)
        key = {1: "1D (bias/scale)", 2: "2D (dense/SE)", 3: "3D (1x1 conv)", 4: "4D (3x3 conv)"}.get(
            x.ndim, f"{x.ndim}D")
        group = groups.setdefault(key, [0.0, 0.0, 0.0, 0.0, 0])
        group[0] += diff
        group[1] += float(xf @ xf)
        group[2] += float(xf @ yf)
        group[3] += float(yf @ yf)
        group[4] += 1
        nx = math.sqrt(float(xf @ xf))
        ny = math.sqrt(float(yf @ yf))
        cosine = dot / (nx * ny) if min(nx, ny) > 1e-9 else float("nan")
        rows.append((math.sqrt(diff) / (nx + 1e-12), cosine, index, x.shape))

    print(f"tensors {len(wa)}  layers {len(names_a)}  architecture identical")
    print(f"overall rel_l2 {math.sqrt(num / den):.4f}  cosine {dot / math.sqrt(na * nb):.4f}")
    for key, group in groups.items():
        norm = math.sqrt(max(group[1] * group[3], 1e-12))
        cosine = group[2] / norm if norm > 1e-9 else float("nan")
        print(f"  {key:<18} n={group[4]:3d}  rel_l2 {math.sqrt(group[0] / max(group[1], 1e-12)):.3f}"
              f"  cosine {cosine:.3f}")
    print("largest ten relative differences:")
    for rel, cos, index, shape in sorted(rows, reverse=True)[:10]:
        # A tensor that is (near) zero has no meaningful direction; its cosine is noise, not a similarity.
        shown = f"{cos:+.3f}" if cos == cos and abs(cos) <= 1.0001 else "n/a (near-zero tensor)"
        print(f"  #{index:3d} {str(shape):<20} rel_l2 {rel:.3f}  cosine {shown}")


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
