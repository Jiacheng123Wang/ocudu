#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""S3-3: build the MIL model and a reference vector file for depth4_engine_check.

The vector file is the contract between NumPy and the C++ engine:
  magic (uint32 0x44345631), ncols, z, count, then per vector:
  soft (fp16, ncols*z), expected_bits (uint8, ncols*z).

The vectors are noisy VALID CODEWORDS, not random soft: the hard bits of a
converged decode are what the engine must reproduce, and near-zero random soft
would only measure fp16 tie flips.
"""
from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve()
REPO = HERE.parents[6]
sys.path.insert(0, str(HERE.parent))
sys.path.insert(0, str(REPO / "lib/phy/upper/signal_processors/channel_estimator/metal/ai_train"))

import coremltools as ct  # noqa: E402

import depth4_ldpc as D  # noqa: E402
import depth4_mil as M  # noqa: E402
import nr_ldpc as NL  # noqa: E402

NPZ = REPO / "doc_chinese/depth4_lpdc_ai/work_tmp/m1/bg1_matrices.npz"
MAGIC = 0x44345631


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--groups", type=int, default=8)
    ap.add_argument("--rounds", type=int, default=2)
    ap.add_argument("--z", type=int, default=96)
    ap.add_argument("--count", type=int, default=20)
    ap.add_argument("--sigma", type=float, default=0.8)
    ap.add_argument("--out", default="/tmp/depth4_engine")
    ap.add_argument("--precision", choices=("fp16", "fp32"), default="fp16")
    ap.add_argument("--optimized", action="store_true", help="skip dead c2v; scatter instead of w_edge matmul")
    args = ap.parse_args()

    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    z = args.z
    set_index = int(np.load(NPZ)["lsindex"][z])
    graph = D.load_base_graph_npz(NPZ, set_index)
    prog = M.build_program(graph, args.groups, args.rounds, z, optimized=args.optimized)
    precision = ct.precision.FLOAT16 if args.precision == "fp16" else ct.precision.FLOAT32
    ml = ct.convert(
        prog,
        convert_to="mlprogram",
        compute_precision=precision,
        minimum_deployment_target=ct.target.iOS17,
    )
    package = out / f"depth4_g{args.groups}_d{args.rounds}.mlpackage"
    if package.exists():
        import shutil

        shutil.rmtree(package)
    ml.save(str(package))

    rng = np.random.default_rng(20261210)
    vectors = []
    for _ in range(args.count):
        u = rng.integers(0, 2, size=22 * z, dtype=np.uint8)
        cw = NL.ldpc_encode(1, z, u).reshape(68, z)
        soft = ((1.0 - 2.0 * cw.astype(np.float32)) + rng.normal(scale=args.sigma, size=(68, z))).astype(np.float32)
        ref = D.grouped_layered(soft, graph, nof_groups=args.groups, rounds=args.rounds, alpha=0.8, beta=0.0).soft
        bits = D.hard_bits(ref).astype(np.uint8)
        vectors.append((soft.astype(np.float16), bits))

    vectors_path = out / "vectors.bin"
    with open(vectors_path, "wb") as f:
        f.write(struct.pack("<IIII", MAGIC, 68, z, len(vectors)))
        for soft, bits in vectors:
            f.write(soft.astype("<f2").tobytes())
            f.write(bits.tobytes())

    print(f"model: {package}")
    print(f"vectors: {vectors_path} ({len(vectors)} vectors, Z={z})")
    print(f"compile: xcrun coremlcompiler compile {package} {out}")


if __name__ == "__main__":
    main()
