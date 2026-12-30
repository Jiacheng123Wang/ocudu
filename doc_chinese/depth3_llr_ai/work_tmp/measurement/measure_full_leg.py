#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

"""Run one full leg of the 1102a/1121x corpora against a depth3 CoreML bundle (local Mac).

usage: measure_full_leg.py <leg> <model.mlmodelc> <out.csv> [max_units]
  leg        corpus_s2_amc_ping_<leg>; corpus and units live in ~/ai_depth3/full_leg_measurement/
  out.csv    unit,status,bits   (same schema as the ruler and the 203 measurements)
"""
import os, re, subprocess, sys
B = os.path.expanduser("~/dev/ocudu/build/lib/phy/upper/channel_processors/metal/ul_chain_replay")
ROOT = os.path.expanduser("~/ai_depth3/full_leg_measurement")
leg, model, out_csv = sys.argv[1], os.path.expanduser(sys.argv[2]), sys.argv[3]
max_units = int(sys.argv[4]) if len(sys.argv) > 4 else 0
units = [l.strip() for l in open(f"{ROOT}/units/corpus_s2_amc_ping_{leg}_units.txt") if l.strip()]
if max_units: units = units[:max_units]
corpus = f"{ROOT}/corpus/corpus_s2_amc_ping_{leg}"
env = dict(os.environ); env["OCUDU_DEPTH3_FALLBACK"] = "none"; env["OCUDU_REPLAY_MODEL"] = model
out = open(out_csv, "w"); out.write("unit,status,bits\n")
ok = bits = 0
for n, u in enumerate(units, 1):
    p = subprocess.run([B, os.path.join(corpus, u[:-4] if u.endswith(".txt") else u), "--out", "/tmp/_ma",
                        "--phy_pipeline", "npu", "--pusch_receiver_backend", "ai",
                        "--pusch_ldpc_decoder_type", "generic"], env=env, capture_output=True, text=True)
    good = "crc=OK" in p.stdout
    m = re.search(r"tbs=(\d+)", p.stdout)
    b = int(m.group(1)) * 8 if (good and m) else 0
    out.write(f"{u},{'OK' if good else 'no'},{b}\n"); out.flush()
    ok += good; bits += b
    if n % 1000 == 0: print(f"  {leg}: {n}/{len(units)} OK={ok} bits={bits:,}", flush=True)
out.close()
print(f"FULLLEG {leg}: n={len(units)} OK={ok} bits={bits:,}", flush=True)
