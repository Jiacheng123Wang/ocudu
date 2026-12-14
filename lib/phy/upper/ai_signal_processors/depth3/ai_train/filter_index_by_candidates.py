#!/usr/bin/env python3
"""Narrow a leg's index.csv to the HARQ processes that the KO candidates belong to.

WHY. The cap-200 chain replay is the slow half of hard recovery (minutes per leg), and it replays every chain. Only the
chains that contain a decode-failed candidate can produce a hard sample, and a chain is identified by (rnti, harq_id) of
its PDU sidecars, so filtering the index down to the candidates' processes cuts the replay to a few percent of the chains
while keeping every chain it touches intact (all members of a process are kept, not just the candidate).

Usage:
  filter_index_by_candidates.py --index <dump/index.csv> --corpus <capture leg dir> --candidates <dump/index_ko.csv>
                                --out <filtered index.csv> [--jobs 16]
"""
import argparse
import concurrent.futures
import csv
import os
import sys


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
    return fields


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--index", required=True)
    ap.add_argument("--corpus", required=True, help="the capture leg directory (PDU sidecars)")
    ap.add_argument("--candidates", required=True, help="index_ko.csv of the dump")
    ap.add_argument("--out", required=True)
    ap.add_argument("--jobs", type=int, default=16)
    args = ap.parse_args()

    cands = [r for r in csv.DictReader(open(args.candidates))
             if r.get("reason") == "decode-failed" and r.get("new_data") == "1"]
    cnames = [r["unit"] for r in cands]
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        pdus = list(pool.map(lambda n: read_pdu(os.path.join(args.corpus, n + ".txt")), cnames))
    procs = {(p["rnti"], p["harq_id"]) for p in pdus if p and "rnti" in p and "harq_id" in p}

    rows = list(csv.DictReader(open(args.index)))
    names = [r["unit"] for r in rows]
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        all_pdus = list(pool.map(lambda n: read_pdu(os.path.join(args.corpus, n + ".txt")), names))
    keep = [r for r, p in zip(rows, all_pdus)
            if p and (p.get("rnti"), p.get("harq_id")) in procs]
    with open(args.out, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=list(rows[0].keys()) if rows else ["unit"])
        w.writeheader()
        w.writerows(keep)
    print(f"candidates {len(cnames)} -> {len(procs)} HARQ process(es); index rows {len(rows)} -> {len(keep)}")


if __name__ == "__main__":
    main()
