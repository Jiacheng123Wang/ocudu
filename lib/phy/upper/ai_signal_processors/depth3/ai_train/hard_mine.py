#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""Assemble a hard-sample dump from a leg's cap-20 dump, its cap-200 standalone replay and its cap-200 chain replay.

WHAT COUNTS AS A CANDIDATE. Only the rows of index_ko.csv whose reason is `decode-failed`: those are first transmissions
(new_data=1, rv=0) that the cap-20 decode really ran and failed. `no-buffer` rows are retransmissions without an RV0 in
their soft buffer; they cannot decode on their own and they carry the same transport block as their chain, so they are
never candidates -- they exist to donate bits, not to be decoded.

FOUR OUTCOMES, and the iteration columns keep them apart afterwards:
  * has a HARQ chain, combined decode at cap 200 OK with iterations_max > 20  -> hard harq sample;
  * has a HARQ chain, combined decode at cap 200 OK with iterations_max <= 20 -> the cap-20 pass MISSED it (it decodes
    inside the cap), a legitimate harq sample for the mother set, not a hard one;
  * no chain, standalone decode at cap 200 OK with iterations_max > 20        -> hard self sample;
  * no chain, standalone decode at cap 200 OK with iterations_max <= 20      -> missed by the cap-20 pass as well;
  * neither decodes -> still KO, recorded in the new index_ko.csv.

Usage:
  hard_mine.py --dump <cap-20 dump> --ko-replay <cap-200 standalone dump> --chain-replay <chain_iters.csv from cap 200>
               --out <hard dump> [--cap 200]
"""
import argparse
import csv
import json
import os
import shutil
import time


def rows(path):
    if not path or not os.path.exists(path):
        return []
    with open(path, newline="") as fh:
        return list(csv.DictReader(fh))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dump", required=True, help="the leg's cap-20 dump (index.csv, index_ko.csv, chain_iters.csv)")
    ap.add_argument("--ko-replay", required=True, help="the cap-200 standalone replay of the KO units")
    ap.add_argument("--chain-replay", required=True, help="chain_iters.csv from the cap-200 chain replay")
    ap.add_argument("--out", required=True)
    ap.add_argument("--cap", type=int, default=200)
    ap.add_argument("--hard-only", action="store_true",
                    help="keep only rows with iterations_max > 20 in the built populations; the missed cap-20 rows are "
                         "still counted in the summary and the new index_ko.csv, they just do not enter the hard set")
    args = ap.parse_args()

    dump = args.dump
    index = {r["unit"]: r for r in rows(os.path.join(dump, "index.csv"))}
    chain20 = {r["unit"]: r for r in rows(os.path.join(dump, "chain_iters.csv")) if r.get("hop")}
    chain200 = {r["unit"]: r for r in rows(args.chain_replay) if r.get("hop")}
    replay = {r["unit"]: r for r in rows(os.path.join(args.ko_replay, "index.csv"))}

    def it_of(row):
        try:
            return int(row.get("iterations") or 0), int(row.get("iterations_max") or 0)
        except ValueError:
            return 0, 0

    candidates = [r for r in rows(os.path.join(dump, "index_ko.csv"))
                  if r.get("reason") == "decode-failed" and r.get("new_data") == "1"]
    os.makedirs(os.path.join(args.out, "tb"), exist_ok=True)
    selected, still = [], []
    for r in candidates:
        unit = r["unit"]
        chain = chain200.get(unit)
        chain_len = int(chain.get("chain_len") or 0) if chain else 0
        if chain and chain_len > 1 and chain.get("tb_written") == "yes":
            # WHO DECODED DECIDES THE LABEL. A chain whose first transmission is the hop that decoded needs no combining:
            # it is this reception's own decode (self), just one that only the larger cap reached.
            it, itm = it_of(chain)
            own = chain.get("decoded_unit") == unit
            label = "self" if own else "harq"
            hard = "hard" if itm > 20 else "missed"
            kind = f"{label}-{hard}"
            src = os.path.normpath(os.path.join(args.chain_replay, "..", "tb", unit + ".bits"))
            selected.append({"unit": unit, "kind": kind, "label": label, "donor": "" if own else chain.get("decoded_unit", ""),
                             "iterations": it, "iterations_max": itm, "src": src})
            continue
        rep = replay.get(unit)
        if rep is not None and rep.get("crc") == "OK":
            it, itm = it_of(rep)
            kind = "self-hard" if itm > 20 else "self-missed"
            src = os.path.join(args.ko_replay, "tb", unit + ".bits")
            selected.append({"unit": unit, "kind": kind, "label": "self", "donor": "",
                             "iterations": it, "iterations_max": itm, "src": src})
            continue
        still.append(r)

    # write the dump contract the builder reads
    cols = ["unit", "tb_bits", "crc", "sinr_db", "iterations", "iterations_max", "slot", "tbs_bytes"]
    def row_for(s, base):
        out = dict(base)
        out["unit"] = s["unit"]
        out["crc"] = "OK"
        out["iterations"] = str(s["iterations"])
        out["iterations_max"] = str(s["iterations_max"])
        out["tb_bits"] = str(os.path.getsize(s["src"]) * 8)
        out["tbs_bytes"] = str(os.path.getsize(s["src"]))
        return out

    written = 0
    with open(os.path.join(args.out, "index.csv"), "w", newline="") as fh:
        w = csv.writer(fh); w.writerow(cols)
        for s in selected:
            if args.hard_only and s["iterations_max"] <= 20:
                continue
            if not os.path.exists(s["src"]):
                s["kind"] = "missing-block"
                continue
            shutil.copyfile(s["src"], os.path.join(args.out, "tb", s["unit"] + ".bits"))
            base = index.get(s["unit"], {})
            row = row_for(s, base)
            w.writerow([row.get(c, "") for c in cols])
            written += 1
    with open(os.path.join(args.out, "units.txt"), "w") as fh:
        for s in selected:
            if os.path.exists(os.path.join(args.out, "tb", s["unit"] + ".bits")):
                fh.write(os.path.join(args.out, "captures", s["unit"] + ".txt") + "\n")
    with open(os.path.join(args.out, "index_self.csv"), "w", newline="") as fh:
        w = csv.writer(fh); w.writerow(cols + ["label_from", "donor"])
        for s in selected:
            if s["label"] != "self" or (args.hard_only and s["iterations_max"] <= 20):
                continue
            row = row_for(s, index.get(s["unit"], {}))
            w.writerow([row.get(c, "") for c in cols] + ["self", ""])
    with open(os.path.join(args.out, "index_harq_only.csv"), "w", newline="") as fh:
        w = csv.writer(fh); w.writerow(cols + ["label_from", "donor"])
        for s in selected:
            if s["label"] != "harq" or (args.hard_only and s["iterations_max"] <= 20):
                continue
            row = row_for(s, index.get(s["unit"], {}))
            w.writerow([row.get(c, "") for c in cols] + ["harq", s["donor"]])
    with open(os.path.join(args.out, "index_ko.csv"), "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=list(candidates[0].keys()) if candidates else ["unit", "reason"])
        w.writeheader()
        for r in still:
            w.writerow(r)

    counts = {}
    for s in selected:
        counts[s["kind"]] = counts.get(s["kind"], 0) + 1
    # THE PARTITIONS MUST LOOK NEWER THAN index.csv. build_mother_set.sh re-runs the labeller when they are not
    # (`-nt`), and a relabelled hard dump loses its harq rows: they carry crc=OK, so the labeller classes them as self.
    # Stamping the partitions after everything else is what makes the build reuse our labels.
    now = time.time()
    for name in ("index_self.csv", "index_harq_only.csv", "index_ko.csv"):
        os.utime(os.path.join(args.out, name), (now, now))
    os.utime(os.path.join(args.out, "index.csv"), (now - 5, now - 5))

    summary = {"candidates": len(candidates), "written": written, "kinds": counts, "still_ko": len(still),
               "cap": args.cap}
    with open(os.path.join(args.out, "dump_meta.txt"), "w") as fh:
        for k, v in ("units", written), ("crc_ok", written), ("candidates", len(candidates)), ("still_ko", len(still)):
            fh.write(f"{k}={v}\n")
        fh.write(f"ldpc_iterations={args.cap}\n")
    print(json.dumps(summary, indent=1))


if __name__ == "__main__":
    main()
