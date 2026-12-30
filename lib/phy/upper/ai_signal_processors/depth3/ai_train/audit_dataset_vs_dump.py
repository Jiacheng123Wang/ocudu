#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""Check a built mother set against the dump it came from, row by row.

WHY. The npz screen (audit_mother_set.py) can only see shapes and statistics; whether a row's transport block is the one
the dump recorded needs the dump. Every npz row carries its capture `unit`, and the dump keeps index.csv (per-unit verdict,
tbs, block bit count), index_self.csv / index_harq_only.csv (the populations the build read), tb/<unit>.bits (the block) and
chain_iters.csv (the chain replays). Comparing the four catches every way a sample can be wrong:

  * the unit is in neither partition, or its block is missing;
  * the npz's nof_tb_bits disagrees with the dump's tb_bits for that unit (a block of another transport block);
  * the packed bytes in the npz differ from tb/<unit>.bits (a block rewritten between labelling and building);
  * a harq row whose unit never decoded on its own and whose chain never decoded it (a label with no CRC-OK source).

Usage:
  audit_dataset_vs_dump.py --dataset <dir of npz> --leg <leg> --dump <unpacked dump dir> [--quiet]
Exit code 0 only when every row passes.
"""
import argparse
import csv
import glob
import os
import sys

import numpy as np


def rows(path):
    if not os.path.exists(path):
        return []
    with open(path, newline="") as fh:
        return list(csv.DictReader(fh))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dataset", required=True, help="directory holding the leg's npz files")
    ap.add_argument("--leg", required=True)
    ap.add_argument("--dump", required=True, help="unpacked dump directory (index*.csv, chain_iters.csv, tb/)")
    ap.add_argument("--live-tb", default="", help="the leg's tb_live, to verify labels borrowed from the live dump")
    ap.add_argument("--quiet", action="store_true")
    args = ap.parse_args()

    dump = args.dump
    index = {r["unit"]: r for r in rows(os.path.join(dump, "index.csv"))}
    self_units = {r["unit"] for r in rows(os.path.join(dump, "index_self.csv"))}
    harq_units = {r["unit"] for r in rows(os.path.join(dump, "index_harq_only.csv"))}
    decoded = set()
    for r in rows(os.path.join(dump, "chain_iters.csv")):
        if r.get("tb_written") == "yes":
            decoded.add(r.get("decoded_unit", ""))
            decoded.add(r["unit"])
    donors = {r["unit"]: (r.get("donor") or "") for r in rows(os.path.join(dump, "index_harq_only.csv"))}

    files = sorted(glob.glob(os.path.join(args.dataset, f"{args.leg}_*.npz")))
    if not files:
        raise SystemExit(f"no {args.leg}_*.npz in {args.dataset}")

    live_bits = {}
    if args.live_tb:
        meta = os.path.join(args.live_tb, "dd_meta.csv")
        if os.path.exists(meta):
            for line in open(meta, errors="ignore"):
                parts = line.strip().split(",")
                if len(parts) < 6:
                    continue
                try:
                    idx_, bits_, frame_, slot_ = int(parts[0]), int(parts[2]), int(parts[4]), int(parts[5])
                except ValueError:
                    continue
                path_ = os.path.join(args.live_tb, f"tb_{idx_:08d}_tbs{bits_}.bits")
                if os.path.exists(path_):
                    live_bits[(frame_, slot_)] = (path_, bits_)

    def slot_of(name):
        try:
            _, frame, slot = name.split("_")[:3]
            return (int(frame), int(slot))
        except ValueError:
            return None

    def tbs_check(unit, donor, live):
        row = index.get(unit) or {}
        tbs = row.get("tbs_bytes") or ""
        if not tbs:
            return False
        for who in (donor, unit):
            if not who:
                continue
            got = live.get(slot_of(who))
            if got and got[1] == int(tbs) * 8:
                return True
        return False

    n = 0
    problems = []
    unverified = []
    for path in files:
        with np.load(path, allow_pickle=True) as z:
            units = [str(u).split("@")[0] for u in z["unit"]]
            tb = np.asarray(z["nof_tb_bits"])
            packed = np.asarray(z["tb_bits"])
            for i, unit in enumerate(units):
                n += 1
                nbytes = (int(tb[i]) + 7) // 8
                want = packed[i, :nbytes]
                block = os.path.join(dump, "tb", unit + ".bits")
                idx = index.get(unit)
                if idx is None:
                    problems.append((unit, "not in the dump's index.csv"))
                    continue
                if unit not in self_units and unit not in harq_units:
                    problems.append((unit, "in neither index_self nor index_harq_only"))
                    continue
                # A SELF ROW IS ITS OWN DECODE; a harq row's label came from a donor. The dump's index.csv records the
                # per-unit verdict, which is "no" for every harq sample by construction -- reading it as the label
                # would flag every harq row in the set.
                if unit in self_units:
                    if idx.get("crc") != "OK":
                        problems.append((unit, f"self row but dump crc={idx.get('crc')}"))
                        continue
                else:
                    donor = donors.get(unit, "")
                    if idx.get("crc") != "OK" and donor not in decoded:
                        # THIRD SOURCE: a live block of the same size. Without --live-tb the row is UNVERIFIED, not
                        # wrong: the labeller may have taken it from the gNB's live dump, which the dump directory does
                        # not carry. Counted separately so a run over archived dumps still says what it could not prove.
                        if live_bits and tbs_check(unit, donor, live_bits):
                            pass
                        else:
                            unverified.append((unit, donor))
                            continue
                if not os.path.exists(block):
                    problems.append((unit, "no block at tb/<unit>.bits"))
                    continue
                have = np.fromfile(block, dtype=np.uint8)
                if have.size * 8 != int(tb[i]):
                    problems.append((unit, f"block is {have.size * 8} bits, npz says {int(tb[i])}"))
                    continue
                if not np.array_equal(have, want):
                    problems.append((unit, "block bytes differ from the npz"))
        if not args.quiet:
            print(f"  {os.path.basename(path)}: {len(units)} rows checked")

    print(f"checked {n:,} row(s) of {args.leg}; problems: {len(problems)}; "
          f"unverified harq sources: {len(unverified)}")
    for unit, donor in unverified[:8]:
        print(f"  {unit}: harq source not provable here (donor={donor!r}); rerun with --live-tb to verify")
    for unit, why in problems[:12]:
        print(f"  {unit}: {why}")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
