#!/bin/bash

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

# Unattended final acceptance: wait for the recurrent run's e120, then run the official 203 ruler on the e117-e120 SWA.
# This is the same measure_recurrent_ruler.sh --measure path a human would run; the only addition is the wait, so the
# notification arrives with the CSV already written instead of after a manual poll.
set -u
REPO=$(cd "$(dirname "$0")/../../../.." && pwd)
HOST=${HOST:-nuc5GC}
# THE REMOTE HOME, NOT THE LOCAL ONE. `$HOME` expands on the machine running this script (the Mac),
# not where the snapshots live; the first version waited forever on a /Users/... path the training host
# does not have. Resolve it once, before the default.
REMOTE_HOME=${REMOTE_HOME:-$(ssh -o BatchMode=yes -o ConnectTimeout=5 "$HOST" 'printf %s "$HOME"')}
RUN=${RUN:-$REMOTE_HOME/work/ai_phy_train/runs/d3_w2v3c_c32b6x6rec_dense_e2e-cond-norep-sw2s3-dskip-entry-se_e120_decay}
NAME=${NAME:-d3_w2v3c_c32b6x6rec_e120d}
echo "=== waiting for e120  $(date +%F' '%T)"
for _ in $(seq 1 720); do
  if ssh -o BatchMode=yes -o ConnectTimeout=5 "$HOST" "test -f $RUN/snapshots/epoch_0120_periodic.keras"; then
    echo "=== e120 present  $(date +%F' '%T)"
    break
  fi
  sleep 120
done
if ! ssh -o BatchMode=yes -o ConnectTimeout=5 "$HOST" "test -f $RUN/snapshots/epoch_0120_periodic.keras"; then
  echo "TIMEOUT waiting for e120"; exit 1
fi
RUN="$RUN" NAME="$NAME" EPOCHS="117 118 119 120" \
  bash "$REPO/doc_chinese/depth3_llr_ai/work_tmp/measurement/measure_recurrent_ruler.sh" --measure
echo "=== FINAL_CSV 203:~/ai_depth3/runs/ruler_${NAME}.csv"
