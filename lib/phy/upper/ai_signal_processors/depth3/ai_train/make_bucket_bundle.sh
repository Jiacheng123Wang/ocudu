#!/bin/bash

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

# Turn ONE trained snapshot into a bundle the arm can fly: the full-band model plus its narrow-band buckets.
#
# WHY THIS IS A SCRIPT AND NOT A PARAGRAPH OF INSTRUCTIONS. The narrow buckets are the difference between an arm that
# cannot meet a slot and one that can: measured on 2026-11-06, the same c128 weights cost 2824 us at 612 subcarriers but
# 266 us at 108, and the c32 weights 387 against 137. The runtime picks the smallest bucket that covers the allocation
# plus four PRB of context, so a five-PRB reception runs the narrow one. The trainer has exported buckets for a while and
# the arm has looked for them for longer, but nothing put them on disk in the layout the arm expects -- the bundle carried
# no buckets/ directory, every reception ran the full band, and the flight that lost 39 percent of its uplink blocks lost
# them to latency that this directory removes. The layout is therefore worth encoding once, with the traps named.
#
# WHAT IT WRITES
#   <out>/<name>.mlmodelc                 the widest export (the full-band model)
#   <out>/buckets/base_w<W>.mlmodelc      one per narrower width
#   <out>/depth3_scales.txt               calibration, copied into buckets/ as well
#
# THE TRAP: the arm probes <bundle-dir>/buckets/base_w{108,180,252,324,396,468,540,612}.mlmodelc BY NAME and simply
# counts the ones that do not load, so a misnamed directory is silent -- it flies at full band and looks merely slow.
# After a run, the arm's own line says what bound: "narrow-band buckets bound: ..." ; a run without it did not find them.
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
# THE INTERPRETER MUST BE THE ONE WITH TENSORFLOW AND COREMLTOOLS. The first version guessed a relative path that does not
# exist and fell through to the system python3, whose export failed; the failure was then swallowed by the grep that keeps
# the output tidy, so the script stopped right after its header with no explanation. Both are fixed here: known venv
# locations first, and the export's own error kept when it fails.
if [ -z "${PY:-}" ]; then
  for cand in "$HOME/ai_ce_work/venv/bin/python" "$HOME/venv_tf312/bin/python" "$HOME/work/ai_phy_train/.venv/bin/python"; do
    [ -x "$cand" ] && PY=$cand && break
  done
  PY=${PY:-python3}
fi
"$PY" -c 'import tensorflow, coremltools' 2>/dev/null || {
  echo "FATAL: $PY cannot import tensorflow and coremltools; pass PY=<venv python>" >&2; exit 2; }
# SIX LEVELS, NOT FIVE. Five leaves the script in `lib/`, so the latency probe below was looked for at
# `lib/build/...`, never found, and `--measure` silently did nothing -- a flag that reports nothing is the failure
# mode this workflow keeps writing down.
REPO=$(cd "$HERE/../../../../../.." && pwd)
PROBE=${PROBE:-$REPO/build/lib/phy/upper/signal_processors/channel_estimator/metal/coreml_latency_probe}

KERAS=""
NAME=""
C_HID=32
BLOCKS=18
WIDTHS=108,180,252,324,396,468,540,612
OUT=""
CALIB=""
MEASURE=0
DENSE=0
BOTTLENECK=0
SNR="-0.18,34.70"

usage() {
  cat >&2 <<EOF
usage: make_bucket_bundle.sh <snapshot.keras> --name <canonical-name> [options]

  --name NAME         canonical name (model_naming_convention.md); becomes <out>/NAME.mlmodelc
  --c-hid N           trunk width (default 32)
  --blocks N          block count (default 18)
  --widths a,b,c      bucket widths (default 108,180,252,324,396,468,540,612)
  --out DIR           output directory (default \$HOME/ai_depth3/gate_ai_models/bundles/NAME)
  --calib DIR         monitor dataset for calibrate_depth3.py (enables the scales file)
  --snr-range a,b     export range (default $SNR)
  --measure           after compiling, print the ANE latency of each width with $PROBE
EOF
  exit 2
}

while [ $# -gt 0 ]; do
  case "$1" in
    --name) NAME=$2; shift 2;;
    --c-hid) C_HID=$2; shift 2;;
    --blocks) BLOCKS=$2; shift 2;;
    --widths) WIDTHS=$2; shift 2;;
    --out) OUT=$2; shift 2;;
    --calib) CALIB=$2; shift 2;;
    --snr-range) SNR=$2; shift 2;;
    --measure) MEASURE=1; shift;;
    --dense) DENSE=1; shift;;
    --dense-bottleneck) BOTTLENECK=$2; shift 2;;
    -h|--help) usage;;
    *) KERAS=$1; shift;;
  esac
done
[ -n "$KERAS" ] && [ -n "$NAME" ] || usage
[ -f "$KERAS" ] || { echo "no such snapshot: $KERAS" >&2; exit 1; }
OUT=${OUT:-$HOME/ai_depth3/gate_ai_models/bundles/$NAME}
mkdir -p "$OUT/buckets"

echo "=== $NAME from $KERAS  (c_hid $C_HID, $BLOCKS blocks, widths $WIDTHS)"
# THE ARCHITECTURE COMES FROM THE KERAS FILE, NOT FROM THESE FLAGS (2026-11-28). `--c-hid`/`--blocks`/`--dense-*` are now
# advisory: train_depth3.py reads every structural lever back from the source model (trunk_flags_from_source) and FAILS if
# the graph it rebuilds is not the source's. That is the repair of a silent failure: an SE + entry-skip model was
# exported with 108 of its weights dropped and exit code 0, because those flags were never passed here.
if ! "$PY" -u "$HERE/train_depth3.py" --export-only "$KERAS" \
      --export-probe "$OUT/$NAME.mlpackage" --export-buckets "$WIDTHS" \
      --modcond --layout spatial --modulation QPSK --c-hid "$C_HID" --blocks "$BLOCKS" \
      $([ "$DENSE" = "1" ] && echo --dense-blocks) \
      $([ "$BOTTLENECK" != "0" ] && echo --dense-bottleneck "$BOTTLENECK") \
      --snr-range="$SNR" > /tmp/make_bucket_export.log 2>&1; then
  echo "FATAL: export failed; last lines:" >&2
  tail -12 /tmp/make_bucket_export.log >&2
  exit 1
fi
# THE DERIVED ARCHITECTURE IS PART OF THE RECORD: the bundle's own statement of what it is, and the only place a reader
# can see that the bucket was built from the source rather than from the command line.
grep -aE "bucket arch from source" /tmp/make_bucket_export.log || {
  echo "FATAL: the export did not report a source-derived architecture; this is not a bucket of THIS model" >&2; exit 1; }
grep -aE "wrote the fp16|bucket width" /tmp/make_bucket_export.log | tail -"$(echo "$WIDTHS" | tr ',' '\n' | wc -l | tr -d ' ')"

echo "=== compiling"
widest=$(echo "$WIDTHS" | tr ',' '\n' | sort -n | tail -1)
for w in $(echo "$WIDTHS" | tr ',' ' '); do
  pkg="$OUT/$NAME""_w$w.mlpackage"
  [ -d "$pkg" ] || continue
  xcrun coremlcompiler compile "$pkg" "$OUT" >/dev/null
  if [ "$w" = "$widest" ]; then mv "$OUT/$NAME""_w$w.mlmodelc" "$OUT/$NAME.mlmodelc"
  else mv "$OUT/$NAME""_w$w.mlmodelc" "$OUT/buckets/base_w$w.mlmodelc"; fi
done

if [ -n "$CALIB" ]; then
  echo "=== calibrating"
  "$PY" "$HERE/calibrate_depth3.py" --model "$KERAS" --data "$CALIB" \
    --modulation QPSK --cond --layout spatial --samples 60 --write-scales "$OUT" \
    2>&1 | grep -a "chosen" | tail -1
fi
# THE SIDECAR IS READ FROM THE MODEL'S OWN DIRECTORY (read_scales() takes <dir>/depth3_scales.txt), and a bucket's
# directory is <bundle>/buckets -- so a bundle whose sidecar never made it into buckets/ flies with the DEFAULT scales
# while the full-band model uses the calibrated ones. That is a silent quality difference between two arms, so it is
# copied whenever a sidecar exists, not only on the --calib path.
if [ -f "$OUT/depth3_scales.txt" ]; then
  cp "$OUT/depth3_scales.txt" "$OUT/buckets/depth3_scales.txt"
  echo "=== sidecar copied into buckets/"
fi

echo "=== layout"
# `|| true`: with `set -e`, a glob that matches nothing (a single-width export has no buckets/) made `ls` exit
# non-zero and killed the script before the latency block -- the same class of silent stop as the REPO depth above.
ls -d "$OUT/$NAME.mlmodelc" "$OUT"/buckets/base_w*.mlmodelc 2>/dev/null | sed "s|$OUT/|  |" || true

if [ "$MEASURE" = "1" ] && [ -x "$PROBE" ]; then
  echo "=== ANE latency (cpu_ne)"
  for w in $(echo "$WIDTHS" | tr ',' ' '); do
    m="$OUT/buckets/base_w$w.mlmodelc"; [ -d "$m" ] || m="$OUT/$NAME.mlmodelc"
    printf '  w%-4s ' "$w"
    OCUDU_DEPTH3_COMPUTE_UNITS=cpu_ne "$PROBE" --model "$m" --iterations 15 --warmup 5 2>&1 |
      grep -a predict | sed 's/.*p50=\([0-9.]*\)us.*/p50=\1 us/'
  done
fi

cat <<EOF

=== NEXT
  fly it:  gnb -c <config> --expert_phy.phy_pipeline npu \\
                --expert_phy.pusch_receiver_model $OUT/$NAME.mlmodelc
  confirm: the arm's log says "narrow-band buckets bound: ..."; without that line it is flying at full band.
EOF
