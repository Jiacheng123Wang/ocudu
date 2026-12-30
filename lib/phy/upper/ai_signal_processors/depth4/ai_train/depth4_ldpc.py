#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""depth4 P0: the LDPC decode segment as a static graph, NumPy reference.

Three pieces are needed before any network or ANE work:

* the base-graph constants (edges, cyclic shifts, balanced check groups);
* the code-word assembly: for every codeword bit, the rate-matched source
  position, the known-filler flag, or an erasure;
* a grouped-layered normalized min-sum decoder (G groups, D rounds), which is
  the schedule the design uses instead of flooding (design D27).

The module is NumPy-only on purpose: it is the reference against which the
Keras and Core ML graphs are checked, and it must run on a machine without
TensorFlow or Core ML.

Conventions (measured, not assumed -- design D20.1):

* a codeword index ``c`` is the 5G NR order: base-graph column ``c // Z``,
  lane ``c % Z``; the first ``2 * Z`` bits are punctured and are erasures;
* the hard decision is ``soft < 0`` for a one; the cyclic shift enters the
  check domain with a minus and leaves it with a plus;
* the assembly is in the *full* codeword order (columns 0..nof_columns-1). The
  first two columns are erasures; the deployed graph maps columns 2.. to its
  ``nof_columns - 2`` buffer columns (a static slice, not a runtime op).
"""
from __future__ import annotations

import dataclasses
from pathlib import Path

import numpy as np

NO_EDGE = 0xFFFF
#: base graph -> (rows, columns, Kb)
BG_PARAMS = {1: (46, 68, 22), 2: (42, 52, 10)}
#: TS38.212 Table 5.4.2.1-2, the k0 factor of each redundancy version.
SHIFT_FACTOR = {1: (0, 17, 33, 56), 2: (0, 13, 25, 43)}


# ---------------------------------------------------------------------------
# Base graph
# ---------------------------------------------------------------------------


@dataclasses.dataclass(frozen=True)
class BaseGraph:
    """One base graph, as edge lists over the Z lanes."""

    bg: int
    n_rows: int
    n_cols: int
    var: np.ndarray
    chk: np.ndarray
    shift: np.ndarray

    @property
    def nof_edges(self) -> int:
        return int(self.var.size)

    def check_degree(self) -> np.ndarray:
        return np.bincount(self.chk, minlength=self.n_rows)

    def groups(self, nof_groups: int) -> list[np.ndarray]:
        """Balanced contiguous check-row groups, each as an array of edge indices.

        ``nof_groups == 1`` is flooding, ``nof_groups == n_rows`` is fully
        layered, and anything in between is the grouped-layered schedule.
        """
        if not 0 < nof_groups <= self.n_rows:
            raise ValueError(f"nof_groups must be in 1..{self.n_rows}, got {nof_groups}")
        rows = np.array_split(np.arange(self.n_rows), nof_groups)
        return [np.flatnonzero(np.isin(self.chk, r)) for r in rows]

    def syndrome_weight(self, hard: np.ndarray) -> int:
        """Number of unsatisfied checks of ``hard`` of shape ``[n_cols, Z]``.

        THE CONVENTION IS MEASURED (design D20.1): ``hard == 1`` is a negative
        soft value and the parity of a check reads ``bit[n, i - s]``, which is
        why the roll is ``-s`` and not ``+s``.  The first version used the
        opposite pair and reported zero satisfied checks on blocks the decoder
        itself had certified.
        """
        z = hard.shape[1]
        total = 0
        for m in range(self.n_rows):
            acc = np.zeros(z, dtype=np.uint8)
            for e in np.flatnonzero(self.chk == m):
                acc ^= np.roll(hard[self.var[e]], -int(self.shift[e]))
            total += int(acc.any())
        return total


def load_base_graph_npz(path: str | Path, set_index: int) -> BaseGraph:
    """Loads one lifting-size variant from the depth4 ``bg1_matrices.npz``.

    The file holds ``ls0..ls7`` (one base matrix per lifting-size set, uint16
    shifts, ``0xFFFF`` for a null block) and ``lsindex[Z]`` gives the set of a
    lifting size.  Only BG1 is present in that file today; the loader accepts
    any shape so a later BG2 file works unchanged.
    """
    data = np.load(path)
    matrix = data[f"ls{set_index}"]
    n_rows, n_cols = matrix.shape
    var, chk, shift = [], [], []
    for r in range(n_rows):
        for c in range(n_cols):
            s = int(matrix[r, c])
            if s != NO_EDGE:
                var.append(c)
                chk.append(r)
                shift.append(s)
    if (n_rows, n_cols) == (46, 68):
        bg = 1
    elif (n_rows, n_cols) == (42, 52):
        bg = 2
    else:
        raise ValueError(f"not a 5G NR base graph: {n_rows}x{n_cols}")
    return BaseGraph(
        bg=bg,
        n_rows=n_rows,
        n_cols=n_cols,
        var=np.asarray(var, dtype=np.int32),
        chk=np.asarray(chk, dtype=np.int32),
        shift=np.asarray(shift, dtype=np.int32),
    )


# ---------------------------------------------------------------------------
# Code-word assembly
# ---------------------------------------------------------------------------


def deinterleave_perm(e: int, qm: int) -> np.ndarray:
    """``out[k] == inp[perm[k]]`` for the TS38.212 5.4.2.2 bit deinterleaver.

    The forward interleaver writes ``qm`` rows of ``e // qm`` and reads
    columns, so the inverse is a transpose: ``perm[k] = (k % eqm) * qm + k // eqm``.
    """
    if qm < 1 or e % qm:
        raise ValueError(f"e={e} is not a multiple of qm={qm}")
    eqm = e // qm
    k = np.arange(e)
    return ((k % eqm) * qm + (k // eqm)).astype(np.int64)


@dataclasses.dataclass(frozen=True)
class AssemblyLayout:
    """Where each codeword bit comes from, for one reception.

    ``source[c]`` is a position in the received (rate-matched) LLR vector, or
    ``-1`` for an erasure.  ``filler[c]`` marks the known-zero filler bits,
    which are *known* rather than erasures.  ``repeated`` is true when the
    rate matching repeated at least one codeword bit (``E`` larger than the
    circular buffer): a single gather cannot soft-combine repetitions, so the
    P0 envelope excludes that case and the host would have to combine first.
    """

    source: np.ndarray
    filler: np.ndarray
    repeated: bool
    n: int
    z: int
    e: int
    qm: int
    nof_columns: int


def assembly_layout(
    nof_columns: int,
    z: int,
    kb: int,
    e: int,
    qm: int,
    rv: int,
    nof_filler: int = 0,
) -> AssemblyLayout:
    """Builds the codeword -> rate-matched-position map.

    Parameters follow TS38.212 5.4.2.1 and the reference implementation in
    ``ldpc_decode.dematch_indices``:

    * ``nof_columns``: codeword length in base-graph columns (68 for BG1);
    * ``z``: lifting size; ``kb``: 22 (BG1) or 10 (BG2);
    * ``e``: number of received LLRs (rate-matched length, multiple of ``qm``);
    * ``rv``: 0..3; ``nof_filler``: filler bits at the end of the systematic
      part (``Kb * Z - K_transmitted``).
    """
    bg = 1 if kb == 22 else 2
    if (nof_columns, kb) not in ((BG_PARAMS[bg][1], BG_PARAMS[bg][2]),):
        # The truncated-graph case uses nof_columns < the base graph's columns
        # and is still this graph, minus the trailing parity columns.
        if not (nof_columns < BG_PARAMS[bg][1] and kb == BG_PARAMS[bg][2]):
            raise ValueError(f"nof_columns={nof_columns} does not fit Kb={kb}")
    if e % qm:
        raise ValueError(f"e={e} is not a multiple of qm={qm}")

    n = nof_columns * z
    k_bits = kb * z
    k_transmitted = k_bits - nof_filler
    nof_systematic = k_transmitted - 2 * z
    buffer_length = (nof_columns - 2) * z - nof_filler
    if not 0 < nof_systematic < buffer_length:
        raise ValueError(
            f"invalid geometry: nof_systematic={nof_systematic} buffer={buffer_length}"
        )

    k0 = SHIFT_FACTOR[bg][rv] * z
    if k0 >= nof_systematic:
        k0 -= nof_filler

    source = np.full(n, -1, dtype=np.int32)
    hits = np.zeros(n, dtype=np.int64)
    perm = deinterleave_perm(e, qm)
    buffer_index = (np.arange(e) + k0) % buffer_length
    codeword_index = np.where(
        buffer_index < nof_systematic,
        2 * z + buffer_index,
        k_bits + (buffer_index - nof_systematic),
    )
    # A position can repeat when E exceeds the circular buffer; the receiver's
    # rate dematcher SUMS the repetitions, which one gather cannot do.
    np.add.at(hits, codeword_index, 1)
    for k, c in enumerate(codeword_index):
        if 0 <= c < n:
            source[c] = perm[k]
    filler = np.zeros(n, dtype=bool)
    if nof_filler:
        filler[k_transmitted:k_bits] = True
    return AssemblyLayout(
        source=source,
        filler=filler,
        repeated=bool(hits.max() > 1),
        n=n,
        z=z,
        e=e,
        qm=qm,
        nof_columns=nof_columns,
    )


def assemble(rm_llr: np.ndarray, layout: AssemblyLayout, filler_llr: float = 30.0) -> np.ndarray:
    """Assembles the codeword-order LLR vector from the rate-matched one.

    This is the whole "code-word assembly" of the network: one gather plus the
    known-filler constant.  Punctured and untransmitted positions stay at zero
    (erasures), exactly what the decoder's own rate dematcher leaves there.
    """
    rm_llr = np.asarray(rm_llr)
    if rm_llr.size != layout.e:
        raise ValueError(f"expected {layout.e} LLRs, got {rm_llr.size}")
    codeword = np.zeros(layout.n, dtype=np.float64)
    taken = layout.source >= 0
    codeword[taken] = rm_llr[layout.source[taken]]
    codeword[layout.filler] = filler_llr
    return codeword


# ---------------------------------------------------------------------------
# Grouped-layered normalized min-sum
# ---------------------------------------------------------------------------


@dataclasses.dataclass
class GroupedLayeredState:
    soft: np.ndarray
    c2v: np.ndarray


def grouped_layered(
    soft: np.ndarray,
    graph: BaseGraph,
    nof_groups: int,
    rounds: int,
    alpha: float | np.ndarray = 0.8,
    beta: float | np.ndarray = 0.0,
    damping: float = 1.0,
) -> GroupedLayeredState:
    """Runs ``rounds`` rounds of the grouped-layered schedule.

    One round covers every check once, in ``nof_groups`` sequential groups;
    within a group all checks use the *current* soft values (Gauss-Seidel
    between groups, Jacobi within a group).  ``nof_groups == 1`` is flooding,
    ``nof_groups == graph.n_rows`` is fully layered.

    ``alpha`` and ``beta`` may be scalars or arrays indexed by the check degree
    (the design's per-degree tables).  With ``beta == 0`` the update is
    homogeneous: a positive rescaling of the input does not change a decision.
    """
    soft = np.array(soft, dtype=np.float64, copy=True)
    z = soft.shape[1]
    if soft.shape != (graph.n_cols, z):
        raise ValueError(f"soft has shape {soft.shape}, expected {(graph.n_cols, z)}")

    degree = graph.check_degree()
    max_degree = int(degree.max())
    alpha_arr = np.full(max_degree + 1, float(alpha)) if np.ndim(alpha) == 0 else np.asarray(alpha, float)
    beta_arr = np.full(max_degree + 1, float(beta)) if np.ndim(beta) == 0 else np.asarray(beta, float)
    if alpha_arr.size <= max_degree or beta_arr.size <= max_degree:
        raise ValueError("alpha/beta tables must cover every check degree")

    c2v = np.zeros((graph.nof_edges, z), dtype=np.float64)
    for _ in range(rounds):
        for edges in graph.groups(nof_groups):
            shift = graph.shift[edges]
            # The check node lives in the CHECK domain: variable n, lane l talks
            # to check lane l - s (design D20.1).  The syndrome uses the same
            # rotation; forgetting it here is the defect this line fixes.
            v2c = soft[graph.var[edges]] - c2v[edges]
            v2c = np.stack([np.roll(v2c[i], -int(shift[i])) for i in range(edges.size)])
            new_check = np.empty_like(v2c)
            chk = graph.chk[edges]
            cuts = np.flatnonzero(np.diff(chk)) + 1
            starts = np.concatenate(([0], cuts))
            ends = np.concatenate((cuts, [chk.size]))
            for s, t in zip(starts, ends):
                block = v2c[s:t]
                deg = t - s
                if deg == 1:
                    new_check[s:t] = 0.0
                    continue
                signs = np.where(block < 0.0, -1.0, 1.0)
                mag = np.abs(block)
                min1 = mag.min(axis=0)
                arg1 = mag.argmin(axis=0)
                mag2 = mag.copy()
                mag2[arg1, np.arange(z)] = np.inf
                min2 = mag2.min(axis=0)
                min_excl = np.where(
                    np.arange(deg)[:, None] == arg1[None, :], min2[None, :], min1[None, :]
                )
                sign_prod = np.prod(signs, axis=0)
                a = alpha_arr[deg]
                b = beta_arr[deg]
                new_check[s:t] = a * np.maximum(min_excl - b, 0.0) * (sign_prod[None, :] * signs)
            # Back to the variable domain before the soft update and the state.
            new = np.stack([np.roll(new_check[i], +int(shift[i])) for i in range(edges.size)])
            delta = damping * (new - c2v[edges])
            np.add.at(soft, graph.var[edges], delta)
            c2v[edges] = new
    return GroupedLayeredState(soft=soft, c2v=c2v)


def hard_bits(soft: np.ndarray) -> np.ndarray:
    """``soft < 0`` is a one (the measured convention of design D20.1)."""
    return (soft < 0.0).astype(np.uint8)


def gold_sequence(c_init: int, length: int) -> np.ndarray:
    """TS38.211 5.2.1 Gold sequence, the same as ``dd_label.gold_seq``.

    Kept here so the assembly's descrambling sign can be generated without the
    metal training tree; the test cross-checks it against that implementation.
    """
    n = int(length)
    x1 = np.zeros(n + 1600, dtype=np.uint8)
    x2 = np.zeros(n + 1600, dtype=np.uint8)
    x1[0] = 1
    for i in range(31):
        x2[i] = (int(c_init) >> i) & 1
    for i in range(n + 1600 - 31):
        x1[i + 31] = (x1[i + 3] ^ x1[i]) & 1
        x2[i + 31] = (x2[i + 3] ^ x2[i + 2] ^ x2[i + 1] ^ x2[i]) & 1
    return (x1[1600:1600 + n] ^ x2[1600:1600 + n]).astype(np.uint8)
