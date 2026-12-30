#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""S3b: the depth4 grouped-layered decoder built directly in MIL.

Why this file exists: the TF 2.21 -> coremltools 9.0 frontend converts the
export graph but gets the full 46-check graph's values wrong (D29).  Rather
than fight the frontend, this module builds the same ops in MIL, where every
shape and every gather index is explicit.  It is the toolchain-first path the
design D30(d) asks for.

The MIL graph is the same algorithm as ``depth4_ldpc.grouped_layered``:
padding to [n_checks, max_deg, Z], constant gathers with the QC shift folded in,
a parity sum for the sign, and one-hot matmuls for the soft / c2v updates.
"""
from __future__ import annotations

import numpy as np
import coremltools as ct
from coremltools.converters.mil import Builder as mb
from coremltools.converters.mil.mil import types

from depth4_ldpc import BaseGraph


def group_constants(graph: BaseGraph, nof_groups: int, z: int, alpha: float, beta: float):
    """The NumPy constants of one grouped-layered graph (same as depth4_export)."""
    degree = graph.check_degree()
    groups = []
    for rows in np.array_split(np.arange(graph.n_rows), nof_groups):
        group_edges = np.flatnonzero(np.isin(graph.chk, rows))
        chk = graph.chk[group_edges]
        counts = np.array([np.count_nonzero(chk == r) for r in rows], np.int64)
        max_deg = int(counts.max())
        n_checks = len(rows)
        n_slots = n_checks * max_deg
        shape = (n_checks, max_deg, z)
        valid = np.zeros((n_checks, max_deg), np.float32)
        var = np.zeros((n_checks, max_deg), np.int32)
        edge = np.zeros((n_checks, max_deg), np.int32)
        shift = np.zeros((n_checks, max_deg), np.int32)
        pos = 0
        for c, r in enumerate(rows):
            cnt = int(counts[c])
            valid[c, :cnt] = 1.0
            var[c, :cnt] = graph.var[group_edges[pos:pos + cnt]]
            edge[c, :cnt] = group_edges[pos:pos + cnt]
            shift[c, :cnt] = graph.shift[group_edges[pos:pos + cnt]]
            pos += cnt
        lane = np.arange(z)[None, None, :]
        soft_idx = var[:, :, None] * z + (lane + shift[:, :, None]) % z
        c2v_idx = edge[:, :, None] * z + (lane + shift[:, :, None]) % z
        slot = np.arange(n_slots).reshape(n_checks, max_deg)[:, :, None]
        rev_idx = slot * z + (lane - shift[:, :, None]) % z
        min_idx = np.broadcast_to((np.arange(n_checks) * z)[:, None, None] + lane, shape).copy()
        c2v_plain = edge[:, :, None] * z + lane  # variable-domain c2v, no QC shift
        real_slot = []
        for c in range(n_checks):
            for s in range(int(counts[c])):
                real_slot.append(c * max_deg + s)
        w_var = np.zeros((graph.n_cols, n_slots), np.float32)
        w_edge = np.zeros((graph.nof_edges, n_slots), np.float32)
        w_inc = np.zeros((graph.n_cols, graph.nof_edges), np.float32)
        edge_mask = np.zeros((graph.nof_edges, 1), np.float32)
        for c in range(n_checks):
            for s in range(max_deg):
                col = c * max_deg + s
                if valid[c, s] > 0.0:
                    w_var[var[c, s], col] = 1.0
                    w_edge[edge[c, s], col] = 1.0
                    w_inc[var[c, s], edge[c, s]] = 1.0
                    edge_mask[edge[c, s], 0] = 1.0
        groups.append(
            {
                "n_checks": n_checks,
                "max_deg": max_deg,
                "n_slots": n_slots,
                "shape": shape,
                "valid_full": np.broadcast_to(valid[:, :, None], shape).astype(np.float32).copy(),
                "alpha_full": np.full(shape, alpha, np.float32),
                "beta_full": np.full(shape, beta, np.float32),
                "min_idx": min_idx.astype(np.int32).reshape(-1),
                "c2v_plain": c2v_plain.astype(np.int32).reshape(-1),
                "edges": group_edges.astype(np.int32),
                "real_slot_idx": np.asarray(real_slot, np.int32),
                "soft_idx": soft_idx.astype(np.int32).reshape(-1),
                "c2v_idx": c2v_idx.astype(np.int32).reshape(-1),
                "rev_idx": rev_idx.astype(np.int32).reshape(-1),
                "w_var": w_var,
                "w_edge": w_edge,
                "w_inc": w_inc,
                "edge_mask": edge_mask,
            }
        )
    return groups


def build_program(graph: BaseGraph, nof_groups: int, rounds: int, z: int,
                  alpha: float = 0.8, beta: float = 0.0, damping: float = 1.0,
                  optimized: bool = False):
    groups = group_constants(graph, nof_groups, z, alpha, beta)
    nc, ne = graph.n_cols, graph.nof_edges

    @mb.program(
        input_specs=[mb.TensorSpec(shape=(1, nc, z), dtype=types.fp32)],
        opset_version=ct.target.iOS17,
    )
    def prog(soft):
        def C(a, name=None):
            kwargs = {"val": np.asarray(a, np.float32)}
            if name is not None:
                kwargs["name"] = name
            return mb.const(**kwargs)

        def I(a):
            return mb.const(val=np.asarray(a, np.int32))

        x = mb.reshape(x=soft, shape=[nc, z], name="soft_flat")
        c2v = mb.const(val=np.zeros((ne, z), np.float32), name="c2v0")
        for _ in range(rounds):
            for g in groups:
                fm = mb.reshape(x=mb.gather(
                    x=mb.reshape(x=x, shape=[nc * z]), indices=I(g["soft_idx"]), axis=0
                ), shape=list(g["shape"]))
                fc = mb.reshape(x=mb.gather(
                    x=mb.reshape(x=c2v, shape=[ne * z]), indices=I(g["c2v_idx"]), axis=0
                ), shape=list(g["shape"]))
                v2c = mb.sub(x=fm, y=fc)
                vfull = C(g["valid_full"])
                mag = mb.add(x=mb.mul(x=mb.abs(x=v2c), y=vfull),
                             y=mb.mul(x=C(1e6), y=mb.sub(x=C(1.0), y=vfull)))
                sign = mb.add(x=mb.mul(x=mb.sub(x=C(1.0), y=mb.mul(x=C(2.0), y=mb.cast(
                    x=mb.less(x=v2c, y=C(0.0)), dtype="fp32"))), y=vfull),
                    y=mb.sub(x=C(1.0), y=vfull))
                min1 = mb.reduce_min(x=mag, axes=[1], keep_dims=True)
                min1g = mb.reshape(x=mb.gather(
                    x=mb.reshape(x=min1, shape=[g["n_checks"] * z]), indices=I(g["min_idx"]), axis=0
                ), shape=list(g["shape"]))
                is_min = mb.equal(x=mag, y=min1g)
                big = C(np.full(g["shape"], 1e6, np.float32))
                min2 = mb.reduce_min(x=mb.select(cond=is_min, a=big, b=mag), axes=[1], keep_dims=True)
                min2g = mb.reshape(x=mb.gather(
                    x=mb.reshape(x=min2, shape=[g["n_checks"] * z]), indices=I(g["min_idx"]), axis=0
                ), shape=list(g["shape"]))
                min_excl = mb.add(x=min1g, y=mb.mul(x=mb.cast(x=is_min, dtype="fp32"),
                                                     y=mb.sub(x=min2g, y=min1g)))
                parity = mb.mod(
                    x=mb.reduce_sum(x=mb.mul(x=mb.cast(x=mb.less(x=v2c, y=C(0.0)), dtype="fp32"),
                                               y=vfull), axes=[1], keep_dims=True),
                    y=C(2.0),
                )
                sgn = mb.sub(x=C(1.0), y=mb.mul(x=C(2.0), y=parity))
                sgng = mb.reshape(x=mb.gather(
                    x=mb.reshape(x=sgn, shape=[g["n_checks"] * z]), indices=I(g["min_idx"]), axis=0
                ), shape=list(g["shape"]))
                msg = mb.mul(x=mb.mul(x=mb.mul(x=C(g["alpha_full"]),
                                               y=mb.maximum(x=mb.sub(x=min_excl, y=C(g["beta_full"])),
                                                            y=C(0.0))),
                                      y=mb.mul(x=sgng, y=sign)),
                             y=vfull)
                msg_var = mb.reshape(x=mb.gather(
                    x=mb.reshape(x=msg, shape=[g["n_slots"] * z]), indices=I(g["rev_idx"]), axis=0
                ), shape=list(g["shape"]))
                msg2 = mb.reshape(x=msg_var, shape=[g["n_slots"], z])
                if optimized:
                    # D=1 has no second round, so c2v is dead: skip it.  For D>1,
                    # fetch c2v at the group's edges and subtract before w_var; the
                    # c2v update is a scatter, not a [316, n_slots] matmul.
                    if rounds == 1:
                        delta = mb.matmul(x=C(g["w_var"]), y=msg2)
                    else:
                        c2v_slots = mb.reshape(
                            x=mb.gather(x=mb.reshape(x=c2v, shape=[ne * z]), indices=I(g["c2v_plain"]), axis=0),
                            shape=[g["n_slots"], z],
                        )
                        delta = mb.matmul(x=C(g["w_var"]), y=mb.sub(x=msg2, y=c2v_slots))
                        msg_real = mb.gather(x=msg2, indices=I(g["real_slot_idx"]), axis=0)
                        c2v = mb.scatter(data=c2v, indices=I(g["edges"]), updates=msg_real, axis=0, mode="update")
                else:
                    new_c2v = mb.matmul(x=C(g["w_edge"]), y=msg2)
                    delta = mb.sub(x=mb.matmul(x=C(g["w_var"]), y=msg2),
                                   y=mb.matmul(x=C(g["w_inc"]), y=c2v))
                    c2v = mb.add(x=c2v, y=mb.mul(x=C(g["edge_mask"]), y=mb.sub(x=new_c2v, y=c2v)))
                x = mb.add(x=x, y=mb.mul(x=C(damping), y=delta))
        soft_out = mb.reshape(x=x, shape=[1, nc, z], name="soft_out")
        bits = mb.reshape(x=mb.cast(x=mb.less(x=x, y=C(0.0)), dtype="fp32"),
                          shape=[1, nc, z], name="bits")
        return soft_out, bits

    return prog
