#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""S3: the export-friendly graph, checked in TF and (small graph) in Core ML.

The export graph must first equal the NumPy reference exactly; only then is it
worth converting.  The Core ML check uses an **8-check subgraph**: the full
46-check graph converts structurally but does not yet match (design D29), so
the suite asserts the op-set conversion on the small graph and leaves the full
model to the S3 gate.
"""
from __future__ import annotations

import sys
import tempfile
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve()
REPO = HERE.parents[6]
sys.path.insert(0, str(HERE.parents[1] / "ai_train"))

import depth4_ldpc as D  # noqa: E402

try:
    import tensorflow as tf  # noqa: E402
    import coremltools as ct  # noqa: E402
except Exception as exc:  # pragma: no cover
    print(f"SKIP: TensorFlow/coremltools unavailable ({exc})")
    sys.exit(0)

import depth4_export as EX  # noqa: E402

NPZ = REPO / "doc_chinese/depth4_lpdc_ai/work_tmp/m1/bg1_matrices.npz"


def test_graph_matches_numpy(graph, soft):
    for groups in (1, 4, 8, 46):
        for rounds in (1, 2):
            model = EX.ExportDepth4Decode(graph, groups, rounds, soft.shape[-1], alpha=0.8, beta=0.0)
            out = model(tf.constant(soft[None, ...].astype(np.float32)))
            fnp = D.grouped_layered(soft, graph, nof_groups=groups, rounds=rounds, alpha=0.8, beta=0.0)
            np.testing.assert_allclose(np.asarray(out["soft"])[0], fnp.soft, atol=3e-5, rtol=1e-5)
            np.testing.assert_array_equal(
                np.asarray(out["bits"])[0], D.hard_bits(fnp.soft).astype(np.float32)
            )
    print("export graph: 8 (G,D) cases match NumPy")


def test_coreml_small(graph, soft):
    # 8 checks, one group: enough to exercise every op of the export graph
    # (padded min-sum, constant gather, one-hot matmul) without the full model.
    nrows = 8
    e = np.flatnonzero(graph.chk < nrows)
    sub = D.BaseGraph(
        bg=1,
        n_rows=nrows,
        n_cols=graph.n_cols,
        var=graph.var[e].copy(),
        chk=graph.chk[e].copy(),
        shift=graph.shift[e].copy(),
    )
    z = soft.shape[-1]
    model = EX.ExportDepth4Decode(sub, 1, 2, z, alpha=0.8, beta=0.0)
    ref = model(tf.constant(soft[None, ...].astype(np.float32)))
    ref_soft = np.asarray(ref["soft"])
    ref_bits = np.asarray(ref["bits"])
    with tempfile.TemporaryDirectory() as tmp:
        path = str(Path(tmp) / "sm")

        @tf.function(input_signature=[tf.TensorSpec((1, graph.n_cols, z), tf.float32, name="soft")])
        def serve(x):
            out = model(x)
            return out["soft"], out["bits"]

        tf.saved_model.save(model, path, signatures={"serving_default": serve})
        ml = ct.convert(
            path,
            source="tensorflow",
            inputs=[ct.TensorType(name="soft", shape=(1, graph.n_cols, z), dtype=np.float32)],
            convert_to="mlprogram",
            compute_precision=ct.precision.FLOAT32,
            minimum_deployment_target=ct.target.iOS17,
        )
        out = ml.predict({"soft": soft[None, ...].astype(np.float32)})
        # The TF frontend names the tuple outputs Identity (soft) and
        # Identity_1 (bits); verified by value in the S3 bisect (D29).
        np.testing.assert_allclose(out["Identity"], ref_soft, atol=2e-3, rtol=1e-3)
        np.testing.assert_allclose(out["Identity_1"], ref_bits, atol=1e-3, rtol=0)
    print("Core ML (8 checks, G=1, D=2): soft and bits match the export graph")


def main():
    z = 96
    set_index = int(np.load(NPZ)["lsindex"][z])
    graph = D.load_base_graph_npz(NPZ, set_index)
    soft = np.random.default_rng(20261210).normal(size=(graph.n_cols, z))
    test_graph_matches_numpy(graph, soft)
    test_coreml_small(graph, soft)


if __name__ == "__main__":
    main()
