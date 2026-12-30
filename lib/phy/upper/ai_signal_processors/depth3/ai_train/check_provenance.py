#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""Second gate before a mother set is built: every harq row must trace to a CRC-OK decode.

WHY. The first gate is inside harq_backfill.py, which now refuses to emit a harq label without a CRC-OK source (the
member's own decode, the chain replay's decoded hop, or a live block whose bit size proves it is the same transport
block). That gate can be bypassed by a dump labelled with an older tree, and a builder that trusts index_harq_only.csv
cannot tell a borrowed label from a real one. A training set whose labels are wrong is worse than a smaller one, so the
build refuses to start when a row fails this check.

CHECKS, per row of index_harq_only.csv (the harq population the build reads):
  1. provenance: the unit decoded on its own (index.csv crc=OK), or its chain replay decoded a hop (chain_iters.csv,
     tb_written=yes), or -- with --live-tb -- the live block has the row's tbs size.
  2. size: when the row carries both a tbs and a block, tb_bits == tbs_bytes*8. A block of another transport block
     passes every shape check and would teach the model the wrong bits; leg 1213b had two such rows (4992 bits for a
     528-byte tbs, 2280 for 301) before the labeller was fixed.
  3. presence: the block file the build will read exists under <dump>/tb/<unit>.bits.
Self rows are only checked for size and presence: their label IS their own CRC-OK decode.

Usage:
  check_provenance.py --dump <dump dir> [--live-tb <leg>/tb_live] [--quiet]
Exit code is 0 only when every row passes; violations are printed one per line.
"""
import argparse
import csv
import os
import sys


def rows(path):
    if not os.path.exists(path):
        return []
    with open(path, newline="") as fh:
        return list(csv.DictReader(fh))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dump", required=True, help="the dump directory the build reads (index*.csv, chain_iters.csv, tb/)")
    ap.add_argument("--live-tb", default="", help="the leg's tb_live, to verify a label borrowed from the live dump")
    ap.add_argument("--quiet", action="store_true")
    ap.add_argument("--drop-unproven", action="store_true",
                    help="instead of refusing the leg, rewrite index_harq_only.csv / index_self.csv without the rows that "
                         "fail the checks (originals kept as *.pre_gate). For rebuilding an old dump whose labels were "
                         "written under the old rules: the unprovable rows are dropped, the rest is built.")
    args = ap.parse_args()

    dump = args.dump
    index = {r["unit"]: r for r in rows(os.path.join(dump, "index.csv"))}
    labelled = {r["unit"]: r for r in rows(os.path.join(dump, "index_harq.csv"))}
    chains = rows(os.path.join(dump, "chain_iters.csv"))
    decoded_by_chain = {}
    for r in chains:
        if r.get("tb_written") != "yes":
            continue
        try:
            if int(r.get("iterations_max") or 0) <= 0:
                continue
        except ValueError:
            continue
        decoded_by_chain[r["unit"]] = r.get("decoded_unit", "")
        if r.get("decoded_unit"):
            decoded_by_chain.setdefault(r["decoded_unit"], r["decoded_unit"])

    live_bits = {}
    if args.live_tb:
        meta = os.path.join(args.live_tb, "dd_meta.csv")
        if os.path.exists(meta):
            for line in open(meta, errors="ignore"):
                parts = line.strip().split(",")
                if len(parts) < 6:
                    continue
                try:
                    idx, tb_bits, frame, slot = int(parts[0]), int(parts[2]), int(parts[4]), int(parts[5])
                except ValueError:
                    continue
                path = os.path.join(args.live_tb, f"tb_{idx:08d}_tbs{tb_bits}.bits")
                live_bits[(frame, slot)] = (path, tb_bits)

    def key(name):
        try:
            _, frame, slot = name.split("_")[:3]
            return (int(frame), int(slot))
        except ValueError:
            return None

    bad_prov, bad_size, bad_file, n = [], [], [], 0
    for r in rows(os.path.join(dump, "index_harq_only.csv")):
        n += 1
        unit = r["unit"]
        own = index.get(unit, {})
        tbs = r.get("tbs_bytes") or ""
        tb = r.get("tb_bits") or ""
        path = os.path.join(dump, "tb", unit + ".bits")

        # THE DONOR CARRIES THE LABEL, so the donor is what must be traceable, not the head. A harq row's block was
        # copied from the hop that decoded; index_harq.csv records which one.
        donor = (labelled.get(unit) or {}).get("donor") or ""
        provenance = own.get("crc") == "OK"
        if not provenance and donor and index.get(donor, {}).get("crc") == "OK":
            provenance = True
        if not provenance and (unit in decoded_by_chain or donor in decoded_by_chain):
            provenance = True
        if not provenance and args.live_tb and tbs:
            for who in (unit, donor):
                if not who:
                    continue
                row_live = live_bits.get(key(who))
                if row_live and os.path.exists(row_live[0]) and row_live[1] == int(tbs) * 8:
                    provenance = True
                    break
        if not provenance:
            bad_prov.append((unit, own.get("crc", "?"), tbs))

        if tbs and tb and int(tb) != int(tbs) * 8:
            bad_size.append((unit, tb, tbs))
        if not os.path.exists(path):
            bad_file.append(unit)

    # SELF ROWS ARE CHECKED TOO. Their label is their own CRC-OK decode, but the block must still be this transmission's
    # transport block: the size must agree with the index tbs, the file must exist, and when the live dump has a block at
    # the same (frame, slot) the bytes must match. An offline re-decode that converges to another codeword passes CRC
    # and is invisible to every shape check.
    n_self = 0
    bad_self = []
    for r in rows(os.path.join(dump, "index_self.csv")):
        n_self += 1
        unit = r["unit"]
        tbs = r.get("tbs_bytes") or ""
        tb = r.get("tb_bits") or ""
        path = os.path.join(dump, "tb", unit + ".bits")
        if tbs and tb and int(tb) != int(tbs) * 8:
            bad_self.append((unit, f"size: {tb} bits vs tbs {tbs} bytes"))
            continue
        if not os.path.exists(path):
            bad_self.append((unit, "missing block"))
            continue
        if args.live_tb:
            row_live = live_bits.get(key(unit))
            if row_live and os.path.exists(row_live[0]):
                try:
                    if open(path, "rb").read() != open(row_live[0], "rb").read():
                        bad_self.append((unit, "block differs from the live dump"))
                except OSError:
                    bad_self.append((unit, "block unreadable"))

    failures = len(bad_prov) + len(bad_size) + len(bad_file) + len(bad_self)

    if args.drop_unproven:
        # DROP, DO NOT REFUSE. Rebuilding a corpus whose dumps predate the CRC-OK provenance rules is a legitimate
        # operation; the unprovable rows are exactly the ones that must not become training targets, so the leg is
        # rebuilt from the rows that pass. Originals are kept once as *.pre_gate so the drop is auditable.
        drop_harq = {u for u, _c, _t in bad_prov} | {u for u, _b, _t in bad_size} | set(bad_file)
        drop_self = {u for u, _w in bad_self}
        dropped = {}
        for name, drop in (("index_harq_only.csv", drop_harq), ("index_self.csv", drop_self)):
            path = os.path.join(dump, name)
            if not drop or not os.path.exists(path):
                dropped[name] = 0
                continue
            keep = [r for r in rows(path) if r["unit"] not in drop]
            backup = path + ".pre_gate"
            if not os.path.exists(backup):
                os.replace(path, backup)
            else:
                os.remove(path)
            with open(path, "w", newline="") as fh:
                writer = csv.DictWriter(fh, fieldnames=list(rows(backup)[0].keys()) if rows(backup) else
                                        ["unit", "tb_bits", "crc", "sinr_db", "iterations", "iterations_max", "slot",
                                         "tbs_bytes", "label_from", "donor"])
                writer.writeheader()
                writer.writerows(keep)
            dropped[name] = len(drop)
        print(f"dropped {dropped.get('index_harq_only.csv', 0)} harq row(s) and "
              f"{dropped.get('index_self.csv', 0)} self row(s) from {dump} (originals: *.pre_gate)")
        return 0
    if not args.quiet or failures:
        print(f"provenance gate: {n} harq row(s)  provenance_bad={len(bad_prov)}  size_bad={len(bad_size)}  "
              f"missing_block={len(bad_file)}  |  {n_self} self row(s)  self_bad={len(bad_self)}")
        for unit, why in bad_self[:8]:
            print(f"  {unit}: {why}")
        for unit, crc, tbs in bad_prov[:8]:
            print(f"  {unit}: no CRC-OK source (own crc={crc}, tbs={tbs!r})")
        for unit, tb, tbs in bad_size[:8]:
            print(f"  {unit}: block is {tb} bits but the index tbs is {tbs} bytes ({int(tbs) * 8} bits)")
        for unit in bad_file[:8]:
            print(f"  {unit}: no block at tb/{unit}.bits")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
