#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""S2-1b: the Keras grouped-layered layer must equal the NumPy reference.

Run on a machine with TensorFlow (the design's training machines); this file
skips with a clear message when TF is absent, so the NumPy tests still run on
a bare checkout.
"""
from __future__ import annotations

import sys
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve()
REPO = HERE.parents[6]
sys.path.insert(0, str(HERE.parents[1] / "ai_train"))

import depth4_ldpc as D  # noqa: E402

try:
    import tensorflow as tf  # noqa: E402
except Exception as exc:  # pragma: no cover - environment guard
    print(f"SKIP: TensorFlow is not available ({exc})")
    sys.exit(0)

import depth4_decode as TF  # noqa: E402

NPZ = REPO / "doc_chinese/depth4_lpdc_ai/work_tmp/m1/bg1_matrices.npz"


def main():
    z = 96
    set_index = int(np.load(NPZ)["lsindex"][z])
    graph = D.load_base_graph_npz(NPZ, set_index)
    rng = np.random.default_rng(20261209)
    soft = rng.normal(size=(graph.n_cols, z)).astype(np.float32)

    cases = 0
    for groups in (1, 4, 8, 46):
        for rounds in (1, 2):
            model = TF.Depth4Decode(graph, groups, rounds, z, alpha=0.8, beta=0.0)
            out = model(tf.constant(soft))
            tf_soft = np.asarray(out["soft"])
            tf_bits = np.asarray(out["bits"])
            np_state = D.grouped_layered(soft, graph, nof_groups=groups, rounds=rounds, alpha=0.8, beta=0.0)
            np.testing.assert_allclose(tf_soft, np_state.soft, atol=2e-5, rtol=1e-5)
            np.testing.assert_array_equal(tf_bits, D.hard_bits(np_state.soft).astype(np.float32))
            cases += 1
    print(f"TF grouped-layered: {cases} (G,D) cases match the NumPy reference")


if __name__ == "__main__":
    main()
