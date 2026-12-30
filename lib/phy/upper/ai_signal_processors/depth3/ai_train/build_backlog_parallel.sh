#!/bin/bash

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

# Build a backlog of legs CONCURRENTLY.
#
# The watcher builds one leg at a time, which is right when a leg has several (modulation,
# population) pairs -- those pairs run in parallel inside build_mother_set.sh. It is wrong for
# a backlog of single-pair legs: s2_mcs00_ping_1031a..h are QPSK-only with no harq, so each leg
# occupies one core and the machine sits 88% idle (2026-11-30 12:46). This driver runs several
# legs at once instead, each with JOBS_PER_LEG pairs, and does the bookkeeping the watcher
# normally does: progress row, capture reclaim, trash cleanup.
#
# It only touches legs whose dump is finished and which are not yet marked ok, and it refuses
# to run while a watcher holds $OUT/_watcher.lock.
#
# Usage: build_backlog_parallel.sh [concurrency] [--dry-run]
set -uo pipefail

REPO=${REPO:-$(cd "$(dirname "$0")/../../../../.." 2>/dev/null && pwd || echo /Users/jiachengwang/dev/ocudu)}
CORPUS=${CORPUS:-/Volumes/T7_Corpus/corpus}
OUT=${OUT:-/Volumes/Eaget_HD/datasets_full_s2_amc}
LOGD=${LOGD:-$HOME/ai_depth3/logs_build_full_s2_amc}
PY=${PY:-$HOME/ai_ce_work/venv/bin/python}
PREFIX=${PREFIX-s2_amc_}
JOBS_PER_LEG=${JOBS_PER_LEG:-2}
TOOL=$REPO/lib/phy/upper/ai_signal_processors/depth3/ai_train/build_mother_set.sh
PROGRESS=$OUT/_progress.csv
DRY=0
N=4
for arg in "$@"; do
  case "$arg" in
    --dry-run) DRY=1 ;;
    *[!0-9]*) echo "usage: $0 [concurrency] [--dry-run]" >&2; exit 2 ;;
    *) N=$arg ;;
  esac
done

[ -f "$PROGRESS" ] || { echo "$PROGRESS missing" >&2; exit 1; }
if [ -f "$OUT/_watcher.lock/pid" ] && kill -0 "$(cat "$OUT/_watcher.lock/pid" 2>/dev/null)" 2>/dev/null; then
  echo "a watcher still runs (pid $(cat "$OUT/_watcher.lock/pid")); stop it first" >&2
  exit 1
fi
mkdir -p "$LOGD"

legs=()
for d in "$CORPUS"/tb_*; do
  [ -d "$d" ] || continue
  leg=${d##*/tb_}
  case "$leg" in "$PREFIX"*) ;; *) continue ;; esac
  grep -q '^finished=' "$d/dump_meta.txt" 2>/dev/null || continue
  awk -F, -v l="$leg" '$1==l && $2=="ok"{f=1} END{exit !f}' "$PROGRESS" && continue
  legs+=("$leg")
done

echo "$(date '+%Y-%m-%d %H:%M:%S') backlog: ${#legs[@]} leg(s), concurrency $N, JOBS_PER_LEG=$JOBS_PER_LEG, dry_run=$DRY"
if [ "$DRY" = "1" ]; then printf '  %s\n' "${legs[@]}"; exit 0; fi
[ "${#legs[@]}" -gt 0 ] || exit 0

findings_ok() { awk '/--- findings ---/{getline; if ($0 ~ /none/) ok=1} END{exit !ok}' "$1"; }

build_one() {
  local leg=$1 cap="$CORPUS/$1" log="$LOGD/$1.log" start=$SECONDS rc n samples
  env TRAIN="$REPO" DUMP_ROOT="$CORPUS" CORPUS_ROOT="$CORPUS" OUT="$OUT" PY="$PY" \
      JOBS="$JOBS_PER_LEG" CHUNK=8000 REQUIRE_ITERATIONS=1 bash "$TOOL" "$leg" > "$log" 2>&1
  rc=$?
  n=$(ls "$OUT/${leg}"_*.npz 2>/dev/null | wc -l | tr -d ' ')
  samples=$(awk -F, 'NR > 1 { s += $4 } END { print s + 0 }' "$OUT/_manifest_${leg}.csv" 2>/dev/null)
  if [ "$rc" -eq 0 ] && findings_ok "$log"; then
    printf '%s,ok,%s,%s,%s,%s\n' "$leg" "$((SECONDS - start))" "$n" "${samples:-0}" \
      "$(date '+%Y-%m-%dT%H:%M:%S')" >> "$PROGRESS"
    rm -rf "$cap" "$OUT"/_trash_"$leg"_*
    echo "[$(date '+%H:%M:%S')] $leg: OK files=$n samples=${samples:-0} ($(( (SECONDS - start) / 60 ))m)"
  else
    printf '%s,failed,%s,%s,%s,%s\n' "$leg" "$((SECONDS - start))" "$n" "${samples:-0}" \
      "$(date '+%Y-%m-%dT%H:%M:%S')" >> "$PROGRESS"
    echo "[$(date '+%H:%M:%S')] $leg: FAILED rc=$rc (log $log)"
  fi
}

for leg in "${legs[@]}"; do
  while [ "$(jobs -rp | wc -l | tr -d ' ')" -ge "$N" ]; do sleep 2; done
  echo "[$(date '+%H:%M:%S')] start $leg"
  build_one "$leg" &
done
wait
echo "$(date '+%Y-%m-%d %H:%M:%S') backlog done"
