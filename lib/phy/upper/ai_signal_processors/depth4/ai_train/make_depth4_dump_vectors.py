#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""Turn depth4 dump files into a `depth4_engine_check` vector file.

`analyze_depth4_dump.py` explains one call; this tool makes the whole set replayable through the
C++ engine, which is what separates "the model is wrong" from "this Core ML tier is wrong":

    make_depth4_dump_vectors.py <dump dir or one .bin> --out /tmp/depth4_engine/dumps.bin \
        --groups 8 --rounds 8
    depth4_engine_check <model.mlmodelc> /tmp/depth4_engine/dumps.bin
    OCUDU_DEPTH4_COMPUTE_UNITS=cpu depth4_engine_check <model.mlmodelc> /tmp/depth4_engine/dumps.bin

The expected bits are the NumPy reference's hard decisions for the SAME model input `soft` stored in
the dump (G=8, D=8, alpha=0.8 by default; pass --groups/--rounds/--alpha to match the bundle under
test). `depth4_engine_check` then reports the per-vector bit mismatch, so a tier that returns all-zero
shows up as "mismatch == numpy ones" on every vector (D68).

Note the dump's `soft` is the exact fp16 model input, which already contains the host-side filler +64
and the punctured 2Z; nothing is reconstructed here.
"""
from __future__ import annotations

import argparse
import glob
import struct
import sys
from pathlib import Path

import numpy as np

THIS = Path(__file__).resolve()
TRAIN = THIS.parent
REPO = THIS.parents[6]
sys.path.insert(0, str(TRAIN))

import depth4_ldpc as D  # noqa: E402

MAGIC_DUMP = 0x4434444D
MAGIC_VECTOR = 0x44345631
Z = 96
NOF_COLUMNS = 68
NPZ = REPO / "doc_chinese/depth4_lpdc_ai/work_tmp/m1/bg1_matrices.npz"


def read_dump(path: Path) -> np.ndarray:
    raw = path.read_bytes()
    header = struct.unpack("<12I", raw[:48])
    magic, z, _msg, _filler, _sig, _ones, _crc, _pred, rm_len, soft_len, _out_len, _degenerate = header
    if magic != MAGIC_DUMP or z != Z or soft_len != NOF_COLUMNS * Z:
        raise SystemExit(f"{path}: unexpected dump header {header}")
    offset = 48 + rm_len
    soft = np.frombuffer(raw[offset:offset + soft_len * 2], dtype=np.float16)
    return soft.reshape(NOF_COLUMNS, Z).copy()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dump", help="a dump directory or one .bin file")
    ap.add_argument("--out", required=True, help="engine check vector file to write")
    ap.add_argument("--npz", default=str(NPZ))
    ap.add_argument("--groups", type=int, default=8)
    ap.add_argument("--rounds", type=int, default=8)
    ap.add_argument("--alpha", type=float, default=0.8)
    ap.add_argument("--limit", type=int, default=0, help="at most N dumps (0 = all)")
    args = ap.parse_args()

    source = Path(args.dump)
    paths = sorted(source.glob("*.bin")) if source.is_dir() else [source]
    if not paths:
        raise SystemExit(f"no .bin dumps under {source}")
    if args.limit > 0:
        paths = paths[: args.limit]

    graph = D.load_base_graph_npz(args.npz, 1)
    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    with out.open("wb") as file:
        file.write(struct.pack("<4I", MAGIC_VECTOR, NOF_COLUMNS, Z, len(paths)))
        for path in paths:
            soft = read_dump(path)
            state = D.grouped_layered(soft, graph, args.groups, args.rounds, alpha=args.alpha, beta=0.0)
            bits = D.hard_bits(state.soft).reshape(-1).astype(np.uint8)
            file.write(soft.astype(np.float16).tobytes())
            file.write(bits.tobytes())
            print(f"{path.name}: numpy ones={int(bits.sum())}")

    print(f"wrote {out} ({len(paths)} vectors, G={args.groups} D={args.rounds} alpha={args.alpha})")


if __name__ == "__main__":
    main()
