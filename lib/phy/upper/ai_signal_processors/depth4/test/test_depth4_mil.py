#!/usr/bin/env python3
"""S3b: the full 46-check grouped-layered graph, built directly in MIL.

The TF frontend was the D29 blocker.  This test builds the same graph in MIL
and checks:
  1. fp32: all 8 (G, D) cases match the NumPy reference (bits exact);
  2. fp16: on noisy valid codewords, the decoded bits equal fp32 and have
     syndrome 0 (the random-input bit flips are near-zero ties, not a decode
     failure; the gate is the bench vector / CRC, not random soft).
"""
from __future__ import annotations

import sys
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve()
REPO = HERE.parents[6]
sys.path.insert(0, str(HERE.parents[1] / "ai_train"))
sys.path.insert(0, str(REPO / "lib/phy/upper/signal_processors/channel_estimator/metal/ai_train"))

import depth4_ldpc as D  # noqa: E402

try:
    import coremltools as ct  # noqa: E402
except Exception as exc:  # pragma: no cover
    print(f"SKIP: coremltools unavailable ({exc})")
    sys.exit(0)

import depth4_mil as M  # noqa: E402
import nr_ldpc as NL  # noqa: E402

NPZ = REPO / "doc_chinese/depth4_lpdc_ai/work_tmp/m1/bg1_matrices.npz"


def _convert(prog, precision):
    return ct.convert(
        prog,
        convert_to="mlprogram",
        compute_precision=precision,
        minimum_deployment_target=ct.target.iOS17,
    )


def test_fp32_grid(graph, soft):
    for groups in (1, 4, 8, 46):
        for rounds in (1, 2):
            model = _convert(M.build_program(graph, groups, rounds, soft.shape[-1]), ct.precision.FLOAT32)
            out = model.predict({"soft": soft[None, ...].astype(np.float32)})
            ref = D.grouped_layered(soft, graph, nof_groups=groups, rounds=rounds, alpha=0.8, beta=0.0)
            np.testing.assert_allclose(out["soft_out"][0], ref.soft, atol=3e-5, rtol=1e-5)
            np.testing.assert_array_equal(out["bits"][0], D.hard_bits(ref.soft).astype(np.float32))
    print("MIL fp32: 8 (G,D) cases match NumPy, bits exact")


def test_fp16_codewords(graph, z):
    prog = M.build_program(graph, 8, 2, z)
    fp32 = _convert(prog, ct.precision.FLOAT32)
    fp16 = _convert(prog, ct.precision.FLOAT16)
    rng = np.random.default_rng(7)
    for _ in range(10):
        u = rng.integers(0, 2, size=22 * z, dtype=np.uint8)
        cw = NL.ldpc_encode(1, z, u).reshape(68, z)
        soft = ((1 - 2 * cw) + rng.normal(scale=0.8, size=(68, z))).astype(np.float32)[None]
        b32 = fp32.predict({"soft": soft})["bits"][0]
        b16 = fp16.predict({"soft": soft})["bits"][0]
        assert graph.syndrome_weight(b32.astype(np.uint8)) == 0
        assert graph.syndrome_weight(b16.astype(np.uint8)) == 0
        np.testing.assert_array_equal(b16, b32)
    print("MIL fp16: 10 noisy codewords decode to the same bits as fp32, syndrome 0")


def main():
    z = 96
    set_index = int(np.load(NPZ)["lsindex"][z])
    graph = D.load_base_graph_npz(NPZ, set_index)
    soft = np.random.default_rng(20261210).normal(size=(graph.n_cols, z))
    test_fp32_grid(graph, soft)
    test_fp16_codewords(graph, z)


if __name__ == "__main__":
    main()
