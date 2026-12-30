#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""Apply the air HARQ rule to a cap-200 dump: a first transmission that needed more than the air cap to decode, but has
retransmissions, is a HARQ sample, not a self sample.

WHY. The gNB decodes with OCUDU_HELENA's air cap (6 iterations by default) and schedules a retransmission whenever the
block does not decode within it. A dump taken at cap 200 decodes such a first transmission on its own (say in 45
iterations) and labels it self-hard -- but in the air the same block was decoded by COMBINING it with the retransmission,
usually in a few iterations. Labelling it self-hard both misstates the difficulty and leaves the retransmission unused.

THE RULE, as decided on 2026-12-16:
  * own decode <= air cap                     -> self (the gNB never needed a retransmission);
  * own decode > air cap, no retransmission   -> self-hard (rare: the gNB had no retransmission for it);
  * own decode > air cap AND retransmissions  -> harq: the chain replay at the air cap decides easy (<= 6 iterations,
    harq-easy) from hard (> 6, harq-hard, iterations taken from the cap-200 chain replay or, if that does not decode, the
    own decode's counts).

Usage:
  prefer_harq.py --dump <dump> --corpus <capture leg> --binary <ul_chain_replay_cpu> [--air-cap 6] [--jobs 12]
"""
import argparse
import csv
import os
import shutil
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import harq_backfill as hb  # noqa: E402


def rows(path):
    with open(path, newline="") as fh:
        return list(csv.DictReader(fh))


def write_rows(path, fieldnames, data):
    with open(path, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=fieldnames)
        w.writeheader()
        w.writerows(data)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dump", required=True)
    ap.add_argument("--corpus", required=True)
    ap.add_argument("--binary", required=True)
    ap.add_argument("--air-cap", type=int, default=int(os.environ.get("AIR_LDPC_CAP", "6")))
    ap.add_argument("--cap", type=int, default=int(os.environ.get("OCUDU_REPLAY_DEC_ITERATIONS", "200")))
    ap.add_argument("--jobs", type=int, default=12)
    ap.add_argument("--work", default="")
    args = ap.parse_args()

    dump = args.dump
    index = rows(os.path.join(dump, "index.csv"))
    self_rows = rows(os.path.join(dump, "index_self.csv"))
    harq_rows = rows(os.path.join(dump, "index_harq_only.csv"))
    units = hb.load_units(index, args.corpus)
    chains = hb.build_chains(units)

    self_itm = {r["unit"]: int(r["iterations_max"]) for r in self_rows if (r.get("iterations_max") or "").isdigit()}
    chain_of = {}
    for ch in chains:
        if len(ch) < 2:
            continue
        first = ch[0][1]
        if units[first]["new_data"] != "1":
            continue
        if first in self_itm and self_itm[first] > args.air_cap:
            chain_of[first] = [n for _, n in ch]
    print(f"self rows above the air cap {args.air_cap} with a retransmission chain: {len(chain_of)}")
    if not chain_of:
        return 0

    work = args.work or tempfile.mkdtemp(prefix="prefer_harq_")
    os.makedirs(work, exist_ok=True)
    members = {n for names in chain_of.values() for n in names}
    write_rows(os.path.join(work, "index_hard.csv"), list(index[0].keys()),
               [r for r in index if r["unit"] in members])

    def replay(cap, tag):
        out_csv = os.path.join(work, f"chain_{tag}.csv")
        out_tb = os.path.join(work, f"tb_{tag}")
        env = dict(os.environ, OCUDU_REPLAY_DEC_ITERATIONS=str(cap))
        subprocess.run([sys.executable, os.path.join(HERE, "dump_harq_chains.py"), "--leg", args.corpus,
                        "--index", os.path.join(work, "index_hard.csv"), "--out", out_csv, "--tb-out", out_tb,
                        "--jobs", str(args.jobs), "--binary", args.binary, "--include-ok-heads"],
                       check=False, env=env)
        return {r["unit"]: r for r in rows(out_csv)} if os.path.exists(out_csv) else {}

    air = replay(args.air_cap, "air")
    hard = replay(args.cap, "hard")

    promoted = []
    idx_by_unit = {r["unit"]: r for r in index}
    for r in self_rows:
        u = r["unit"]
        if u not in chain_of:
            continue
        a = air.get(u)
        h = hard.get(u)
        chosen, tag, tbdir = None, "", ""
        if a and a.get("tb_written") == "yes":
            chosen, tag, tbdir = a, "harq-easy", os.path.join(work, "tb_air")
        elif h and h.get("tb_written") == "yes":
            chosen, tag, tbdir = h, "harq-hard", os.path.join(work, "tb_hard")
        if chosen is None:
            continue
        block = os.path.join(tbdir, u + ".bits")
        tbs = (r.get("tbs_bytes") or "")
        if not os.path.exists(block) or (tbs and os.path.getsize(block) * 8 != int(tbs) * 8):
            continue
        shutil.copyfile(block, os.path.join(dump, "tb", u + ".bits"))
        row = dict(r)
        row.update({"tb_bits": str(os.path.getsize(block) * 8),
                    "iterations": chosen.get("iterations", ""),
                    "iterations_max": chosen.get("iterations_max", ""),
                    "label_from": "harq", "donor": chosen.get("decoded_unit", "")})
        promoted.append((row, tag))

    # drop the promoted rows from self and append them to harq_only
    promoted_units = {row["unit"] for row, _ in promoted}
    new_self = [r for r in self_rows if r["unit"] not in promoted_units]
    cols_self = list(self_rows[0].keys())
    write_rows(os.path.join(dump, "index_self.csv"), cols_self, new_self)
    cols_harq = list(harq_rows[0].keys()) if harq_rows else cols_self + ["label_from", "donor"]
    merged = harq_rows + [p[0] for p in promoted]
    write_rows(os.path.join(dump, "index_harq_only.csv"), cols_harq, merged)

    import time
    now = time.time()
    for name in ("index_self.csv", "index_harq_only.csv", "index_ko.csv"):
        os.utime(os.path.join(dump, name), (now, now))
    os.utime(os.path.join(dump, "index.csv"), (now - 5, now - 5))

    from collections import Counter
    print("promoted to harq:", dict(Counter(tag for _, tag in promoted)), "| kept self:", len(new_self))
    with open(os.path.join(dump, "prefer_harq_meta.txt"), "w") as fh:
        fh.write(f"air_cap={args.air_cap}\ncap={args.cap}\npromoted_easy={sum(1 for _, t in promoted if t == 'harq-easy')}\n"
                 f"promoted_hard={sum(1 for _, t in promoted if t == 'harq-hard')}\nkept_self={len(new_self)}\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
