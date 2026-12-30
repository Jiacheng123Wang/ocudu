#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""Analyze one depth4 dump written by depth4_decode_bits.

The dump is produced when the Core ML model returns all-zero on a non-zero input (degenerate) or fails
its CB CRC. It contains the rate-matched LLRs, the exact model input soft, the model output bits, and the
hard bits written to cb_data. This script:

  1. reports the input statistics (rm sign/zero, first 2Z zeros, filler +64, transmitted LLRs);
  2. replays the same soft through the NumPy grouped-layered reference (G=8, D=8);
  3. compares the model bits with the NumPy bits and checks the CRC of both.

If NumPy decodes (non-zero bits, CRC 0) while the model is all-zero, the issue is in the model/input
(Core ML/fp16); if both are all-zero, the soft itself is degenerate (rate/erasures/filler).
"""
from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

import numpy as np

THIS = Path(__file__).resolve()
TRAIN = THIS.parent
REPO = THIS.parents[6]
sys.path.insert(0, str(TRAIN))

import depth4_ldpc as D  # noqa: E402

MAGIC = 0x4434444D
BG1 = REPO / "doc_chinese/depth4_lpdc_ai/work_tmp/m1/bg1_matrices.npz"
Z = 96
NOF_COLUMNS = 68
K = 22 * Z


def crc_remainder(bits, poly):
    order = poly.bit_length() - 1
    reg = 0
    for bit in bits:
        reg = (reg << 1) | int(bit)
        if reg & (1 << order):
            reg ^= poly
    for _ in range(order):
        reg <<= 1
        if reg & (1 << order):
            reg ^= poly
    return reg & ((1 << order) - 1)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dump")
    ap.add_argument("--npz", default=str(BG1))
    ap.add_argument("--groups", type=int, default=8)
    ap.add_argument("--rounds", type=int, default=8)
    ap.add_argument("--crc-bits", type=int, default=16, choices=(16, 24))
    args = ap.parse_args()

    raw = Path(args.dump).read_bytes()
    h = struct.unpack("<12I", raw[:48])
    magic, z, msg, filler, sig, ones, crc_ok, predicted, rm_len, soft_len, out_len, degenerate = h
    if magic != MAGIC or z != Z or msg != K:
        raise SystemExit(f"unexpected header {h}")
    off = 48
    rm = np.frombuffer(raw[off:off + rm_len], dtype=np.int8).copy()
    off += rm_len
    soft = np.frombuffer(raw[off:off + soft_len * 2], dtype=np.float16).astype(np.float32).reshape(NOF_COLUMNS, z).copy()
    off += soft_len * 2
    out = np.frombuffer(raw[off:off + out_len * 2], dtype=np.float16).astype(np.float32).reshape(NOF_COLUMNS, z).copy()
    off += out_len * 2
    bits = np.frombuffer(raw[off:off + msg], dtype=np.uint8).copy()
    bits_model = (out.reshape(-1)[:msg] >= 0.5).astype(np.uint8)

    poly = 0x11021 if args.crc_bits == 16 else 0x1864cfb
    print(f"dump: {args.dump}")
    print(f"header: msg={msg} filler={filler} significant={sig} ones={ones} crc_ok={crc_ok} "
          f"predicted={predicted} degenerate={degenerate} rm={rm_len} soft={soft_len} out={out_len}")
    print(f"rm: n={rm.size} nonzero={np.count_nonzero(rm)} neg={np.count_nonzero(rm < 0)} "
          f"zero={np.count_nonzero(rm == 0)} min={rm.min()} max={rm.max()}")
    # soft is [68, Z] = [2Z punctured][66Z rate-matched], so index 2Z+i is cb_data bit i. The previous
    # version sliced rows (soft[:2*z] is the whole array) and read the filler from the wrong window, which
    # printed "transmitted nonzero=0" on every dump even though most of the transmitted part was non-zero.
    # cb_data bit i is codeword bit i, so the known-zero filler (the last `filler` information bits) sits
    # at flat[msg - filler : msg]; the transmitted part is the 66Z after the 2Z puncture.
    flat = soft.reshape(-1)
    print(f"soft: first2Z nonzero={np.count_nonzero(flat[:2 * z])} "
          f"filler(+64)={np.count_nonzero(flat[msg - filler:msg] > 50)} "
          f"transmitted nonzero={np.count_nonzero(flat[2 * z:])}")
    print(f"model: ones={int(bits_model.sum())} crc={crc_remainder(bits_model[:sig], poly)}")
    print(f"cb_data: ones={int(bits.sum())} crc={crc_remainder(bits[:sig], poly)}")

    graph = D.load_base_graph_npz(args.npz, 1)
    state = D.grouped_layered(soft, graph, args.groups, args.rounds)
    np_bits = D.hard_bits(state.soft).reshape(-1)[:msg].astype(np.uint8)
    np_crc = crc_remainder(np_bits[:sig], poly)
    print(f"numpy: ones={int(np_bits.sum())} crc={np_crc} mismatch_vs_model={int(np.count_nonzero(np_bits != bits_model))}")

    if np.count_nonzero(np_bits) > 0 and np_crc == 0:
        print("verdict: NumPy decodes correctly -> the problem is the model/input (Core ML/fp16), not the soft")
    elif np.count_nonzero(np_bits) == 0:
        print("verdict: NumPy also all-zero -> the soft itself is degenerate (rate/erasures/filler)")
    else:
        print("verdict: NumPy decodes but not CRC-clean -> decode/CRC issue in the reference")


if __name__ == "__main__":
    main()
