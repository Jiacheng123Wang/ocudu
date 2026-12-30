#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""S3: the grouped-layered decode segment as an **export-friendly** TF graph.

The training layer (`depth4_decode.py`) uses segment reductions and scatter
updates.  Those are the right choice for training and the wrong one for Core
ML: the training graph converts 2248 MIL ops and then fails (design D28).  This
module is the other implementation the design's I10 asks for, built only from
ops Core ML can take:

  * **padding** the check domain to `[n_checks, max_deg, Z]` and masking it,
    so every reduction is a static `reduce_min`/`reduce_prod`;
  * one **constant gather** that folds the QC cyclic shift into the read
    (`soft[var*Z + (z+s)%Z]`), so no roll/scatter op appears;
  * a **dense one-hot matmul** for the two scatter-adds: the soft update
    (`W_var[n_cols, n_slots] @ msg`) and the edge state (`W_edge[n_edges,
    n_slots] @ msg`).

It must be **bit-identical to the training graph**, not merely close: the test
compares hard decisions and soft values element by element, and the same test
is repeated after conversion to Core ML.
"""
from __future__ import annotations

import numpy as np
import tensorflow as tf

from depth4_ldpc import BaseGraph


class ExportGroupedLayered(tf.keras.layers.Layer):
    """D rounds x G groups of normalized min-sum, padded/one-hot form."""

    def __init__(
        self,
        graph: BaseGraph,
        nof_groups: int,
        rounds: int,
        z: int,
        alpha: float = 0.8,
        beta: float = 0.0,
        damping: float = 1.0,
        name: str | None = None,
    ):
        super().__init__(name=name)
        self.graph = graph
        self.nof_groups = int(nof_groups)
        self.rounds = int(rounds)
        self.z = int(z)
        if not 0 < nof_groups <= graph.n_rows:
            raise ValueError(f"nof_groups must be in 1..{graph.n_rows}")

        degree = graph.check_degree()
        self.max_degree = int(degree.max())
        self.alpha_table = tf.constant(np.full(self.max_degree + 1, alpha, np.float32))
        self.beta_table = tf.constant(np.full(self.max_degree + 1, beta, np.float32))
        self.damping = tf.constant(np.full(self.rounds, damping, np.float32), tf.float32)

        self.groups = []
        for rows in np.array_split(np.arange(graph.n_rows), self.nof_groups):
            group_edges = np.flatnonzero(np.isin(graph.chk, rows))
            chk = graph.chk[group_edges]
            counts = np.array([np.count_nonzero(chk == r) for r in rows], np.int64)
            max_deg = int(counts.max())
            n_checks = len(rows)
            n_slots = n_checks * max_deg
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
            assert pos == group_edges.size
            lane = np.arange(self.z)[None, None, :]
            soft_idx = var[:, :, None] * self.z + (lane + shift[:, :, None]) % self.z
            c2v_idx = edge[:, :, None] * self.z + (lane + shift[:, :, None]) % self.z
            # Back to the variable lane.  The slot base matters: `msg` is the
            # group's flat [n_checks*max_deg*Z] tensor, not one check's.
            slot = np.arange(n_slots).reshape(n_checks, max_deg)[:, :, None]
            rev_idx = slot * self.z + (lane - shift[:, :, None]) % self.z
            # One-hot scatter matrices, in (check, slot) column order.
            w_var = np.zeros((graph.n_cols, n_slots), np.float32)
            w_edge = np.zeros((graph.nof_edges, n_slots), np.float32)
            w_inc = np.zeros((graph.n_cols, graph.nof_edges), np.float32)
            edge_mask = np.zeros(graph.nof_edges, np.float32)
            for c in range(n_checks):
                for s in range(max_deg):
                    col = c * max_deg + s
                    if valid[c, s] > 0.0:
                        w_var[var[c, s], col] = 1.0
                        w_edge[edge[c, s], col] = 1.0
                        w_inc[var[c, s], edge[c, s]] = 1.0
                        edge_mask[edge[c, s]] = 1.0
            deg_check = np.array([degree[int(r)] for r in rows], np.int32)
            full = (n_checks, max_deg, self.z)
            valid_full = np.broadcast_to(valid[:, :, None], full).astype(np.float32).copy()
            alpha_full = np.broadcast_to(
                np.array([alpha] * n_checks, np.float32)[:, None, None], full
            ).copy()
            beta_full = np.broadcast_to(
                np.array([beta] * n_checks, np.float32)[:, None, None], full
            ).copy()
            min_idx = np.broadcast_to(
                (np.arange(n_checks) * self.z)[:, None, None] + lane, full
            ).astype(np.int32).copy()
            self.groups.append(
                {
                    "n_checks": n_checks,
                    "max_deg": max_deg,
                    "n_slots": n_slots,
                    "valid_full": tf.constant(valid_full, tf.float32),
                    "alpha_full": tf.constant(alpha_full, tf.float32),
                    "beta_full": tf.constant(beta_full, tf.float32),
                    "min_idx": tf.constant(min_idx.reshape(-1), tf.int32),
                    "soft_idx": tf.constant(soft_idx.reshape(-1), tf.int32),
                    "c2v_idx": tf.constant(c2v_idx.reshape(-1), tf.int32),
                    "rev_idx": tf.constant(rev_idx.reshape(-1), tf.int32),
                    "w_var": tf.constant(w_var, tf.float32),
                    "w_edge": tf.constant(w_edge, tf.float32),
                    "w_inc": tf.constant(w_inc, tf.float32),
                    "edge_mask": tf.constant(edge_mask[:, None], tf.float32),
                    "shape": full,
                }
            )

    def call(self, soft):
        batched = soft.shape.rank == 3
        if batched:
            if soft.shape[0] != 1:
                raise ValueError("only batch size 1 is supported")
            soft = soft[0]
        soft = tf.cast(soft, tf.float32)
        c2v = tf.zeros((self.graph.nof_edges, self.z), tf.float32)
        for r in range(self.rounds):
            for g in self.groups:
                shape = g["shape"]
                sp = tf.reshape(tf.gather(tf.reshape(soft, [-1]), g["soft_idx"]), shape)
                cp = tf.reshape(tf.gather(tf.reshape(c2v, [-1]), g["c2v_idx"]), shape)
                v2c = sp - cp
                big = 1e6
                # Core ML (S3, 2026-12-10): no middle-axis broadcast anywhere.
                # Every per-check or per-degree value is materialised to the
                # full [n_checks, max_deg, Z] shape by a constant gather before
                # the elementwise op, because the TF frontend mis-converted
                # `sgn[:,None,:] * sign` (2.0 error) even with broadcast_to.
                vfull = g["valid_full"]
                mag = tf.abs(v2c) * vfull + big * (1.0 - vfull)
                # Arithmetic, not where(cond, -1, 1): the scalar-branch
                # select is what Core ML mis-converted (sign diff 2.0).
                neg = tf.cast(v2c < 0.0, tf.float32)
                sign = (1.0 - 2.0 * neg) * vfull + (1.0 - vfull)
                min1 = tf.reduce_min(mag, axis=1)
                min1g = tf.reshape(tf.gather(tf.reshape(min1, [-1]), g["min_idx"]), g["shape"])
                is_min = tf.equal(mag, min1g)
                min2 = tf.reduce_min(tf.where(is_min, big, mag), axis=1)
                min2g = tf.reshape(tf.gather(tf.reshape(min2, [-1]), g["min_idx"]), g["shape"])
                min_excl = min1g + tf.cast(is_min, tf.float32) * (min2g - min1g)
                # The padding slots must not enter the parity: their v2c is a
                # dummy read, not a real edge (G>1 groups have padded checks;
                # forgetting this made G=8 differ from NumPy by 5.4).
                sgn = 1.0 - 2.0 * tf.math.floormod(
                    tf.reduce_sum(tf.cast(v2c < 0.0, tf.float32) * vfull, axis=1), 2.0
                )
                sgng = tf.reshape(tf.gather(tf.reshape(sgn, [-1]), g["min_idx"]), g["shape"])
                msg = (
                    g["alpha_full"]
                    * tf.maximum(min_excl - g["beta_full"], 0.0)
                    * (sgng * sign)
                    * vfull
                )
                msg_var = tf.reshape(tf.gather(tf.reshape(msg, [-1]), g["rev_idx"]), shape)
                msg2 = tf.reshape(msg_var, (g["n_slots"], self.z))
                # The update is "replace", not "accumulate": delta is the new
                # message MINUS the old one, summed over the group's edges
                # (design D20.3).  The old state of edges outside the group is
                # kept by the edge mask.
                delta = tf.matmul(g["w_var"], msg2) - tf.matmul(g["w_inc"], c2v)
                soft = soft + self.damping[r] * delta
                # Arithmetic replace, not where(): the scalar-branch select
                # was the op that Core ML mis-converted for `sign`.
                new_c2v = tf.matmul(g["w_edge"], msg2)
                c2v = c2v + g["edge_mask"] * (new_c2v - c2v)
        return tf.expand_dims(soft, 0) if batched else soft


class ExportDepth4Decode(tf.keras.Model):
    def __init__(self, graph, nof_groups, rounds, z, **kw):
        super().__init__(name=kw.pop("name", "depth4_export_decode"))
        self.layer = ExportGroupedLayered(graph, nof_groups, rounds, z, **kw)

    def call(self, soft):
        out = self.layer(soft)
        return {"soft": out, "bits": tf.cast(out < 0.0, tf.float32)}
