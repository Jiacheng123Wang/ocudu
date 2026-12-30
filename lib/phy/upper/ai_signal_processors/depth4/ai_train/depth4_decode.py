#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""S2-1b: the grouped-layered decode segment as a Keras layer (TF reference).

This is the training-side twin of ``depth4_ldpc.py``'s NumPy reference.  It is
deliberately one layer with a Python loop over G groups and D rounds: the graph
is static and unrolled, which is what the Core ML export will consume, and the
Keras graph can be compared element by element against the NumPy reference
before anything is exported.

The per-degree ``alpha``/``beta`` are constants by default (the P0 fidelity
initialisation: alpha=0.8, beta=0, damping=1).  ``trainable=True`` turns them
into variables for P1; the schedule (G, D) never changes the parameter count,
which is the invariant the design relies on (design section 4.1/4.3).

The layer uses segment reductions and scatter updates because that is the
fastest training graph.  The *export* graph (S3) must replace them with padded
reductions and constant-index gathers (design I10); the two are checked to be
bit-identical, not assumed to be.
"""
from __future__ import annotations

import numpy as np
import tensorflow as tf

from depth4_ldpc import BaseGraph


class GroupedLayered(tf.keras.layers.Layer):
    """D rounds x G groups of normalized min-sum on one base graph."""

    def __init__(
        self,
        graph: BaseGraph,
        nof_groups: int,
        rounds: int,
        z: int,
        alpha: float = 0.8,
        beta: float = 0.0,
        damping: float = 1.0,
        trainable_params: bool = False,
        name: str | None = None,
    ):
        super().__init__(name=name)
        self.graph = graph
        self.nof_groups = int(nof_groups)
        self.rounds = int(rounds)
        self.z = int(z)
        self.trainable_params = bool(trainable_params)

        if z <= 0:
            raise ValueError(f"invalid lifting size z={z}")
        if not 0 < nof_groups <= graph.n_rows:
            raise ValueError(f"nof_groups must be in 1..{graph.n_rows}")

        # Per-group constants: the group's edges, its per-check split sizes, and
        # the two permutations that move between the variable and check domains.
        self.groups = []
        degree = graph.check_degree()
        for rows in np.array_split(np.arange(graph.n_rows), self.nof_groups):
            group_edges = np.flatnonzero(np.isin(graph.chk, rows))
            # Edges are row-major, so a group is a concatenation of contiguous
            # check blocks.  The split sizes are static and are what lets the
            # per-check min-sum be a loop over blocks, exactly like the NumPy
            # reference (a segment-wide min would mix checks, which is the bug
            # this split exists to avoid).
            _, counts = np.unique(graph.chk[group_edges], return_counts=True)
            self.groups.append(
                {
                    "edges": tf.constant(group_edges, tf.int32),
                    "var": tf.constant(graph.var[group_edges], tf.int32),
                    "split_sizes": [int(c) for c in counts],
                    "perm_in": tf.constant(_perm_group(group_edges, self.z, graph.shift, +1), tf.int32),
                    "perm_out": tf.constant(_perm_group(group_edges, self.z, graph.shift, -1), tf.int32),
                }
            )
        self.max_degree = int(degree.max())
        self._alpha0 = np.full(self.max_degree + 1, float(alpha), np.float32)
        self._beta0 = np.full(self.max_degree + 1, float(beta), np.float32)
        self._damping0 = np.full(self.rounds, float(damping), np.float32)
        # P0 constants live OUTSIDE build(): a constant created in build() is
        # scoped to Keras's scratch graph and cannot be used by call().
        self.alpha = tf.constant(self._alpha0)
        self.beta = tf.constant(self._beta0)
        self.damping = tf.constant(self._damping0)

    def build(self, input_shape):
        if self.trainable_params:
            self.alpha = self.add_weight(
                name="alpha", shape=(self.max_degree + 1,), initializer=tf.constant_initializer(self._alpha0)
            )
            self.beta = self.add_weight(
                name="beta", shape=(self.max_degree + 1,), initializer=tf.constant_initializer(self._beta0)
            )
            self.damping = self.add_weight(
                name="damping", shape=(self.rounds,), initializer=tf.constant_initializer(self._damping0)
            )

    def call(self, soft):
        # The training graph uses [n_cols, Z]; Core ML wants a static batch
        # dimension, so accept [1, n_cols, Z] as well and restore it on output.
        batched = soft.shape.rank == 3
        if batched:
            if soft.shape[0] != 1:
                raise ValueError("only batch size 1 is supported")
            soft = soft[0]
        soft = tf.cast(soft, tf.float32)
        c2v = tf.zeros((self.graph.nof_edges, self.z), tf.float32)
        for r in range(self.rounds):
            for g in self.groups:
                v2c = tf.gather(soft, g["var"]) - tf.gather(c2v, g["edges"])
                flat = tf.reshape(v2c, [-1])
                v2c = tf.reshape(tf.gather(flat, g["perm_in"]), (-1, self.z))
                msg = tf.concat(
                    [self._check_update(block) for block in tf.split(v2c, g["split_sizes"], axis=0)],
                    axis=0,
                )
                flat = tf.reshape(msg, [-1])
                msg = tf.reshape(tf.gather(flat, g["perm_out"]), (-1, self.z))
                delta = msg - tf.gather(c2v, g["edges"])
                soft = tf.tensor_scatter_nd_add(
                    soft, tf.expand_dims(g["var"], 1), self.damping[r] * delta
                )
                c2v = tf.tensor_scatter_nd_update(c2v, tf.expand_dims(g["edges"], 1), msg)
        return tf.expand_dims(soft, 0) if batched else soft

    def _check_update(self, v2c):
        """One check node's excluding-self min-sum, in the check domain."""
        deg = int(v2c.shape[0])
        sign = tf.where(v2c < 0.0, -1.0, 1.0)
        mag = tf.abs(v2c)
        if deg == 1:
            return tf.zeros_like(v2c)
        min1 = tf.reduce_min(mag, axis=0)
        arg1 = tf.cast(tf.argmin(mag, axis=0), tf.int32)
        rank = tf.range(deg)[:, None]
        first = tf.equal(rank, arg1[None, :])
        min2 = tf.reduce_min(tf.where(first, tf.fill(tf.shape(mag), 1e6), mag), axis=0)
        min_excl = tf.where(first, min2[None, :], min1[None, :])
        sign_prod = tf.reduce_prod(sign, axis=0)
        a = self.alpha[deg]
        b = self.beta[deg]
        return a * tf.maximum(min_excl - b, 0.0) * (sign_prod[None, :] * sign)


def _perm_group(edges: np.ndarray, z: int, shift: np.ndarray, direction: int) -> np.ndarray:
    local = np.arange(edges.size)[:, None]
    lane = np.arange(z)[None, :]
    src = (lane + direction * shift[edges][:, None]) % z
    return (local * z + src).reshape(-1).astype(np.int32)


class Depth4Decode(tf.keras.Model):
    """The decode segment only: soft in codeword order -> soft + hard bits."""

    def __init__(self, graph, nof_groups, rounds, z, **kw):
        super().__init__(name=kw.pop("name", "depth4_decode"))
        self.layer = GroupedLayered(graph, nof_groups, rounds, z, **kw)

    def call(self, soft):
        out = self.layer(soft)
        return {"soft": out, "bits": tf.cast(out < 0.0, tf.float32)}


def build_from_npz(npz_path: str, set_index: int, nof_groups: int, rounds: int, z: int, **kw):
    from depth4_ldpc import load_base_graph_npz

    graph = load_base_graph_npz(npz_path, set_index)
    return Depth4Decode(graph, nof_groups, rounds, z, **kw), graph
