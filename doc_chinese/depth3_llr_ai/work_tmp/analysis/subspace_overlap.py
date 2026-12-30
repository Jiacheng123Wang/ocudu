#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

"""Compare two depth3 checkpoints at the SUBSPACE level, not the tensor level.

WHY. `compare_weights.py` shows that two seeds of one recipe can have orthogonal weights (cosine 0.05) while
delivering the same bits.  The missing piece is the gauge: Keras stores a conv kernel as
(kh, kw, in, out), so a layer's `out` filters are vectors in R^(kh*kw*in).  If two models' filters span the
same subspace but in a different basis, every element can differ (orthogonal tensors) while the layer
computes the same features up to an invertible linear map -- and the next 1x1 layer absorbs that map.

USAGE
    python subspace_overlap.py A.keras B.keras

Prints, per kernel shape: the subspace overlap ||Ua^T Ub||_F^2 / r (1.0 = same subspace, ~r/dim = random),
the unaligned filter cosine, and the cosine after the best output permutation + kernel rotation/reflection
(if a mere permutation explained it, the last number would be near 1).
"""
import sys
from collections import defaultdict

import numpy as np
from scipy.optimize import linear_sum_assignment

sys.path.insert(0, "/Users/jiachengwang/dev/ocudu/lib/phy/upper/ai_signal_processors/depth3/ai_train")
import train_depth3  # noqa: F401  (registers the custom layers)
import keras


def load(path):
    return keras.models.load_model(path, compile=False)


def filters(kernel):
    """(kh, kw, in, out) -> (out, kh*kw*in), one row per output channel."""
    return np.transpose(kernel, (3, 0, 1, 2)).reshape(kernel.shape[3], -1)


def unit_rows(matrix):
    return matrix / (np.linalg.norm(matrix, axis=1, keepdims=True) + 1e-12)


def dihedral(kernel):
    """The eight kernel orientations: rotations and reflections on the (kh, kw) axes."""
    for turns in range(4):
        rotated = np.rot90(kernel, turns, axes=(0, 1))
        yield rotated
        yield np.flip(rotated, axis=1)


def overlap(x, y):
    ux, sx, _ = np.linalg.svd(x, full_matrices=False)
    uy, sy, _ = np.linalg.svd(y, full_matrices=False)
    rx = int((sx > sx[0] * 1e-6).sum())
    ry = int((sy > sy[0] * 1e-6).sum())
    r = min(rx, ry)
    if r == 0:
        return 0.0
    cross = ux[:, :r].T @ uy[:, :r]
    return float(np.sum(cross * cross) / r)


def main(path_a, path_b):
    a, b = load(path_a), load(path_b)
    shapes = defaultdict(list)
    for x, y in zip(a.get_weights(), b.get_weights()):
        if x.ndim != 4:
            continue
        key = f"{x.shape[0]}x{x.shape[1]} (out {x.shape[3]}, in {x.shape[2]})"
        fx, fy = filters(x), filters(y)
        shapes[key].append((overlap(fx, fy), fx.shape[1], min(x.shape[3], fx.shape[1]), x, y))

    for key, entries in shapes.items():
        overlaps = np.array([e[0] for e in entries])
        dim, rank = entries[0][1], entries[0][2]
        unaligned, aligned = [], []
        for _, _, _, x, y in entries:
            fx, fy = unit_rows(filters(x)), unit_rows(filters(y))
            unaligned.append(float(np.mean(np.abs(np.diag(fx @ fy.T)))))
            best = -1.0
            for oriented in dihedral(y):
                cross = fx @ unit_rows(filters(oriented)).T
                rows, cols = linear_sum_assignment(-np.abs(cross))
                best = max(best, float(np.abs(cross[rows, cols]).mean()))
            aligned.append(best)
        print(f"{key:22s} n={len(entries):3d}  subspace overlap {overlaps.mean():.4f} "
              f"(min {overlaps.min():.4f}, random ~{rank / dim:.4f})")
        print(f"{'':22s}      filter cos: unaligned {np.mean(unaligned):.4f}  "
              f"after perm+rot {np.mean(aligned):.4f}")


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
