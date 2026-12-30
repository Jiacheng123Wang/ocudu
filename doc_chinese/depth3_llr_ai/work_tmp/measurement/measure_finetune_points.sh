#!/bin/bash

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

# Measure the fine-tune curve: e{end-3}..e{end} SWA for end=10,15,20, on the 1121 256QAM<=8 subset.
# Usage: measure_finetune_points.sh <run-dir-name> <prefix>
set -u
REPO=$(cd "$(dirname "$0")/../../../.." && pwd)
HOST=${HOST:-nuc5GC}
REMOTE_HOME=/home/jwang
RUN=${1:?run dir}
PREFIX=${2:?prefix}
STAGE=${STAGE:-$HOME/ai_depth3/recurrent/finetune}
PY=${PY:-$HOME/ai_ce_work/venv/bin/python}
BASE=$HOME/ai_depth3/recurrent/narrow_expert
mkdir -p "$STAGE"
echo "=== waiting for $RUN e20  $(date +%F' '%T)"
for _ in $(seq 1 720); do
  if ssh -o BatchMode=yes -o ConnectTimeout=5 "$HOST" "test -f $REMOTE_HOME/work/ai_phy_train/runs/$RUN/snapshots/epoch_0020_periodic.keras"; then break; fi
  sleep 120
done
if ! ssh -o BatchMode=yes -o ConnectTimeout=5 "$HOST" "test -f $REMOTE_HOME/work/ai_phy_train/runs/$RUN/snapshots/epoch_0020_periodic.keras"; then
  echo "TIMEOUT $RUN"; exit 1
fi
for E in 0007 0008 0009 0010 0011 0012 0013 0014 0015 0016 0017 0018 0019 0020; do
  scp -q "$HOST:$REMOTE_HOME/work/ai_phy_train/runs/$RUN/snapshots/epoch_${E}_periodic.keras" "$STAGE/${PREFIX}_e${E}.keras" || exit 1
done
for END in 10 15 20; do
  START=$((END-3))
  W=()
  for E in $(seq $START $END); do W+=("$STAGE/${PREFIX}_e$(printf '%04d' "$E").keras"); done
  NAME="${PREFIX}_e${END}"
  "$PY" "$REPO/doc_chinese/depth3_llr_ai/work_tmp/analysis/avg_weights.py" "$STAGE/${NAME}.keras" "${W[@]}" 2>&1 | tail -1
  rm -rf "$HOME/ai_depth3/gate_ai_models/bundles/$NAME"
  bash "$REPO/lib/phy/upper/ai_signal_processors/depth3/ai_train/make_bucket_bundle.sh" \
    "$STAGE/${NAME}.keras" --name "$NAME" --widths 108,180,252,324,396,468,540,612 \
    --out "$HOME/ai_depth3/gate_ai_models/bundles/$NAME" --calib "$HOME/ai_depth3/datasets_monitor_1102a" \
    > "$STAGE/bundle_${NAME}.log" 2>&1 || { echo "BUNDLE_FAILED $NAME"; tail -10 "$STAGE/bundle_${NAME}.log"; continue; }
  "$PY" "$REPO/doc_chinese/depth3_llr_ai/work_tmp/measurement/measure_arm.py" \
    "$BASE/units_256qam_le8.txt" "$NAME/$NAME.mlmodelc" "$STAGE/ruler_${NAME}.csv" 2>&1 | tail -1
  "$PY" "$REPO/doc_chinese/depth3_llr_ai/work_tmp/analysis/analyze_ruler_arm.py" \
    --arm "$NAME=$STAGE/ruler_${NAME}.csv" \
    --arm code13="$BASE/ruler_code13_256qam_le8.csv" \
    --cpu-index "$BASE/index_256qam_le8.csv" \
    --corpus "$REPO/lib/phy/upper/ai_signal_processors/test/ruler_s2_amc_5000_corpus" \
    | tee "$STAGE/analysis_${NAME}.txt"
done
echo "=== FINETUNE_POINTS_DONE $PREFIX  $(date +%F' '%T)"
