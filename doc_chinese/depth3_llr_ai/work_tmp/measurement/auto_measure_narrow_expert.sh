#!/bin/bash

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

# Wait for the 256QAM narrow expert (code-loss, 40 epochs) to finish, average e37-e40, and measure the
# 256QAM x <=8 subset (1 956 units) against the #13 full-width arm on the SAME subset and the CPU.
set -u
REPO=$(cd "$(dirname "$0")/../../../.." && pwd)
HOST=${HOST:-nuc5GC}
REMOTE_HOME=${REMOTE_HOME:-$(ssh -o BatchMode=yes -o ConnectTimeout=5 "$HOST" 'printf %s "$HOME"')}
RUN=${RUN:-$REMOTE_HOME/work/ai_phy_train/runs/d3_w2v3c_c32b18dense_e2e-cond-norep-sw2s3-dskip-entry-se_qm8_prb8_code_e40}
STAGE=${STAGE:-$HOME/ai_depth3/recurrent/narrow_expert}
PY=${PY:-$HOME/ai_ce_work/venv/bin/python}
NAME=rec_qm8_code_e40swa
mkdir -p "$STAGE"
cp /tmp/ruler_256qam_le8_units.txt "$STAGE/units_256qam_le8.txt"
cp /tmp/ruler_256qam_le8_index.csv "$STAGE/index_256qam_le8.csv"
cp /tmp/ruler_CeBcode_e40swa.csv "$STAGE/ruler_code13_full.csv"
echo "=== waiting for e40  $(date +%F' '%T)"
for _ in $(seq 1 500); do
  if ssh -o BatchMode=yes -o ConnectTimeout=5 "$HOST" "test -f $RUN/snapshots/epoch_0040_periodic.keras"; then break; fi
  sleep 300
done
if ! ssh -o BatchMode=yes -o ConnectTimeout=5 "$HOST" "test -f $RUN/snapshots/epoch_0040_periodic.keras"; then
  echo "TIMEOUT"; exit 1
fi
for E in 0037 0038 0039 0040; do
  scp -q "$HOST:$RUN/snapshots/epoch_${E}_periodic.keras" "$STAGE/e${E}.keras" || exit 1
done
"$PY" "$REPO/doc_chinese/depth3_llr_ai/work_tmp/analysis/avg_weights.py" "$STAGE/${NAME}.keras" \
  "$STAGE/e0037.keras" "$STAGE/e0038.keras" "$STAGE/e0039.keras" "$STAGE/e0040.keras" 2>&1 | tail -1
rm -rf "$HOME/ai_depth3/gate_ai_models/bundles/$NAME"
bash "$REPO/lib/phy/upper/ai_signal_processors/depth3/ai_train/make_bucket_bundle.sh" \
  "$STAGE/${NAME}.keras" --name "$NAME" --widths 108,180,252,324,396,468,540,612 \
  --out "$HOME/ai_depth3/gate_ai_models/bundles/$NAME" --calib "$HOME/ai_depth3/datasets_monitor_1102a" \
  > "$STAGE/bundle.log" 2>&1 || { echo "BUNDLE_FAILED"; tail -20 "$STAGE/bundle.log"; exit 1; }
"$PY" "$REPO/doc_chinese/depth3_llr_ai/work_tmp/measurement/measure_arm.py" \
  "$STAGE/units_256qam_le8.txt" "$NAME/$NAME.mlmodelc" "$STAGE/ruler_expert_256qam_le8.csv" 2>&1 | tail -1
"$PY" - "$STAGE" <<'PY'
import csv, os, sys
stage = sys.argv[1]
units = set(l.strip() for l in open(os.path.join(stage, "units_256qam_le8.txt")) if l.strip())
with open(os.path.join(stage, "ruler_code13_full.csv")) as fh, open(os.path.join(stage, "ruler_code13_256qam_le8.csv"), "w", newline="") as out:
    r = csv.DictReader(fh); w = csv.DictWriter(out, fieldnames=r.fieldnames); w.writeheader()
    for row in r:
        if row["unit"] in units:
            w.writerow(row)
PY
"$PY" "$REPO/doc_chinese/depth3_llr_ai/work_tmp/analysis/analyze_ruler_arm.py" \
  --arm expert="$STAGE/ruler_expert_256qam_le8.csv" \
  --arm code13="$STAGE/ruler_code13_256qam_le8.csv" \
  --cpu-index "$STAGE/index_256qam_le8.csv" \
  --corpus "$REPO/lib/phy/upper/ai_signal_processors/test/ruler_s2_amc_5000_corpus" \
  | tee "$STAGE/analysis.txt"
"$PY" "$REPO/doc_chinese/depth3_llr_ai/work_tmp/analysis/segment_ruler.py" \
  "$STAGE/ruler_expert_256qam_le8.csv" "$STAGE/index_256qam_le8.csv" \
  --corpus "$REPO/lib/phy/upper/ai_signal_processors/test/ruler_s2_amc_5000_corpus" \
  | tee -a "$STAGE/analysis.txt"
echo "=== NARROW_EXPERT_DONE  $(date +%F' '%T)"
