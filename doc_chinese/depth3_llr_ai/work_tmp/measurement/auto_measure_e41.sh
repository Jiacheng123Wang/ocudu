#!/bin/bash

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

# Unattended: wait for the recurrent run's e41 snapshot, then measure it on the local ruler and compare to the
# pre-measured b36 no-SE e41 reference (11 754 624).  Starts no training and touches neither 203 nor the queue.
set -u
REPO=$(cd "$(dirname "$0")/../../../.." && pwd)
HOST=${HOST:-nuc5GC}
# THE REMOTE HOME, NOT THE LOCAL ONE. `$HOME` expands on the machine running this script (the Mac),
# not where the snapshots live; the first version waited forever on a /Users/... path the training host
# does not have. Resolve it once, before the default.
REMOTE_HOME=${REMOTE_HOME:-$(ssh -o BatchMode=yes -o ConnectTimeout=5 "$HOST" 'printf %s "$HOME"')}
RUN=${RUN:-$REMOTE_HOME/work/ai_phy_train/runs/d3_w2v3c_c32b6x6rec_dense_e2e-cond-norep-sw2s3-dskip-entry-se_e120_decay}
EPOCH=${EPOCH:-41}
FILE=$(printf "epoch_%04d_periodic.keras" "$EPOCH")
NAME=${NAME:-rec_e${EPOCH}}
STAGE=$HOME/ai_depth3/gate_ai_models/bundles/$NAME
PY=${PY:-$HOME/ai_ce_work/venv/bin/python}

echo "=== waiting for $HOST:$RUN/snapshots/$FILE  $(date +%F' '%T)"
for _ in $(seq 1 240); do
  if ssh -o BatchMode=yes -o ConnectTimeout=5 "$HOST" "test -f $RUN/snapshots/$FILE"; then
    echo "=== found $FILE  $(date +%F' '%T)"
    break
  fi
  sleep 120
done
if ! ssh -o BatchMode=yes -o ConnectTimeout=5 "$HOST" "test -f $RUN/snapshots/$FILE"; then
  echo "TIMEOUT waiting for $FILE"
  exit 1
fi
scp -q "$HOST:$RUN/snapshots/$FILE" "/tmp/$NAME.keras" || exit 1
rm -rf "$STAGE"
bash "$REPO/lib/phy/upper/ai_signal_processors/depth3/ai_train/make_bucket_bundle.sh" \
  "/tmp/$NAME.keras" --name "$NAME" --widths 108,180,252,324,396,468,540,612 \
  --out "$STAGE" --calib "$HOME/ai_depth3/datasets_monitor_1102a" > /tmp/${NAME}_bundle.log 2>&1 || {
    echo "BUNDLE_FAILED"; tail -20 /tmp/${NAME}_bundle.log; exit 1; }
"$PY" "$REPO/doc_chinese/depth3_llr_ai/work_tmp/measurement/measure_arm.py" \
  "$REPO/lib/phy/upper/ai_signal_processors/test/ruler_s2_amc_5000_units.txt" \
  "$NAME/$NAME.mlmodelc" "/tmp/ruler_$NAME.csv" > /tmp/${NAME}_ruler.log 2>&1 || {
    echo "RULER_FAILED"; tail -20 /tmp/${NAME}_ruler.log; exit 1; }
"$PY" "$REPO/doc_chinese/depth3_llr_ai/work_tmp/analysis/analyze_ruler_arm.py" \
  --arm "$NAME=/tmp/ruler_$NAME.csv" \
  --cpu-index "$REPO/lib/phy/upper/ai_signal_processors/test/ruler_s2_amc_5000_index.csv" \
  --corpus "$REPO/lib/phy/upper/ai_signal_processors/test/ruler_s2_amc_5000_corpus" \
  > /tmp/${NAME}_analysis.txt 2>&1
HEAD=$(grep -E "units 5000|vs CPU" /tmp/${NAME}_analysis.txt | head -2)
BITS=$(grep -oE "bits [0-9,]+" /tmp/${NAME}_analysis.txt | head -1)
echo "=== E${EPOCH}_RESULT $BITS"
echo "$HEAD"
echo "=== vs b36 no-SE e41 reference 11,754,624"
tail -25 /tmp/${NAME}_analysis.txt
