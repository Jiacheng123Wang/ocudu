#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""M1: build known-codeword vectors for depth4_crc_check.

The vector is a valid BG1 Z=96 codeword whose systematic bits carry a CB CRC (CRC16/CRC24A), a noisy copy
of its 66Z transmitted LLRs (int8, the decoder's domain), and the true systematic bits. The C++ check runs
the same depth4_decode_bits the PUSCH codeblock decoder calls and verifies bits + CRC.
"""
from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve()
REPO = HERE.parents[6]
sys.path.insert(0, str(REPO / "lib/phy/upper/signal_processors/channel_estimator/metal/ai_train"))
import nr_ldpc as NL  # noqa: E402

MAGIC = 0x44344352


def crc_remainder(bits, poly):
    """The repo's crc_calculator_generic_impl: bit-by-bit MSB-first, then `order` zero bits."""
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
    ap.add_argument("--z", type=int, default=96)
    ap.add_argument("--crc-bits", type=int, default=16, choices=(16, 24))
    ap.add_argument("--count", type=int, default=20)
    ap.add_argument("--sigma", type=float, default=0.5, help="normalized LLR noise (before the 20x scale)")
    ap.add_argument("--out", default="/tmp/depth4_crc")
    args = ap.parse_args()

    z = args.z
    msg_length = 22 * z
    crc_bits = args.crc_bits
    data_bits = msg_length - crc_bits
    poly = 0x11021 if crc_bits == 16 else 0x1864cfb
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    rng = np.random.default_rng(20261211)

    vectors = []
    for _ in range(args.count):
        data = rng.integers(0, 2, size=data_bits, dtype=np.uint8)
        rem = crc_remainder(data, poly)
        crc_vec = np.array([(rem >> (crc_bits - 1 - i)) & 1 for i in range(crc_bits)], dtype=np.uint8)
        cb_bits = np.concatenate([data, crc_vec]).astype(np.uint8)
        assert crc_remainder(cb_bits, poly) == 0
        cw = NL.ldpc_encode(1, z, cb_bits).reshape(68, z)
        # 20x scale: the model is scale-invariant (beta=0), but int8 is the decoder's domain.
        llr = np.round((1.0 - 2.0 * cw.astype(np.float32)) * 20.0 + rng.normal(scale=args.sigma * 20.0, size=(68, z)))
        llr = np.clip(llr, -120, 120).astype(np.int8)
        vectors.append((llr.reshape(-1)[2 * z:68 * z], cb_bits))

    path = out / "vectors.bin"
    with open(path, "wb") as f:
        f.write(struct.pack("<IIIIII", MAGIC, z, msg_length, 0, crc_bits, args.count))
        for rm, bits in vectors:
            f.write(rm.astype(np.int8).tobytes())
            f.write(bits.astype(np.uint8).tobytes())
    print(f"vectors: {path} ({args.count} x {msg_length} bits, crc{crc_bits}, sigma={args.sigma})")


if __name__ == "__main__":
    main()
