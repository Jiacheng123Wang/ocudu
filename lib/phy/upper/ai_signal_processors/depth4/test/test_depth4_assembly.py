#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""depth4 P0 / S2: unit tests for the code-word assembly and the grouped-layered layer.

These are the tests that must pass BEFORE any ANE or export work.  They are
NumPy-only and use the existing reference implementations as the ground truth:

* ``ldpc_decode.dematch_indices`` / ``deinterleave_perm`` for the rate matching;
* ``dd_label.gold_seq`` for the descrambling sequence;
* ``nr_ldpc`` for the base graph and a valid codeword.

Run with either ``python3 test_depth4_assembly.py`` or ``pytest -q``.
"""
from __future__ import annotations

import sys
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve()
REPO = HERE.parents[6]
sys.path.insert(0, str(HERE.parents[1] / "ai_train"))

import depth4_ldpc as D  # noqa: E402

REF_DIR = REPO / "lib/phy/upper/signal_processors/channel_estimator/metal/ai_train"
sys.path.insert(0, str(REF_DIR))
import dd_label as REF_DD  # noqa: E402
import ldpc_decode as REF_LD  # noqa: E402
import nr_ldpc as REF_NL  # noqa: E402

BG1_NPZ = REPO / "doc_chinese/depth4_lpdc_ai/work_tmp/m1/bg1_matrices.npz"


# ---------------------------------------------------------------------------
# T1: assembly layout against the reference rate dematcher
# ---------------------------------------------------------------------------


def test_assembly_against_reference():
    rng = np.random.default_rng(20261209)
    cases = 0
    for bg in (1, 2):
        _mb, nb, kb = D.BG_PARAMS[bg]
        for z in (16, 96, 320):
            for qm in (1, 2, 4, 6, 8):
                for rv in (0, 1, 2, 3):
                    for filler in (0, 97):
                        k_bits = kb * z
                        k_transmitted = k_bits - filler
                        nof_systematic = k_transmitted - 2 * z
                        buffer_length = (nb - 2) * z - filler
                        e = (buffer_length // 7) // qm * qm
                        if e == 0:
                            continue
                        layout = D.assembly_layout(nb, z, kb, e, qm, rv, filler)
                        assert not layout.repeated, "test geometry must not repeat"

                        ref_idx, _ = REF_LD.dematch_indices(
                            k_transmitted, k_bits, z, e, rv, bg
                        )
                        perm = REF_LD.deinterleave_perm(e, qm)
                        for k in range(e):
                            c = int(ref_idx[k])
                            if 0 <= c < layout.n:
                                assert layout.source[c] == perm[k], (
                                    f"bg={bg} z={z} qm={qm} rv={rv} filler={filler} "
                                    f"k={k} c={c}"
                                )

                        rm = rng.normal(size=e)
                        ref_cw, received = REF_LD.rate_dematch(
                            rm[perm], k_transmitted, k_bits, z, e, rv, bg
                        )
                        ours = D.assemble(rm, layout, filler_llr=REF_LD.KNOWN_LLR)
                        np.testing.assert_allclose(
                            ours[received], ref_cw[received], atol=1e-9, rtol=0
                        )
                        filler_mask = np.zeros(layout.n, dtype=bool)
                        filler_mask[k_transmitted:k_bits] = True
                        np.testing.assert_allclose(
                            ours[filler_mask], REF_LD.KNOWN_LLR, atol=1e-9, rtol=0
                        )
                        cases += 1
    print(f"T1 assembly: {cases} geometries match the reference")


# ---------------------------------------------------------------------------
# T2: descrambling Gold sequence
# ---------------------------------------------------------------------------


def test_gold_sequence():
    for c_init in (0, 1, 0x1234, 0xFFFF, 0x1F0A5C3):
        for n in (64, 1000, 3456):
            np.testing.assert_array_equal(
                D.gold_sequence(c_init, n), REF_DD.gold_seq(c_init, n)
            )
    print("T2 gold: matches dd_label.gold_seq")


# ---------------------------------------------------------------------------
# T3: filler / punctured / untransmitted semantics
# ---------------------------------------------------------------------------


def test_filler_and_punctured_semantics():
    z, kb, nb, qm, rv, filler = 96, 22, 68, 4, 1, 97
    k_bits = kb * z
    k_transmitted = k_bits - filler
    buffer_length = (nb - 2) * z - filler
    e = (buffer_length // 5) // qm * qm
    layout = D.assembly_layout(nb, z, kb, e, qm, rv, filler)

    punctured = slice(0, 2 * z)
    assert np.all(layout.source[punctured] == -1)
    assert not np.any(layout.filler[punctured])

    filler_slice = slice(k_transmitted, k_bits)
    assert np.all(layout.filler[filler_slice])
    assert np.all(layout.source[filler_slice] == -1)

    assert not np.any(layout.filler[:k_transmitted])
    assert not np.any(layout.filler[k_bits:])
    # With E < buffer_length some parity columns are not transmitted; they must
    # be erasures, not filler.
    untransmitted = (layout.source == -1) & ~layout.filler
    assert untransmitted.sum() >= (buffer_length - e)
    print("T3 semantics: puncture/filler/erasure are distinct")


# ---------------------------------------------------------------------------
# T4: with beta = 0 the layer is scale invariant (the P0 scale freedom)
# ---------------------------------------------------------------------------


def _bg1(z: int) -> D.BaseGraph:
    data = np.load(BG1_NPZ)
    set_index = int(data["lsindex"][z])
    assert set_index != 255, f"Z={z} has no lifting set"
    return D.load_base_graph_npz(BG1_NPZ, set_index)


def test_scale_invariance():
    z = 96
    graph = _bg1(z)
    rng = np.random.default_rng(7)
    soft = rng.normal(size=(graph.n_cols, z))
    a = D.grouped_layered(soft, graph, nof_groups=8, rounds=2, alpha=0.8, beta=0.0)
    b = D.grouped_layered(2.0 * soft, graph, nof_groups=8, rounds=2, alpha=0.8, beta=0.0)
    np.testing.assert_array_equal(D.hard_bits(a.soft), D.hard_bits(b.soft))
    print("T4 scale: beta=0 decisions are invariant to a positive input scale")


# ---------------------------------------------------------------------------
# Independent references for the schedule
# ---------------------------------------------------------------------------


def _check_message(block, alpha, beta):
    """min-sum message for one check, independent of the production path."""
    deg, z = block.shape
    sign = np.where(block < 0.0, -1.0, 1.0)
    mag = np.abs(block)
    order = np.argsort(mag, axis=0)
    cols = np.arange(z)
    first = order[0, :]
    min1 = mag[first, cols]
    min2 = mag[order[1, :], cols] if deg > 1 else np.full(z, np.inf)
    min_excl = np.empty((deg, z))
    for p in range(deg):
        min_excl[p, :] = np.where(p == first, min2, min1)
    sign_prod = np.prod(sign, axis=0)
    return alpha * np.maximum(min_excl - beta, 0.0) * (sign_prod[None, :] * sign)


def serial_reference(soft, graph, rounds, alpha=0.8, beta=0.0):
    """Fully layered reference: one check row at a time, current soft."""
    soft = np.array(soft, dtype=np.float64, copy=True)
    c2v = np.zeros((graph.nof_edges, soft.shape[1]))
    for _ in range(rounds):
        for m in range(graph.n_rows):
            edges = np.flatnonzero(graph.chk == m)
            shift = graph.shift[edges]
            block = soft[graph.var[edges]] - c2v[edges]
            block = np.stack([np.roll(block[i], -int(shift[i])) for i in range(edges.size)])
            check = _check_message(block, alpha, beta)
            new = np.stack([np.roll(check[i], +int(shift[i])) for i in range(edges.size)])
            delta = new - c2v[edges]
            np.add.at(soft, graph.var[edges], delta)
            c2v[edges] = new
    return soft


def flooding_reference(soft, graph, rounds, alpha=0.8, beta=0.0):
    """Flooding reference: all checks from one snapshot, then one update."""
    soft = np.array(soft, dtype=np.float64, copy=True)
    c2v = np.zeros((graph.nof_edges, soft.shape[1]))
    z = soft.shape[1]
    for _ in range(rounds):
        new = np.empty_like(c2v)
        for m in range(graph.n_rows):
            edges = np.flatnonzero(graph.chk == m)
            shift = graph.shift[edges]
            block = soft[graph.var[edges]] - c2v[edges]
            block = np.stack([np.roll(block[i], -int(shift[i])) for i in range(edges.size)])
            check = _check_message(block, alpha, beta)
            new[edges] = np.stack([np.roll(check[i], +int(shift[i])) for i in range(edges.size)])
        delta = new - c2v
        np.add.at(soft, graph.var, delta)
        c2v = new
    return soft


def test_grouped_matches_references():
    z = 96
    graph = _bg1(z)
    rng = np.random.default_rng(11)
    soft = rng.normal(size=(graph.n_cols, z))

    flood = flooding_reference(soft, graph, rounds=2)
    ours = D.grouped_layered(soft, graph, nof_groups=1, rounds=2, alpha=0.8, beta=0.0)
    np.testing.assert_allclose(ours.soft, flood, atol=1e-10, rtol=0)

    serial = serial_reference(soft, graph, rounds=2)
    ours = D.grouped_layered(soft, graph, nof_groups=graph.n_rows, rounds=2, alpha=0.8, beta=0.0)
    np.testing.assert_allclose(ours.soft, serial, atol=1e-10, rtol=0)
    print("grouped-layered: G=1 is flooding, G=46 is fully layered")


def test_base_graph_matches_reference_and_syndrome():
    z = 96
    set_index = int(np.load(BG1_NPZ)["lsindex"][z])
    graph = _bg1(z)
    ref_bm = REF_NL._base_matrix(1, set_index)
    for e in range(graph.nof_edges):
        assert int(ref_bm[graph.chk[e], graph.var[e]]) == int(graph.shift[e])
    assert int((ref_bm >= 0).sum()) == graph.nof_edges

    rng = np.random.default_rng(3)
    u = rng.integers(0, 2, size=22 * z, dtype=np.uint8)
    cw = REF_NL.ldpc_encode(1, z, u)
    hard = np.asarray(cw, dtype=np.uint8).reshape(68, z)
    assert graph.syndrome_weight(hard) == 0
    print("base graph matches nr_ldpc; a valid codeword has syndrome 0")


def test_syndrome_drops_with_noise():
    z = 96
    graph = _bg1(z)
    rng = np.random.default_rng(5)
    u = rng.integers(0, 2, size=22 * z, dtype=np.uint8)
    cw = REF_NL.ldpc_encode(1, z, u).reshape(68, z)
    # Moderate noise: a few errors, enough for the syndrome to be non-zero.
    llr = np.where(cw == 0, 1.0, -1.0) + rng.normal(scale=1.0, size=(68, z))
    before = graph.syndrome_weight(D.hard_bits(llr))
    out = D.grouped_layered(llr, graph, nof_groups=8, rounds=10, alpha=0.8, beta=0.0)
    after = graph.syndrome_weight(D.hard_bits(out.soft))
    assert before > 0
    assert after < before, f"syndrome did not drop: {before} -> {after}"
    print(f"syndrome drops under noise: {before} -> {after}")


def main():
    test_assembly_against_reference()
    test_gold_sequence()
    test_filler_and_punctured_semantics()
    test_scale_invariance()
    test_grouped_matches_references()
    test_base_graph_matches_reference_and_syndrome()
    test_syndrome_drops_with_noise()
    print("all depth4 S2 tests passed")


if __name__ == "__main__":
    main()
