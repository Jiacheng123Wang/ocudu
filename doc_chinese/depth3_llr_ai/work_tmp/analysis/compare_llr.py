#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

"""Compare the pre-decode LLRs of two depth3 bundles on selected ruler units (pure python)."""
import glob, math, os, struct, subprocess, sys

BIN = os.path.expanduser("~/dev/ocudu/build/lib/phy/upper/channel_processors/metal/ul_chain_replay")
CORPUS = os.path.expanduser("~/ai_depth3/corpus/s2_amc_ping_1102a")
MODELS = {
    "A": os.path.expanduser("~/ai_depth3/gate_ai_models/bundles/CeB36_e120d/CeB36_e120d.mlmodelc"),
    "B": os.path.expanduser("~/ai_depth3/gate_ai_models/bundles/CeB36_s20261201_e120swa/CeB36_s20261201_e120swa.mlmodelc"),
}

def replay(model, unit, prefix):
    env = dict(os.environ, OCUDU_DEPTH3_FALLBACK="none", OCUDU_REPLAY_MODEL=model, OCUDU_UL_DUMP_LLR="1")
    subprocess.run([BIN, os.path.join(CORPUS, unit), "--out", prefix,
                    "--phy_pipeline", "npu", "--pusch_receiver_backend", "ai",
                    "--pusch_ldpc_decoder_type", "generic"],
                   capture_output=True, text=True, env=env)
    files = glob.glob(prefix + "*_llr.bin")
    if not files:
        raise FileNotFoundError(prefix + "*_llr.bin")
    return files[0]

def load_llr(path):
    data = open(path, "rb").read()
    out, off = [], 0
    while off + 4 <= len(data):
        (n,) = struct.unpack_from("<I", data, off)
        off += 4
        out.extend(struct.unpack_from(f"<{n}b", data, off))
        off += n
    return out

def stats(a, b):
    n = min(len(a), len(b)); a = a[:n]; b = b[:n]
    if n == 0: return None
    ma = sum(abs(x) for x in a) / n; mb = sum(abs(x) for x in b) / n
    sa = sum(1 for x in a if x > 0); sb = sum(1 for x in b if x > 0)
    # Pearson on raw ints
    ma_r = sum(a) / n; mb_r = sum(b) / n
    cov = sum((x - ma_r) * (y - mb_r) for x, y in zip(a, b)) / n
    va = sum((x - ma_r) ** 2 for x in a) / n; vb = sum((y - mb_r) ** 2 for y in b) / n
    r = cov / math.sqrt(va * vb) if va > 0 and vb > 0 else float("nan")
    sign = sum(1 for x, y in zip(a, b) if (x > 0) == (y > 0)) / n
    na = math.sqrt(sum(x * x for x in a)); nb = math.sqrt(sum(y * y for y in b))
    rel = math.sqrt(sum((x - y) ** 2 for x, y in zip(a, b))) / (na + 1e-9)
    return n, ma, mb, r, sign, rel

def main():
    rows = [l.split() for l in open(sys.argv[1]) if l.strip()]
    agg = {}
    print(f"{'unit':32s} {'class':6s} {'n':>6s} {'mean|A|':>7s} {'mean|B|':>7s} {'pearson':>8s} {'sign':>6s} {'rel_l2':>7s}")
    for unit, cls in rows:
        pa = replay(MODELS["A"], unit, f"/tmp/_llrA_{unit}")
        pb = replay(MODELS["B"], unit, f"/tmp/_llrB_{unit}")
        s = stats(load_llr(pa), load_llr(pb))
        if s is None:
            print(f"{unit:32s} {cls:6s}  empty"); continue
        n, ma, mb, r, sign, rel = s
        print(f"{unit:32s} {cls:6s} {n:6d} {ma:7.2f} {mb:7.2f} {r:8.4f} {sign:6.4f} {rel:7.3f}")
        agg.setdefault(cls, []).append((r, sign, rel))
        os.remove(pa); os.remove(pb)
    print("--- class means ---")
    for cls, v in agg.items():
        print(f"{cls:6s} n={len(v)}  pearson {sum(x[0] for x in v)/len(v):.4f}  sign {sum(x[1] for x in v)/len(v):.4f}  rel_l2 {sum(x[2] for x in v)/len(v):.3f}")

main()
