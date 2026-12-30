#!/usr/bin/env bash

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

# Per-leg pipeline on 106 (v2, 2026-12-16): cap-200 dump, air-HARQ relabelling, mother-set build, archive, verify, clean.
set -uo pipefail
leg=$1
W=/data/data_work
REPO=$HOME/work/ocudu
AI=$REPO/lib/phy/upper/ai_signal_processors/depth3/ai_train
PY=$HOME/work/ai_phy_train/.venv/bin/python
BIN=$REPO/build/lib/phy/upper/channel_processors/ul_chain_replay_cpu
JOBS=${JOBS:-12}
NICE=${NICE:-10}
log() { echo "[$(date '+%Y-%m-%d %H:%M:%S')] $*"; }
raw=$W/s2_amc_tarball/$leg
dump=$W/tb_s2_amc/tb_$leg
[ -d "$raw" ] || { log "MISSING raw dir $raw"; exit 2; }

log "dump start (cap 200, jobs $JOBS)"
t0=$(date +%s)
nice -n "$NICE" env OCUDU_REPLAY_DEC_ITERATIONS=200 bash "$AI/dump_tb.sh" --corpus "$W/s2_amc_tarball" \
  --out "$dump" --jobs "$JOBS" --binary "$BIN" "$raw" > "$HOME/dump_$leg.log" 2>&1
rc=$?; t1=$(date +%s); dump_s=$((t1 - t0))
[ "$rc" -ne 0 ] && { log "DUMP FAILED rc=$rc"; exit 3; }
grep -q '^finished=' "$dump/dump_meta.txt" || { log "DUMP incomplete (no finished=)"; exit 3; }
log "dump done in ${dump_s}s: $(grep -E '^(units|crc_ok|self|harq|ko)=' "$dump/dump_meta.txt" | tr '\n' ' ')"

log "prefer_harq (air cap 6)"
nice -n "$NICE" env OCUDU_REPLAY_DEC_ITERATIONS=200 "$PY" "$AI/prefer_harq.py" --dump "$dump" --corpus "$raw" \
  --binary "$BIN" --air-cap 6 --cap 200 --jobs "$JOBS" > "$HOME/prefer_$leg.log" 2>&1
rc=$?; [ "$rc" -ne 0 ] && { log "PREFER_HARQ FAILED rc=$rc"; exit 3; }
tail -1 "$HOME/prefer_$leg.log" | sed 's/^/  /'

log "build start"
t0=$(date +%s)
( cd "$REPO" && nice -n "$NICE" env TRAIN="$REPO" DUMP_ROOT="$W/tb_s2_amc" CORPUS_ROOT="$W/s2_amc_tarball" \
    OUT="$W/datasets_full_s2_amc" PY="$PY" JOBS="$JOBS" CHUNK=4000 REQUIRE_ITERATIONS=1 \
    bash "$AI/build_mother_set.sh" "$leg" > "$HOME/build_$leg.log" 2>&1 )
rc=$?; t1=$(date +%s); build_s=$((t1 - t0))
[ "$rc" -ne 0 ] && { log "BUILD FAILED rc=$rc (see ~/build_$leg.log)"; exit 4; }
npz=$(ls "$W/datasets_full_s2_amc/${leg}"_*.npz 2>/dev/null | wc -l | tr -d ' ')
[ "${npz:-0}" -eq 0 ] && { log "BUILD produced no npz"; exit 4; }
log "build done in ${build_s}s: npz=$npz"

# POST-BUILD AUDIT, before the dump is archived away: the built npz must equal the dump row by row, and the npz screen
# must pass. This is the second line against a TB/capture mismatch (the observation gate and the provenance gate are the
# first): audit_dataset_vs_dump joins every row to tb/<unit>.bits and its provenance, audit_mother_set checks the arrays.
log "audit"
t0=$(date +%s)
"$PY" "$AI/audit_dataset_vs_dump.py" --dataset "$W/datasets_full_s2_amc" --leg "$leg" --dump "$dump" --quiet \
  > "$HOME/audit_${leg}_vs_dump.log" 2>&1
rc=$?; tail -1 "$HOME/audit_${leg}_vs_dump.log" | sed 's/^/  /'
[ "$rc" -ne 0 ] && { log "AUDIT vs dump FAILED (see ~/audit_${leg}_vs_dump.log)"; exit 6; }
"$PY" "$AI/audit_mother_set.py" --dir "$W/datasets_full_s2_amc" --pattern "${leg}_*.npz" \
  > "$HOME/audit_${leg}_mother.log" 2>&1
rc=$?; tail -1 "$HOME/audit_${leg}_mother.log" | sed 's/^/  /'
[ "$rc" -ne 0 ] && { log "AUDIT mother set FAILED (see ~/audit_${leg}_mother.log)"; exit 6; }
audit_s=$(( $(date +%s) - t0 ))
log "audit done in ${audit_s}s"

log "archive start"
t0=$(date +%s)
tar --warning=no-unknown-keyword --exclude '._*' --exclude '.DS_Store' -cf - -C "$W/s2_amc_tarball" "$leg" 2>/dev/null \
  | nice -n "$NICE" pigz -6 > "$W/s2_amc_tarball/$leg.tar.gz.tmp" \
  && mv "$W/s2_amc_tarball/$leg.tar.gz.tmp" "$W/s2_amc_tarball/$leg.tar.gz" \
  || { log "RAW ARCHIVE FAILED"; rm -f "$W/s2_amc_tarball/$leg.tar.gz.tmp"; exit 5; }
tar --warning=no-unknown-keyword --exclude '.DS_Store' -cf - -C "$W/tb_s2_amc" "tb_$leg" 2>/dev/null \
  | nice -n "$NICE" pigz -6 > "$W/tb_s2_amc/tb_$leg.tar.gz.tmp" \
  && mv "$W/tb_s2_amc/tb_$leg.tar.gz.tmp" "$W/tb_s2_amc/tb_$leg.tar.gz" \
  || { log "DUMP ARCHIVE FAILED"; rm -f "$W/tb_s2_amc/tb_$leg.tar.gz.tmp"; exit 5; }
gzip -t "$W/s2_amc_tarball/$leg.tar.gz" && gzip -t "$W/tb_s2_amc/tb_$leg.tar.gz" \
  || { log "ARCHIVE gzip -t FAILED"; exit 5; }
t1=$(date +%s); archive_s=$((t1 - t0))
log "archived in ${archive_s}s: raw $(du -h "$W/s2_amc_tarball/$leg.tar.gz" | cut -f1), tb $(du -h "$W/tb_s2_amc/tb_$leg.tar.gz" | cut -f1)"
rm -rf "$raw" "$dump"
log "cleaned temp dirs; free=$(df -BG /data | tail -1 | awk '{print $4}') GiB"
echo "DONE $leg dump_s=$dump_s build_s=$build_s archive_s=$archive_s npz=$npz"
