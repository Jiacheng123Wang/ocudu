#!/usr/bin/env bash

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

# M3: one on-air leg with the depth-4 decode-only model.
#
# The B leg (default) is the CPU front-end plus the depth-4 model in the PUSCH codeblock decoder:
#     --expert_phy.phy_pipeline cpu --expert_phy.pusch_receiver_backend classic
# The C leg is the depth-3 network front-end plus the same depth-4 decode model:
#     --expert_phy.phy_pipeline npu --expert_phy.pusch_receiver_model <depth3 bundle>
#
# The first `GRACE` seconds are deliberately classical (OCUDU_DEPTH4_STARTUP_GRACE_S): the attach
# window is the narrow-band case and must not depend on the model. The phone attaches first; after the
# grace the model path is allowed and the operator starts ping/iperf. One SIGINT stops the leg and the
# summary is printed; the log is the evidence.
#
# Usage: fly_m3_depth4.sh [name] [seconds]
#   name     log name (default m3_b_leg)
#   seconds  optional auto-stop; default 0 = run until a manual Ctrl-C. Keep 0 when waiting for enough
#            depth4 Z=96 blocks: the log grows, so stop when the helper count is sufficient.
#
# Environment:
#   OCUDU_DEPTH4_MODEL          required, the D=8 .mlmodelc
#   CFG                         gNB YAML (default configs/pinned_mcs04.yml)
#   LEG                         b (default) or c
#   DEPTH3_BUNDLE               required for LEG=c, the depth3 .mlmodelc
#   OCUDU_DEPTH4_STARTUP_GRACE_S default 30
#   LOG_LEVEL                   gNB default level (default info; warning keeps the .gnb small, PHY is the
#                               volume). The attach/data markers stay at MARKER_LEVEL=info regardless, so a
#                               warning leg does not report 0 NG/RRC/PDU/GTP-U/PDCP while the phone works.
#   MARKER_LEVEL                level of the CU/NGAP/RRC/F1AP/GTP-U/PDCP/SDAP markers (default info)
#   SKIP_BUILD=1                use the binary already built
#   DRYRUN=1                    only run the gNB --dryrun (argument check, no radio)
set -u

NAME="${1:-m3_b_leg}"
SECS="${2:-0}"
ROOT="${ROOT:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)}"
# LEG_CONFIG is the collection runner's name for the same knob; CFG is the M3 name. If both are set,
# LEG_CONFIG wins because it is the one the collection legs use. Default: MCS 4 with the collection's
# stable Tx/Rx gains (80/75 dB), not the delivery config's 60/50 (first flight RLF'd at 60/50 with the
# phone at -27 dB SE_PHR; see D39/D40).
CFG="${LEG_CONFIG:-${CFG:-$ROOT/configs/pinned_mcs04_tx80_rx75.yml}}"
GNB="${GNB:-$ROOT/build/apps/gnb/gnb}"
MODEL="${OCUDU_DEPTH4_MODEL:-}"
LEG="${LEG:-b}"
DEPTH3_BUNDLE="${DEPTH3_BUNDLE:-}"
GRACE="${OCUDU_DEPTH4_STARTUP_GRACE_S:-30}"
# `all` (the old default) lets Core ML choose the ANE/GPU and the fp16 graph returns all-zero soft AND
# bits on real partly-erased Z=96 blocks; the same inputs are bit-exact on `cpu`. Measured 2026-12-11:
# 42 of 42 dumped OTA blocks decode exactly on `cpu` and 0 of 42 on `all` (D68). CPU is also not slower
# at this size (p50 4.98 ms vs 6.82 ms), so correctness runs use `cpu` unless overridden.
COMPUTE_UNITS="${OCUDU_DEPTH4_COMPUTE_UNITS:-cpu}"
# `LOG_LEVEL` alone would also silence the CU/NGAP/RRC/F1AP/GTP-U/PDCP lines the summary counts, and a leg
# where the phone attached then reads 0/0/0 (2026-12-11 18:46 run). Keep those markers at info; PHY, which
# is where the hundreds of MB come from, still follows LOG_LEVEL.
MARKER_LEVEL="${MARKER_LEVEL:-info}"
SKIP_BUILD="${SKIP_BUILD:-0}"
DRYRUN="${DRYRUN:-0}"
LOGDIR="${LOGDIR:-$HOME/ai_depth3/flight_logs}"
STAMP=$(date +%Y%m%d_%H%M%S)
LOG="$LOGDIR/m3_depth4_${LEG}_${NAME}_${STAMP}.log"
GNB_LOG="$LOG.gnb"
DUMP_DIR="$LOG.dump"

die() { echo "ERROR: $*" >&2; exit 1; }

[ -n "$MODEL" ] || die "set OCUDU_DEPTH4_MODEL to the D=8 .mlmodelc"
[ -d "$MODEL" ] || die "no such model bundle: $MODEL"
[ -f "$CFG" ] || die "no such config: $CFG"
# Resolve before sudo: the gNB is started through sudo/script, and a relative LEG_CONFIG/CFG must not
# depend on the caller's working directory (the collection runner uses absolute paths for the same reason).
CFG="$(cd "$(dirname "$CFG")" && pwd)/$(basename "$CFG")"
[ -x "$GNB" ] || die "no gNB at $GNB"
if [ "$LEG" = "c" ]; then
  [ -n "$DEPTH3_BUNDLE" ] || die "LEG=c needs DEPTH3_BUNDLE (the depth3 .mlmodelc)"
  [ -d "$DEPTH3_BUNDLE" ] || die "no such depth3 bundle: $DEPTH3_BUNDLE"
fi
mkdir -p "$LOGDIR" "$DUMP_DIR"

# One leg at a time: a stray gNB from an earlier leg would take the radio and confuse the attach.
if pgrep -f "$GNB -c" >/dev/null 2>&1; then
  die "another gNB is running ($(pgrep -f "$GNB -c" | tr '\n' ' ')); stop it before a new leg"
fi

if [ "$SKIP_BUILD" != "1" ]; then
  echo "=== building gnb (depth4 seam) ==="
  cmake --build "$ROOT/build" --target gnb -j"$(sysctl -n hw.ncpu 2>/dev/null || echo 8)" || die "gnb build failed"
fi

if [ "$LEG" = "c" ]; then
  MODE_ARGS=(--expert_phy.phy_pipeline npu --expert_phy.pusch_receiver_model "$DEPTH3_BUNDLE")
  LEG_DESC="C: depth3 network front-end (npu) + depth4 decode"
else
  MODE_ARGS=(--expert_phy.phy_pipeline cpu --expert_phy.pusch_receiver_backend classic)
  LEG_DESC="B: CPU front-end + depth4 decode"
fi

ENV_ARGS=(env
  "OCUDU_DEPTH4_MODEL=$MODEL"
  "OCUDU_DEPTH4_COMPUTE_UNITS=$COMPUTE_UNITS"
  "OCUDU_DEPTH4_STARTUP_GRACE_S=$GRACE"
  "OCUDU_DEPTH4_DEBUG=${OCUDU_DEPTH4_DEBUG:-1}"
  "OCUDU_DEPTH4_DUMP_DIR=$DUMP_DIR")
# The C leg needs the depth3 AI-arm knobs too: `sudo env` does not inherit the shell. Pass the ones the
# depth3 receiver reads (compute units, buckets, fallback, timing); empty stays unset (= the depth3 default).
for v in OCUDU_DEPTH3_COMPUTE_UNITS OCUDU_DEPTH3_BUCKETS OCUDU_DEPTH3_FALLBACK OCUDU_DEPTH3_TIMING; do
  if [ -n "${!v:-}" ]; then ENV_ARGS+=("$v=${!v}"); fi
done

{
  echo "# M3 depth4 leg: $NAME"
  echo "# leg:          $LEG_DESC"
  echo "# config:       $CFG"
  echo "# depth4 model: $MODEL"
  echo "# depth4 units: $COMPUTE_UNITS"
  echo "# log levels:   all=${LOG_LEVEL:-info} markers=$MARKER_LEVEL"
  if [ "$LEG" = "c" ]; then echo "# depth3 model: $DEPTH3_BUNDLE"; fi
  echo "# gnb:          $GNB sha256 $(shasum -a 256 "$GNB" | cut -c1-16)"
  echo "# gnb log:      $GNB_LOG"
  echo "# depth4 dump:  $DUMP_DIR"
  echo "# grace:        ${GRACE}s; length: ${SECS}s"
  echo "# started:      $(date "+%Y-%m-%dT%H:%M:%S%z")"
} > "$LOG"

if [ "$DRYRUN" = "1" ]; then
  echo "=== dryrun: $GNB -c $CFG ${MODE_ARGS[*]} --dryrun"
  "${ENV_ARGS[@]}" "$GNB" -c "$CFG" "${MODE_ARGS[@]}" --log.filename "$GNB_LOG" --dryrun >> "$LOG" 2>&1
  rc=$?
  echo "dryrun rc=$rc; log: $LOG"
  exit "$rc"
fi

echo "=== M3 leg $NAME ($LEG_DESC) ==="
echo "log: $LOG"
echo "1) power on the phone / toggle airplane mode NOW, and watch for InitialUL / RRC Setup / SRB1"
echo "2) after ${GRACE}s the depth4 model path is allowed; run ping and iperf from the phone"
if [ "$SECS" -gt 0 ]; then
  echo "3) the leg auto-stops with ONE SIGINT after ${SECS}s; a manual Ctrl-C still works"
else
  echo "3) no auto-stop: press Ctrl-C once when enough depth4 blocks are seen, then wait for the summary"
fi
echo

# One SIGINT at the end: SIGINT, never SIGKILL, because the summary comes from the normal shutdown path.
# The gNB runs as root via sudo, so a plain pkill from this user cannot signal it (measured 2026-12-11:
# the iperf leg kept running past SECS and the .gnb grew to 414 MB). Authenticate once for the outer tty;
# the sudo inside script(1) still asks for the password once on its own pty.
sudo -v || { echo "ERROR: sudo authentication failed" >&2; exit 1; }
# Keep the sudo timestamp alive: the stop fires at SECS (e.g. 380 s), which is beyond the default 5-minute
# sudo timestamp; a background `sudo pkill` cannot answer a password prompt and silently fails, leaving the
# gNB running (measured 2026-12-11 on the 380 s free-AMC leg: the user had to Ctrl-C).
( while :; do sleep 240; sudo -v || exit 1; done ) &
SUDO_REFRESH_PID=$!
KILLER=""
if [ "$SECS" -gt 0 ]; then
  ( sleep "$SECS"; sudo pkill -INT -f "$GNB -c" 2>/dev/null ) &
  KILLER=$!
fi
( sleep "$GRACE"; echo "=== ${GRACE}s grace over: depth4 model path is now allowed; start the data test ===" ) &
GRACE_PID=$!

# script(1) gives the app a pty (line buffering) while tee records every byte; the gNB is stopped by
# the pkill above, so this script survives to print the summary.
script -q /dev/null sudo "${ENV_ARGS[@]}" "$GNB" -c "$CFG" "${MODE_ARGS[@]}" --log.filename "$GNB_LOG" --log.all_level "${LOG_LEVEL:-info}" \
  --log.cu_level "$MARKER_LEVEL" --log.ngap_level "$MARKER_LEVEL" --log.rrc_level "$MARKER_LEVEL" \
  --log.f1ap_level "$MARKER_LEVEL" --log.gtpu_level "$MARKER_LEVEL" --log.pdcp_level "$MARKER_LEVEL" \
  --log.sdap_level "$MARKER_LEVEL" 2>&1 | tee -a "$LOG" &
GNB_PID=$!
trap 'sudo pkill -INT -f "$GNB -c" 2>/dev/null' INT TERM
wait "$GNB_PID" 2>/dev/null
kill ${KILLER:+"$KILLER"} "$GRACE_PID" "$SUDO_REFRESH_PID" 2>/dev/null
wait ${KILLER:+"$KILLER"} "$GRACE_PID" 2>/dev/null

{
echo
# The gNB config writes CU-CP/NGAP/RRC/PDU/GTP-U to log.filename (default /tmp/gnb.log); the console log
# only carries the PHY summaries and the depth4 fprintf debug. Read BOTH, or an attach that worked reads
# as zero markers (measured 2026-12-11: the phone attached and got a PDU session, the M3 summary said 0).
SUMMARY_LOG="$GNB_LOG"
[ -s "$SUMMARY_LOG" ] || SUMMARY_LOG="$LOG"
DEPTH4_LOG=$(mktemp)
cat "$LOG" "$GNB_LOG" 2>/dev/null > "$DEPTH4_LOG"
echo
echo "=== M3 summary: console $LOG | gNB $GNB_LOG ==="
echo "--- attach / NG / PDU (gNB file log) ---"
for k in "NG Setup Procedure" "RRC Setup Procedure" "RRC Reconfiguration Procedure" "PDUSessionResourceSetupRequest" "PDUSessionResourceSetupResponse" "PDUSessionResourceReleaseResponse" "SRB1" "SRB2"; do
  n=$(grep -acE "$k" "$SUMMARY_LOG" 2>/dev/null || true)
  printf '  %-34s %s\n' "$k" "${n:-0}"
done
echo "--- UE / data path (gNB file log) ---"
for k in "F1 UE context created" "GTPU.*TX PDU" "GTPU.*RX SDU" "PDCP.*DRB1 UL: RX SDU" "PDCP.*DRB1 DL: TX PDU" "RLF detected" "UEContextReleaseRequest" "UEContextReleaseCommand" "rrcRelease"; do
  n=$(grep -acE "$k" "$SUMMARY_LOG" 2>/dev/null || true)
  printf '  %-34s %s\n' "$k" "${n:-0}"
done
echo "--- last RLF / power headroom ---"
grep -a "RLF detected" "$SUMMARY_LOG" 2>/dev/null | tail -1 | sed 's/^/  /'
grep -a "SE_PHR" "$SUMMARY_LOG" 2>/dev/null | tail -1 | sed 's/^/  /'
echo "--- depth4 (console + gNB file log) ---"
# `model calls` used to count only `nof_bits` lines, which are printed AFTER the all-zero rejection:
# 42 degenerate calls on 2026-12-11 were invisible and the leg read as "4 calls, 0 fallback" (D68).
# Count the steps separately: gate candidate -> prediction -> rejected degenerate -> CRC-checked.
bound=$(grep -ac 'depth4: decode-only model bound' "$DEPTH4_LOG" 2>/dev/null || true)
gates=$(grep -ac 'depth4 gate:' "$DEPTH4_LOG" 2>/dev/null || true)
preds=$(grep -ac 'predicted=1' "$DEPTH4_LOG" 2>/dev/null || true)
failed=$(grep -ac 'predicted=0\|model_call=FAIL' "$DEPTH4_LOG" 2>/dev/null || true)
degen=$(grep -ac 'all-zero output with non-zero input' "$DEPTH4_LOG" 2>/dev/null || true)
checked=$(grep -ac 'depth4 helper: nof_bits' "$DEPTH4_LOG" 2>/dev/null || true)
crc_ok=$(grep -a 'depth4 helper: nof_bits' "$DEPTH4_LOG" 2>/dev/null | grep -ac 'crc=1' || true)
crc_bad=$(grep -a 'depth4 helper: nof_bits' "$DEPTH4_LOG" 2>/dev/null | grep -ac 'crc=0' || true)
printf '  model bound:        %s\n' "$bound"
printf '  gate lines:         %s\n' "$gates"
printf '  model predictions:  %s\n' "$preds"
printf '  predict failed:     %s\n' "$failed"
printf '  degenerate (all-zero on non-zero input): %s\n' "$degen"
printf '  model calls (CRC checked): %s\n' "$checked"
printf '  model CRC ok:       %s\n' "$crc_ok"
printf '  model CRC fallback: %s\n' "$crc_bad"
printf '  dumps written:      %s\n' "$(ls -1 "$DUMP_DIR" 2>/dev/null | wc -l | tr -d ' ')"
grep -a "depth4: attempts=" "$DEPTH4_LOG" 2>/dev/null | tail -1 | sed 's/^/  /'
# The prediction/degenerate counters read the helper's stderr debug lines: without OCUDU_DEPTH4_DEBUG the
# gate lines still appear but nothing else does, and a silent zero must not read as "no model calls" (D68).
if [ "$gates" -gt 0 ] && [ "$(grep -ac 'depth4 helper:' "$DEPTH4_LOG" 2>/dev/null || echo 0)" -eq 0 ]; then
  echo "  WARNING: gate lines but no depth4 helper lines -- OCUDU_DEPTH4_DEBUG is off, prediction/degenerate counts unknown"
fi
# The bound line is PHY info: a warning-level leg filters it even though the model is bound (gate lines).
if [ "$gates" -gt 0 ] && [ "$bound" -eq 0 ]; then
  echo "  NOTE: model-bound is a PHY info line filtered by LOG_LEVEL=${LOG_LEVEL:-info}; the gate lines prove it bound."
fi
rm -f "$DEPTH4_LOG"
echo "--- radio ---"
grep -a "radio sample continuity" "$LOG" 2>/dev/null | tail -1 | sed 's/^/  /'
# These are not zero even in legs that carry data (370/864 in the two legs before this counter existed), so
# read them as a jitter metric, not a pass/fail. The old "degrad" grep also matched the summary itself.
printf '  RF real-time failures: %s\n' \
  "$(grep -acE 'Real-time failure in RF|Real-time failure in lower PHY|Real-time failure in FAPI' "$GNB_LOG" 2>/dev/null || true)"
echo "--- ul pipeline (shutdown summary) ---"
# Anchor at column 0: the summary appends indented copies of these lines to the same log, and an
# unanchored grep would re-read its own output as the leg's (seen on 2026-12-11: stale printed twice).
grep -a '^\[ul_pipeline\]' "$LOG" 2>/dev/null | tail -3 | sed 's/^/  /'
echo "--- degradation / failures (should be 0) ---"
printf '  reception FAILED lines: %s\n' "$(grep -ac 'reception FAILED' "$GNB_LOG" 2>/dev/null || true)"
if [ "$MARKER_LEVEL" != "info" ]; then
  echo "  NOTE: MARKER_LEVEL=$MARKER_LEVEL filters the attach/data markers; zeros in those rows are not evidence."
fi
echo "=== saved: console $LOG | gNB $GNB_LOG ==="
if ! grep -qa "\[ul_pipeline\]" "$LOG" 2>/dev/null; then
  echo "WARNING: no [ul_pipeline] summary in this log -- the gNB was killed before its normal shutdown." >&2
  echo "         Stop with one Ctrl-C and wait for 'Stopping...' / the summary." >&2
fi
} | tee -a "$LOG"
