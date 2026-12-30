#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""M2: replay a capture subset through the depth-4 decode seam.

The seam runs inside the PUSCH codeblock decoder; the replay binary runs the whole PHY chain. Eligible
units are filtered by the index (TBS 261/262) and the sidecar (BG1, rv=0, new_data=1); the decoder's own
gate re-checks the exact geometry (Z=96, full_length=6336, E<=N_cb, Nref, CRC16/24A). The model is
enabled by OCUDU_DEPTH4_MODEL; the D=8 model is the one that decodes the rate-matched captures (D=4
fails the CRC on them; see the M2 runbook).

The script is serial on purpose: two replays at once produced -36 dB SINR artifacts in the depth-3
measurements, and the same applies here.
"""
from __future__ import annotations

import argparse
import csv
import os
import re
import subprocess
import sys
import time
from pathlib import Path

THIS = Path(__file__).resolve()
REPO = THIS.parents[6]
DEFAULT_BINARY = REPO / "build/lib/phy/upper/channel_processors/ul_chain_replay_cpu"

RESULT_RE = re.compile(r"\[0\] tbs=(\d+).*?crc=(\w+)")
GATE_RE = re.compile(r"depth4 gate: (.*)")
HELPER_RE = re.compile(r"depth4 helper: nof_bits=(\d+) filler=(\d+) significant=(\d+) ones=(\d+) crc=(\d)")


def sidecar(path: Path) -> dict:
    values = {}
    with open(path) as f:
        for line in f:
            if "=" in line:
                key, value = line.strip().split("=", 1)
                values[key] = value
    return values


def eligible(row: dict, meta: dict, all_units: bool) -> bool:
    if not all_units:
        if row.get("tbs_bytes", "").strip() not in ("261", "262"):
            return False
        if meta.get("ldpc_base_graph") != "1":
            return False
        if meta.get("rv") != "0" or meta.get("new_data") != "1":
            return False
    return True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--corpus", required=True)
    ap.add_argument("--index", required=True, help="index.csv with unit,tbs_bytes,crc")
    ap.add_argument("--model", required=True, help=".mlmodelc of the depth-4 decode model")
    ap.add_argument("--binary", default=str(DEFAULT_BINARY))
    ap.add_argument("--out", required=True, help="output CSV")
    ap.add_argument("--tmp", default="/tmp/m2_depth4")
    ap.add_argument("--limit", type=int, default=0)
    ap.add_argument("--all-units", action="store_true", help="run every unit, let the decoder gate decide")
    args = ap.parse_args()

    corpus = Path(args.corpus)
    rows = list(csv.DictReader(open(args.index)))
    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp = Path(args.tmp)
    tmp.mkdir(parents=True, exist_ok=True)

    env = os.environ.copy()
    env["OCUDU_DEPTH4_MODEL"] = str(Path(args.model).resolve())
    env["OCUDU_DEPTH4_COMPUTE_UNITS"] = env.get("OCUDU_DEPTH4_COMPUTE_UNITS", "all")
    env["OCUDU_DEPTH4_STARTUP_GRACE_S"] = "0"
    env["OCUDU_DEPTH4_DEBUG"] = "1"
    env["OMP_NUM_THREADS"] = "1"

    written = 0
    summary = {"eligible": 0, "gate": 0, "model_ok": 0, "fallback": 0, "replay_ok": 0, "bits": 0}
    with open(out_path, "w", newline="") as f:
        writer = csv.writer(f)
        writer.writerow(
            ["unit", "rc", "status", "replay_crc", "tbs_bytes", "tbs_bits", "gate", "model_crc", "wall_s"]
        )
        for row in rows:
            unit = row.get("unit", "").strip()
            if not unit:
                continue
            meta_path = corpus / f"{unit}.txt"
            if not meta_path.exists():
                continue
            meta = sidecar(meta_path)
            if not eligible(row, meta, args.all_units):
                continue
            summary["eligible"] += 1
            if args.limit and written >= args.limit:
                break
            run_dir = tmp / unit
            run_dir.mkdir(parents=True, exist_ok=True)
            t0 = time.perf_counter()
            proc = subprocess.run(
                [args.binary, str(corpus / unit), "--phy_pipeline", "cpu", "--pusch_receiver_backend", "classic",
                 "--out", str(run_dir / "cap")],
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                timeout=300,
            )
            wall = time.perf_counter() - t0
            stdout, stderr = proc.stdout, proc.stderr
            result = RESULT_RE.search(stdout)
            tbs = int(result.group(1)) if result else int(row.get("tbs_bytes") or 0)
            replay_crc = result.group(2) if result else "NO_RESULT"
            gate = GATE_RE.search(stderr)
            gate_text = gate.group(1) if gate else ""
            helper = HELPER_RE.search(stderr)
            model_crc = helper.group(5) if helper else ""
            if gate:
                summary["gate"] += 1
            if model_crc == "1":
                summary["model_ok"] += 1
            elif model_crc == "0":
                summary["fallback"] += 1
            if replay_crc == "OK":
                summary["replay_ok"] += 1
                summary["bits"] += tbs * 8
            writer.writerow([unit, proc.returncode, "OK" if proc.returncode == 0 else "FAIL", replay_crc, tbs,
                             tbs * 8, gate_text, model_crc, f"{wall:.3f}"])
            written += 1
            print(f"{unit}: rc={proc.returncode} replay_crc={replay_crc} model_crc={model_crc or '-'} "
                  f"gate={'yes' if gate else 'no'} wall={wall:.2f}s")

    print(f"SUMMARY {summary} -> {out_path}")


if __name__ == "__main__":
    main()
