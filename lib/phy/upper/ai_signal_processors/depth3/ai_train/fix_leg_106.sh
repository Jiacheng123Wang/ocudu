#!/usr/bin/env bash

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

# Re-apply the air-HARQ labelling to a leg whose dump is archived: extract raw+dump from their tar.gz, relabel, prefer
# harq, rebuild, re-archive, clean.
set -uo pipefail
leg=$1
W=/data/data_work
REPO=$HOME/work/ocudu
AI=$REPO/lib/phy/upper/ai_signal_processors/depth3/ai_train
PY=$HOME/work/ai_phy_train/.venv/bin/python
BIN=$REPO/build/lib/phy/upper/channel_processors/ul_chain_replay_cpu
log() { echo "[$(date '+%F %T')] $*"; }
rawdir=$W/s2_amc_tarball; tbd=$W/tb_s2_amc
rm -rf "$rawdir/$leg" "$tbd/tb_$leg"; mkdir -p "$rawdir" "$tbd"
[ -f "$rawdir/$leg.tar.gz" ] || { log "missing raw archive"; exit 1; }
[ -f "$tbd/tb_$leg.tar.gz" ] || { log "missing dump archive"; exit 1; }
log "extract"
tar -xzf "$rawdir/$leg.tar.gz" -C "$rawdir" 2>/dev/null
tar -xzf "$tbd/tb_$leg.tar.gz" -C "$tbd" 2>/dev/null   # archive holds tb_<leg>/...; extract without stripping
D=$tbd/tb_$leg; C=$rawdir/$leg
log "relabel"
nice -n 10 "$PY" "$AI/harq_backfill.py" --leg "$C" --index "$D/index.csv" --live-tb "$C/tb_live" --out "$D" 2>&1 | tail -1
log "prefer_harq"
nice -n 10 "$PY" "$AI/prefer_harq.py" --dump "$D" --corpus "$C" --binary "$BIN" --jobs 12 2>&1 | tail -2
log "build"
nice -n 10 env TRAIN="$REPO" DUMP_ROOT="$tbd" CORPUS_ROOT="$rawdir" OUT="$W/datasets_full_s2_amc" PY="$PY" \
  JOBS=12 CHUNK=4000 REQUIRE_ITERATIONS=1 bash "$AI/build_mother_set.sh" "$leg" > "$HOME/build_${leg}3.log" 2>&1
rc=$?; [ "$rc" -ne 0 ] && { log "BUILD FAILED rc=$rc"; exit 4; }
grep -E "total built" "$HOME/build_${leg}3.log" | tail -1
log "re-archive"
tar --warning=no-unknown-keyword --exclude '._*' --exclude '.DS_Store' -cf - -C "$rawdir" "$leg" 2>/dev/null \
  | nice -n 10 pigz -6 > "$rawdir/$leg.tar.gz.tmp" && mv "$rawdir/$leg.tar.gz.tmp" "$rawdir/$leg.tar.gz"
tar --warning=no-unknown-keyword --exclude '.DS_Store' -cf - -C "$tbd" "tb_$leg" 2>/dev/null \
  | nice -n 10 pigz -6 > "$tbd/tb_$leg.tar.gz.tmp" && mv "$tbd/tb_$leg.tar.gz.tmp" "$tbd/tb_$leg.tar.gz"
gzip -t "$rawdir/$leg.tar.gz" && gzip -t "$tbd/tb_$leg.tar.gz" || { log "gzip -t failed"; exit 5; }
rm -rf "$rawdir/$leg" "$D"
log "done; free=$(df -BG /data | tail -1 | awk '{print $4}')"
