#!/usr/bin/env bash

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

# Mac-side driver: pipeline the network copy of the next leg with the on-106 processing of the current one.
set -uo pipefail
SRC=/Volumes/Eaget_HD/corpus
HOST=jwang@198.19.0.2
W=/data/data_work
LOGD=$HOME/logs_amc_106
PROC=$W/process_leg.sh
CSV=$LOGD/run.csv
LIST=${1:-$HOME/legs_amc_1213.txt}
NICE=${NICE:-10}
FLOOR_GIB=${FLOOR_GIB:-40}
mkdir -p "$LOGD"
ssh -o BatchMode=yes "$HOST" 'mkdir -p /data/data_work/{s2_amc_tarball,tb_s2_amc,datasets_full_s2_amc}' || exit 1
scp -q /tmp/process_leg_106.sh "$HOST:$PROC" && ssh -o BatchMode=yes "$HOST" "chmod +x $PROC"
[ -f "$CSV" ] || echo "leg,dump_s,build_s,archive_s,npz,rc" > "$CSV"

free_gib() { ssh -o BatchMode=yes "$HOST" "df -BG /data | tail -1 | awk '{print \$4}' | tr -d G"; }
transfer() {
  tar -C "$SRC" -cf - "$1" 2>/dev/null | ssh -o BatchMode=yes "$HOST" \
    "tar -xf - -C $W/s2_amc_tarball 2>/dev/null"
  return ${PIPESTATUS[0]}
}
done_leg() {
  ssh -o BatchMode=yes "$HOST" "[ -s $W/s2_amc_tarball/$1.tar.gz ] && [ -s $W/tb_s2_amc/tb_$1.tar.gz ] && ls $W/datasets_full_s2_amc/$1_*.npz >/dev/null 2>&1 && [ -f $W/datasets_full_s2_amc/_manifest_$1.csv ]"
}

mapfile -t legs < <(grep . "$LIST")
echo "[$(date '+%F %T')] run start: ${#legs[@]} leg(s), free=$(free_gib) GiB"

# first transfer (unless already present/done)
prev=""
for i in "${!legs[@]}"; do
  leg=${legs[$i]}
  echo "[$(date '+%F %T')] === $leg"
  if done_leg "$leg"; then echo "  already done (archives+npz+manifest); skipping"; continue; fi
  f=$(free_gib)
  if [ "${f:-0}" -lt "$FLOOR_GIB" ]; then echo "  PAUSED: ${f} GiB free < ${FLOOR_GIB} GiB"; exit 3; fi
  # 1. ensure the raw leg is on 106
  if ! ssh -o BatchMode=yes "$HOST" "[ -d $W/s2_amc_tarball/$leg ]"; then
    t0=$(date +%s)
    transfer "$leg" || { echo "  TRANSFER FAILED"; continue; }
    echo "  transferred in $(( $(date +%s) - t0 ))s"
  fi
  # 2. kick off the next leg's transfer in the background while this one is processed
  next=""
  # C-style loop: macOS seq counts BACKWARDS, so `seq 60 59` yields 60/59 and the last leg indexed past the array
  for ((j = i + 1; j < ${#legs[@]}; j++)); do
    cand=${legs[$j]}
    if done_leg "$cand"; then continue; fi
    next=$cand; break
  done
  bgpid=""
  if [ -n "$next" ] && ! ssh -o BatchMode=yes "$HOST" "[ -d $W/s2_amc_tarball/$next ]"; then
    ( transfer "$next" ) > "$LOGD/transfer_$next.log" 2>&1 &
    bgpid=$!
    echo "  prefetching $next in background (pid $bgpid)"
  fi
  # 3. process this leg on 106
  t0=$(date +%s)
  out=$(ssh -o BatchMode=yes "$HOST" "bash $PROC $leg" 2>&1)
  rc=$?
  echo "$out" | tail -4 | sed 's/^/  /'
  echo "$leg,$(echo "$out" | sed -n 's/.*dump_s=\([0-9]*\).*/\1/p' | tail -1),$(echo "$out" | sed -n 's/.*build_s=\([0-9]*\).*/\1/p' | tail -1),$(echo "$out" | sed -n 's/.*archive_s=\([0-9]*\).*/\1/p' | tail -1),$(echo "$out" | sed -n 's/.*npz=\([0-9]*\).*/\1/p' | tail -1),$rc" >> "$CSV"
  # 4. let the prefetch finish before the next iteration (it should already be done)
  [ -n "$bgpid" ] && wait "$bgpid" 2>/dev/null
done
echo "[$(date '+%F %T')] run done: free=$(free_gib) GiB"
