#!/usr/bin/env bash

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

# Hard-sample batch: run the per-leg recovery flow over a list of legs and collect the recovered samples into one file per
# population. Stages are serial per leg; within a stage the jobs flag bounds the parallelism (6 CPUs / 12 threads on the
# 8-core host leaves two cores for training).
#
# Usage: hard_batch.sh <corpus-tarballs-dir> <tb-tarballs-dir> <leg-list> <work-root> <parts-dir> <log-csv>
#   e.g. hard_batch.sh /mnt/corpus/w2_corpus_tarballs /mnt/corpus/w2_tb_tarballs legs_w2_10.txt \
#                       $HOME/work/ai_phy_train/data/build_datasets/hard_work /tmp/hard_parts ~/hard_recovery.csv
set -uo pipefail
AI=$HOME/ocudu/lib/phy/upper/ai_signal_processors/depth3/ai_train
PY=${PY:-$HOME/work/ai_phy_train/.venv/bin/python}
BIN=$HOME/ocudu/build/lib/phy/upper/channel_processors/ul_chain_replay_cpu
CORPUS_TARS=$1; TB_TARS=$2; LEGLIST=$3; WORK=$4; PARTS=$5; CSV=$6
JOBS=${JOBS:-12}
NICE=${NICE:-10}
CAP=${CAP:-200}
mkdir -p "$WORK" "$PARTS"
[ -f "$CSV" ] || echo "leg,candidates,hard_self,hard_harq,missed_self,missed_harq,still_ko,build_ok" > "$CSV"
for leg in $(grep . "$LEGLIST" | sort); do
  if [ -f "$CSV" ] && grep -q "^$leg," "$CSV"; then
    echo "[$(date +%H:%M:%S)] === $leg (already in $CSV, skipped)"
    continue
  fi
  echo "[$(date +%H:%M:%S)] === $leg"
  w=$WORK/$leg
  rm -rf "$w"; mkdir -p "$w/cap" "$w/dump"
  tar -xzf "$CORPUS_TARS/$leg.tar.gz" -C "$w/cap" 2>/dev/null || { echo "  capture unpack failed"; rm -rf "$w"; continue; }
  tar -xzf "$TB_TARS/tb_$leg.tar.gz" -C "$w/dump" --strip-components=1 2>/dev/null || { echo "  dump unpack failed"; rm -rf "$w"; continue; }
  capdir=$w/cap/$leg

  # candidates: decode-failed RV0 rows only
  stage=$w/stage; mkdir -p "$stage"
  while IFS= read -r line; do
    line=${line%$'\r'}
    case "$line" in unit,*) continue;; esac
    u=${line%%,*}; reason=${line##*,}
    [ "$reason" = "decode-failed" ] || continue
    for suf in .txt .bin _h.bin _ce.txt; do
      [ -e "$capdir/$u$suf" ] && { cp -p "$capdir/$u$suf" "$stage/" 2>/dev/null || ln -sf "$capdir/$u$suf" "$stage/"; }
    done
  done < "$w/dump/index_ko.csv"
  n=$(find "$stage" -maxdepth 1 -name '*.txt' ! -name '*_ce.txt' | wc -l | tr -d ' ')
  echo "  candidates: $n"

  if [ "$n" -gt 0 ]; then
    OCUDU_REPLAY_DEC_ITERATIONS=$CAP nice -n "$NICE" bash "$AI/dump_tb.sh" --stage units --corpus "$w/stage" \
      --out "$w/korep" --jobs "$JOBS" --binary "$BIN" "$stage" > "$w/korep.log" 2>&1
  fi
  mkdir -p "$w/chains/tb_$leg/tb"
  # ONLY THE CANDIDATES' HARQ PROCESSES. The cap-200 chain replay is the slow half of the leg, and a chain can only yield a
  # hard sample if it contains a decode-failed candidate. Filtering the index to those (rnti, harq) processes keeps every
  # chain intact and replays a few percent of them.
  "$PY" "$AI/filter_index_by_candidates.py" --index "$w/dump/index.csv" --corpus "$capdir" \
    --candidates "$w/dump/index_ko.csv" --out "$w/index_filt.csv" > "$w/filter.log" 2>&1 || cp "$w/dump/index.csv" "$w/index_filt.csv"
  cat "$w/filter.log" | sed 's/^/  /'
  OCUDU_REPLAY_DEC_ITERATIONS=$CAP nice -n "$NICE" "$PY" "$AI/dump_harq_chains.py" --leg "$capdir" --index "$w/index_filt.csv" \
    --out "$w/chains/tb_$leg/chain_iters.csv" --tb-out "$w/chains/tb_$leg/tb" --jobs "$JOBS" --binary "$BIN" \
    --live-tb "$capdir/tb_live" > "$w/chains.log" 2>&1

  # the builder reads <dump root>/tb_<leg>, so the assembled dump lives at that path
  "$PY" "$AI/hard_mine.py" --dump "$w/dump" --ko-replay "$w/korep" --chain-replay "$w/chains/tb_$leg/chain_iters.csv" \
    --out "$w/hard/tb_$leg" --cap "$CAP" --hard-only > "$w/mine.log" 2>&1
  summary=$(cat "$w/mine.log" 2>/dev/null | tr -d '\n' | sed 's/  */ /g')
  echo "  $summary"
  hs=$(printf "%s" "$summary" | sed -n 's/.*"self-hard": \([0-9]*\).*/\1/p'); hs=${hs:-0}
  hh=$(printf "%s" "$summary" | sed -n 's/.*"harq-hard": \([0-9]*\).*/\1/p'); hh=${hh:-0}
  ms=$(printf "%s" "$summary" | sed -n 's/.*"self-missed": \([0-9]*\).*/\1/p'); ms=${ms:-0}
  mh=$(printf "%s" "$summary" | sed -n 's/.*"harq-missed": \([0-9]*\).*/\1/p'); mh=${mh:-0}
  sk=$(printf "%s" "$summary" | sed -n 's/.*"still_ko": \([0-9]*\).*/\1/p'); sk=${sk:-0}
  build_ok=0
  if [ "$(($(wc -l < "$w/hard/tb_$leg/index.csv" 2>/dev/null) - 1))" -gt 0 ]; then
    # units.txt points at the unpacked capture, which is deleted after the build
    : > "$w/hard/tb_$leg/units.txt"
    tail -n +2 "$w/hard/tb_$leg/index.csv" | cut -d, -f1 | while read -r u; do echo "$capdir/$u.txt" >> "$w/hard/tb_$leg/units.txt"; done
    GATE_LOG="$w/gate.csv" KEEP_GATED=1 TRAIN=$HOME/ocudu DUMP_ROOT="$w/hard" CORPUS_ROOT="$w/cap" OUT="$w/out" PY=$PY \
      JOBS=$JOBS CHUNK=4000 REQUIRE_ITERATIONS=1 nice -n "$NICE" bash "$AI/build_mother_set.sh" "$leg" > "$w/build.log" 2>&1 && build_ok=1
    # the work dir is deleted at the end of the leg; keep the per-sample gate rejections for analysis
    mkdir -p "$HOME/hard_gate_logs"
    [ -f "$w/gate.csv" ] && cat "$w/gate.csv" >> "$HOME/hard_gate_logs/gate_${leg}.csv"
    grep -E "total built|provenance gate|FAILED" "$w/build.log" | tail -2 | sed 's/^/  /'
    for f in "$w/out"/*.npz; do [ -e "$f" ] && cp -f "$f" "$PARTS/"; done
  fi
  echo "$leg,$n,$hs,$hh,$ms,$mh,$sk,$build_ok" >> "$CSV"
  rm -rf "$w"
done
echo "[$(date +%H:%M:%S)] batch done: $CSV"
