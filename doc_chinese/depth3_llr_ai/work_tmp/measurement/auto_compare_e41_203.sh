#!/bin/bash

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

# Official-BIN same-epoch comparison at e41: recurrent 6x6 vs the b36 no-SE control, BOTH on 203.
#
# WHY 203 AND BOTH ARMS.  203 finished its full-leg queue at 02:44, so it is free.  The earlier e41 control
# (11 754 624) was measured with the LOCAL binary; comparing a local recurrent number against it is same-binary but
# the project's official ruler is 203's 12f55d11.  Measuring BOTH arms on 203 gives one BIN, one corpus, one BIN_SHA,
# and a clean same-epoch comparison.  The two replays run SERIALLY: two concurrent replays corrupt each other.
set -u
REPO=$(cd "$(dirname "$0")/../../../.." && pwd)
HOST=${HOST:-nuc5GC}
# THE REMOTE HOME, NOT THE LOCAL ONE. `$HOME` expands on the machine running this script (the Mac),
# not where the snapshots live; the first version waited forever on a /Users/... path the training host
# does not have. Resolve it once, before the default.
REMOTE_HOME=${REMOTE_HOME:-$(ssh -o BatchMode=yes -o ConnectTimeout=5 "$HOST" 'printf %s "$HOME"')}
RUN=${RUN:-$REMOTE_HOME/work/ai_phy_train/runs/d3_w2v3c_c32b6x6rec_dense_e2e-cond-norep-sw2s3-dskip-entry-se_e120_decay}
FILE=epoch_0041_periodic.keras
STAGE=${STAGE:-$HOME/ai_depth3/recurrent/e41_203}
PY=${PY:-$HOME/ai_ce_work/venv/bin/python}
UNITS='$HOME/ai_depth3/ruler_s2_amc_5000_units.txt'
echo "=== waiting for e41  $(date +%F' '%T)"
for _ in $(seq 1 240); do
  if ssh -o BatchMode=yes -o ConnectTimeout=5 "$HOST" "test -f $RUN/snapshots/$FILE"; then break; fi
  sleep 120
done
if ! ssh -o BatchMode=yes -o ConnectTimeout=5 "$HOST" "test -f $RUN/snapshots/$FILE"; then
  echo "TIMEOUT waiting for e41"; exit 1
fi
mkdir -p "$STAGE"
scp -q "$HOST:$RUN/snapshots/$FILE" "$STAGE/rec_e41.keras" || exit 1
echo "=== e41 present, building the recurrent bundle  $(date +%F' '%T)"
rm -rf "$HOME/ai_depth3/gate_ai_models/bundles/rec_e41"
bash "$REPO/lib/phy/upper/ai_signal_processors/depth3/ai_train/make_bucket_bundle.sh" \
  "$STAGE/rec_e41.keras" --name rec_e41 --widths 108,180,252,324,396,468,540,612 \
  --out "$HOME/ai_depth3/gate_ai_models/bundles/rec_e41" --calib "$HOME/ai_depth3/datasets_monitor_1102a" \
  > "$STAGE/bundle_rec_e41.log" 2>&1 || { echo "BUNDLE_FAILED"; tail -20 "$STAGE/bundle_rec_e41.log"; exit 1; }

echo "=== copying both bundles to 203"
ssh laptopM2 "mkdir -p ~/ai_depth3/gate_ai_models/bundles ~/ai_depth3/runs; \
  rm -rf ~/ai_depth3/gate_ai_models/bundles/rec_e41 ~/ai_depth3/gate_ai_models/bundles/base_e41"
scp -q -r "$HOME/ai_depth3/gate_ai_models/bundles/rec_e41" "laptopM2:ai_depth3/gate_ai_models/bundles/rec_e41"
scp -q -r "$HOME/ai_depth3/gate_ai_models/bundles/base_e41" "laptopM2:ai_depth3/gate_ai_models/bundles/base_e41"

echo "=== 203: recurrent e41 then baseline e41 (serial)  $(date +%F' '%T)"
ssh laptopM2 "bash ~/dev/ocudu/doc_chinese/depth3_llr_ai/work_tmp/measurement/fullleg_pause.sh; \
  trap 'bash ~/dev/ocudu/doc_chinese/depth3_llr_ai/work_tmp/measurement/fullleg_resume.sh' EXIT; \
  python3 ~/ai_depth3/measure_arm.py $UNITS rec_e41/rec_e41.mlmodelc ~/ai_depth3/runs/ruler_rec_e41_203.csv \
    > ~/ai_depth3/runs/ruler_rec_e41_203.log 2>&1; \
  python3 ~/ai_depth3/measure_arm.py $UNITS base_e41/base_e41.mlmodelc ~/ai_depth3/runs/ruler_base_e41_203.csv \
    > ~/ai_depth3/runs/ruler_base_e41_203.log 2>&1; \
  tail -1 ~/ai_depth3/runs/ruler_rec_e41_203.log; tail -1 ~/ai_depth3/runs/ruler_base_e41_203.log"

echo "=== bringing the evidence home"
scp -q "laptopM2:ai_depth3/runs/ruler_rec_e41_203.csv" "$STAGE/" || exit 1
scp -q "laptopM2:ai_depth3/runs/ruler_base_e41_203.csv" "$STAGE/" || exit 1
scp -q "laptopM2:ai_depth3/runs/ruler_rec_e41_203.log" "$STAGE/" || true
scp -q "laptopM2:ai_depth3/runs/ruler_base_e41_203.log" "$STAGE/" || true
echo "=== evidence"
grep -E "^(START|UNITS_SHA|BIN_SHA|SIDECAR|OTHER_REPLAYS|PIPELINE)|units|OK=" "$STAGE/ruler_rec_e41_203.log" "$STAGE/ruler_base_e41_203.log" 2>/dev/null | head -20
echo "=== same-epoch comparison (both on 203)"
"$PY" "$REPO/doc_chinese/depth3_llr_ai/work_tmp/analysis/analyze_ruler_arm.py" \
  --arm rec_e41="$STAGE/ruler_rec_e41_203.csv" \
  --arm base_e41="$STAGE/ruler_base_e41_203.csv" \
  --cpu-index "$REPO/lib/phy/upper/ai_signal_processors/test/ruler_s2_amc_5000_index.csv" \
  --corpus "$REPO/lib/phy/upper/ai_signal_processors/test/ruler_s2_amc_5000_corpus" \
  | tee "$STAGE/analysis_e41.txt"
echo "=== four segments (recurrent e41)"
"$PY" "$REPO/doc_chinese/depth3_llr_ai/work_tmp/analysis/segment_ruler.py" \
  "$STAGE/ruler_rec_e41_203.csv" \
  "$REPO/lib/phy/upper/ai_signal_processors/test/ruler_s2_amc_5000_index.csv" \
  --corpus "$REPO/lib/phy/upper/ai_signal_processors/test/ruler_s2_amc_5000_corpus" \
  | tee -a "$STAGE/analysis_e41.txt"
echo "=== E41_203_DONE  $(date +%F' '%T)"
