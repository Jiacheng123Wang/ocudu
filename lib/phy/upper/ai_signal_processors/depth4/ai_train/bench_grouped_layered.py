#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""S2-4: the (G, D) schedule curve of the depth4 decode segment, on synthetic AWGN.

Why synthetic first: the OTA corpus answers "does it help on our traffic", but it cannot separate
the schedule from the channel.  This bench fixes the code, the channel and the noise realisations,
and varies only G and D -- which is exactly the question P1 must answer before the deployed graph
is chosen (design D27).

The decoder is the NumPy reference in ``depth4_ldpc.py`` (grouped-layered normalized min-sum,
alpha=0.8, beta=0).  A block is a failure when the hard decision has a non-zero syndrome; when the
transmitted codeword is known (it is here) the bit error rate is reported too.

The classic layered CPU decoder is not in this bench: it is C++ and it is the baseline the P1
ruler measures against.  What this bench answers is narrower and cheaper: how much of the
flooding-to-layered gap does G recover, and what does D buy on top.

Usage:
    python3 bench_grouped_layered.py --quick
    python3 bench_grouped_layered.py --z 96 --trials 100 --sigmas 0.9,1.0,1.1 --out gd.csv
"""
from __future__ import annotations

import argparse
import csv
import sys
import time
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve()
REPO = HERE.parents[6]
sys.path.insert(0, str(HERE.parent))
sys.path.insert(0, str(REPO / "lib/phy/upper/signal_processors/channel_estimator/metal/ai_train"))

import depth4_ldpc as D  # noqa: E402
import nr_ldpc as NL  # noqa: E402

BG1_NPZ = REPO / "doc_chinese/depth4_lpdc_ai/work_tmp/m1/bg1_matrices.npz"


def _graph(z: int) -> D.BaseGraph:
    data = np.load(BG1_NPZ)
    set_index = int(data["lsindex"][z])
    if set_index == 255:
        raise ValueError(f"Z={z} has no lifting set")
    return D.load_base_graph_npz(BG1_NPZ, set_index)


def _trials(z: int, sigma: float, count: int, rng: np.random.Generator):
    """One paired batch: the same codewords and noise for every (G, D)."""
    u = rng.integers(0, 2, size=(count, 22 * z), dtype=np.uint8)
    codewords = np.stack([NL.ldpc_encode(1, z, row).reshape(68, z) for row in u])
    llrs = np.where(codewords == 0, 1.0, -1.0) + rng.normal(scale=sigma, size=codewords.shape)
    return codewords, llrs


def run(z: int, sigmas, groups, rounds, trials: int, seed: int = 20261209):
    graph = _graph(z)
    rng = np.random.default_rng(seed)
    rows = []
    for sigma in sigmas:
        codewords, llrs = _trials(z, sigma, trials, rng)
        raw = np.stack([D.hard_bits(x) for x in llrs])
        init_bler = float(np.mean([graph.syndrome_weight(h) != 0 for h in raw]))
        init_ber = float(np.mean(raw != codewords))
        print(f"\nsigma={sigma:.2f}  initial: BLER={init_bler:.3f}  BER={init_ber:.4f}")
        print(f"{'G':>3} {'D':>3} {'BLER':>6} {'BER':>8} {'mean_syn':>9} {'ms/block':>9}")
        for g in groups:
            for d in rounds:
                t0 = time.perf_counter()
                fails = 0
                syn_sum = 0
                ber_sum = 0.0
                for cw, llr in zip(codewords, llrs):
                    out = D.grouped_layered(llr, graph, nof_groups=g, rounds=d, alpha=0.8, beta=0.0)
                    hard = D.hard_bits(out.soft)
                    syn = graph.syndrome_weight(hard)
                    fails += int(syn != 0)
                    syn_sum += syn
                    ber_sum += float(np.mean(hard != cw))
                elapsed = (time.perf_counter() - t0) * 1e3 / trials
                rows.append(
                    {
                        "sigma": sigma,
                        "G": g,
                        "D": d,
                        "bler": fails / trials,
                        "ber": ber_sum / trials,
                        "mean_syndrome": syn_sum / trials,
                        "ms_per_block": elapsed,
                        "init_bler": init_bler,
                        "init_ber": init_ber,
                    }
                )
                print(
                    f"{g:>3} {d:>3} {fails / trials:>6.3f} {ber_sum / trials:>8.4f} "
                    f"{syn_sum / trials:>9.2f} {elapsed:>9.2f}"
                )
    return rows


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--quick", action="store_true", help="50 trials, 3 sigmas, G in {1,4,8,46}, D in {4}")
    ap.add_argument("--z", type=int, default=96)
    ap.add_argument("--trials", type=int, default=200)
    ap.add_argument("--sigmas", default="0.85,1.0,1.15")
    ap.add_argument("--groups", default="1,2,4,8,16,46")
    ap.add_argument("--rounds", default="2,4,6,8")
    ap.add_argument("--out", default="")
    args = ap.parse_args()

    if args.quick:
        args.trials = 50
        args.sigmas = "0.95,1.05"
        args.groups = "1,4,8,46"
        args.rounds = "4,8"
    sigmas = [float(x) for x in args.sigmas.split(",")]
    groups = [int(x) for x in args.groups.split(",")]
    rounds = [int(x) for x in args.rounds.split(",")]
    rows = run(args.z, sigmas, groups, rounds, args.trials)
    if args.out:
        with open(args.out, "w", newline="") as f:
            writer = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
            writer.writeheader()
            writer.writerows(rows)
        print(f"\nwrote {args.out}")
    # The one-line answer P0 needs: does G<46 recover the flooding-to-layered gap, and at what cost?
    for sigma in sigmas:
        sel = [r for r in rows if r["sigma"] == sigma]
        best = min(sel, key=lambda r: (r["bler"], r["ber"]))
        flood = next((r for r in sel if r["G"] == 1), None)
        if flood:
            print(
                f"sigma={sigma:.2f}: best G={best['G']} D={best['D']} BLER={best['bler']:.3f} "
                f"(flooding BLER={flood['bler']:.3f})"
            )


if __name__ == "__main__":
    main()
