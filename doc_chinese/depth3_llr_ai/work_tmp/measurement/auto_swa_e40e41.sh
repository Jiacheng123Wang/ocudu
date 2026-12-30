#!/bin/bash

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

# Unattended: wait for e41, average e40+e41 (adjacent, expected distance < 0.1), and measure the SWA on the local
# ruler.  This is a TRAJECTORY point next to the e30+e31 SWA (11 479 224), not the official acceptance: the baseline
# control at e41 is a single checkpoint, so the aggregation differs; the final e117-e120 SWA on 203 is the verdict.
set -u
REPO=$(cd "$(dirname "$0")/../../../.." && pwd)
HOST=${HOST:-nuc5GC}
# THE REMOTE HOME, NOT THE LOCAL ONE. `$HOME` expands on the machine running this script (the Mac),
# not where the snapshots live; the first version waited forever on a /Users/... path the training host
# does not have. Resolve it once, before the default.
REMOTE_HOME=${REMOTE_HOME:-$(ssh -o BatchMode=yes -o ConnectTimeout=5 "$HOST" 'printf %s "$HOME"')}
RUN=${RUN:-$REMOTE_HOME/work/ai_phy_train/runs/d3_w2v3c_c32b6x6rec_dense_e2e-cond-norep-sw2s3-dskip-entry-se_e120_decay}
NAME=${NAME:-rec_e40e41}
STAGE=${STAGE:-$HOME/ai_depth3/recurrent/e40e41}
PY=${PY:-$HOME/ai_ce_work/venv/bin/python}
echo "=== waiting for e40/e41  $(date +%F' '%T)"
for _ in $(seq 1 240); do
  if ssh -o BatchMode=yes -o ConnectTimeout=5 "$HOST" "test -f $RUN/snapshots/epoch_0041_periodic.keras"; then break; fi
  sleep 120
done
if ! ssh -o BatchMode=yes -o ConnectTimeout=5 "$HOST" "test -f $RUN/snapshots/epoch_0041_periodic.keras"; then
  echo "TIMEOUT"; exit 1
fi
mkdir -p "$STAGE"
scp -q "$HOST:$RUN/snapshots/epoch_0040_periodic.keras" "$STAGE/e40.keras" || exit 1
scp -q "$HOST:$RUN/snapshots/epoch_0041_periodic.keras" "$STAGE/e41.keras" || exit 1
"$PY" "$REPO/doc_chinese/depth3_llr_ai/work_tmp/analysis/avg_weights.py" "$STAGE/${NAME}.keras" \
  "$STAGE/e40.keras" "$STAGE/e41.keras" 2>&1 | tail -1
rm -rf "$HOME/ai_depth3/gate_ai_models/bundles/$NAME"
bash "$REPO/lib/phy/upper/ai_signal_processors/depth3/ai_train/make_bucket_bundle.sh" \
  "$STAGE/${NAME}.keras" --name "$NAME" --widths 108,180,252,324,396,468,540,612 \
  --out "$HOME/ai_depth3/gate_ai_models/bundles/$NAME" --calib "$HOME/ai_depth3/datasets_monitor_1102a" \
  > "$STAGE/bundle.log" 2>&1 || { echo "BUNDLE_FAILED"; tail -20 "$STAGE/bundle.log"; exit 1; }
"$PY" "$REPO/doc_chinese/depth3_llr_ai/work_tmp/measurement/measure_arm.py" \
  "$REPO/lib/phy/upper/ai_signal_processors/test/ruler_s2_amc_5000_units.txt" \
  "$NAME/$NAME.mlmodelc" "$STAGE/ruler_${NAME}.csv" 2>&1 | tail -1
"$PY" "$REPO/doc_chinese/depth3_llr_ai/work_tmp/analysis/analyze_ruler_arm.py" \
  --arm "$NAME=$STAGE/ruler_${NAME}.csv" \
  --cpu-index "$REPO/lib/phy/upper/ai_signal_processors/test/ruler_s2_amc_5000_index.csv" \
  --corpus "$REPO/lib/phy/upper/ai_signal_processors/test/ruler_s2_amc_5000_corpus" \
  | tee "$STAGE/analysis.txt"
echo "=== e40+e41 SWA done  $(date +%F' '%T)"
