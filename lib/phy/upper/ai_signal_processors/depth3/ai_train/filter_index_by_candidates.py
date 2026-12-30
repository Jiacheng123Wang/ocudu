#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""Keep only the HARQ chains that contain a decode-failed candidate, so the cap-200 chain replay touches a few percent of
the leg instead of all of it.

WHY. The chain replay is the slow half of hard recovery. A chain can only yield a hard sample if it contains a
decode-failed candidate, so the index can be reduced to those chains. Filtering by (rnti, harq_id) alone is not enough:
one process carries a new block every few slots, and the process filter kept 73% of a leg in practice. The chains are
reconstructed the same way dump_harq_chains.py reconstructs them (per (rnti, harq), split where new_data=1), the chains
without a candidate are dropped, and every member of a kept chain stays in the output so the replay sees it whole.

Usage:
  filter_index_by_candidates.py --index <dump/index.csv> --corpus <capture leg dir> --candidates <dump/index_ko.csv>
                                --out <filtered index.csv> [--jobs 16]
"""
import argparse
import collections
import concurrent.futures
import csv
import os


def read_pdu(path):
    fields = {}
    try:
        with open(path, errors="ignore") as fh:
            for line in fh:
                if "=" in line:
                    k, v = line.strip().split("=", 1)
                    fields[k] = v
    except OSError:
        return None
    if not all(k in fields for k in ("rnti", "harq_id", "slot")):
        return None
    try:
        fields["slot"] = int(fields["slot"])
    except ValueError:
        return None
    return fields


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--index", required=True)
    ap.add_argument("--corpus", required=True)
    ap.add_argument("--candidates", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--jobs", type=int, default=16)
    ap.add_argument("--window", type=int, default=0,
                    help="extra slots after each candidate to keep from the same HARQ process (0 = only the "
                         "reconstructed chain); a non-zero window is a safety net that costs replay time")
    args = ap.parse_args()

    cands = {r["unit"] for r in csv.DictReader(open(args.candidates))
             if r.get("reason") == "decode-failed" and r.get("new_data") == "1"}
    rows = list(csv.DictReader(open(args.index)))
    names = [r["unit"] for r in rows]
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        pdus = list(pool.map(lambda n: read_pdu(os.path.join(args.corpus, n + ".txt")), names))

    # ORDER EXACTLY AS harq_backfill.build_chains ORDERS. The chain tool orders by frame (frame*slots_per_frame +
    # slot%slots_per_frame), not by the raw system slot, which wraps at 20480 and aliases the order; and it takes the
    # frame/slot from the capture NAME, not from the PDU's grant slot (which trails the capture by ~78 slots). Sorting by
    # the PDU slot here split chains differently and lost 13 of the 71 samples a full replay recovered.
    def ord_of(name, pdu):
        try:
            _, frame, slot = name.split("_")[:3]
            frame_i, slot_i = int(frame), int(slot)
        except (ValueError, IndexError):
            return None
        slots_per_frame = 20 if str(pdu.get("scs_khz", "30")) == "30" else 10
        return frame_i * slots_per_frame + (slot_i % slots_per_frame)

    by_name = {}
    for r, p in zip(rows, pdus):
        if p is not None:
            by_name[r["unit"]] = p
    by_process = collections.defaultdict(list)
    for name, p in by_name.items():
        o = ord_of(name, p)
        if o is not None:
            by_process[(p["rnti"], p["harq_id"])].append((o, name))
    keep = set()
    chains = 0
    kept_chains = 0
    for members in by_process.values():
        members.sort()
        chain = []
        for slot, name in members:
            starts = by_name[name].get("new_data", "0") == "1"
            if starts and chain:
                chains += 1
                if any(n in cands for _, n in chain):
                    keep.update(n for _, n in chain)
                    kept_chains += 1
                chain = []
            chain.append((slot, name))
        if chain:
            chains += 1
            if any(n in cands for _, n in chain):
                keep.update(n for _, n in chain)
                kept_chains += 1

    # A CHAIN BEGINS AT THE CANDIDATE (new_data=1), so keeping only the reconstructed chain can miss a retransmission that
    # the reconstruction cut differently. Keep a slot window of the same process as well: everything from the candidate's
    # slot to 400 slots after it, which covers every realistic retransmission gap and keeps the replay small.
    window = args.window
    cand_slots = collections.defaultdict(list)
    for name in cands:
        p = by_name.get(name)
        if p is not None:
            cand_slots[(p["rnti"], p["harq_id"])].append(p["slot"])
    for (rnti, harq), slots in (cand_slots.items() if window > 0 else []):
        lo, hi = min(slots), max(slots) + window
        for slot, name in by_process.get((rnti, harq), []):
            if lo <= slot <= hi:
                keep.add(name)

    chosen = [r for r in rows if r["unit"] in keep]
    with open(args.out, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=list(rows[0].keys()) if rows else ["unit"])
        w.writeheader()
        w.writerows(chosen)
    print(f"candidates {len(cands)}; chains {chains}, kept {kept_chains}; index rows {len(rows)} -> {len(chosen)}")


if __name__ == "__main__":
    main()
