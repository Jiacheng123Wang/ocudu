#!/bin/bash

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

# Wait for the user's tbweight_e40 run (PID 807010) to exit, then launch the 256QAM narrow expert (code-loss recipe).
# The wait tests the COMMAND LINE, not just the PID, so PID reuse cannot extend it; the launch waits for the GPU to
# drop below 500 MiB so the expert never competes with a dying process.  Logs every decision.
set -u
LOG=$HOME/work/ai_phy_train/logs/watcher_qm8_code.log
PID=807010
echo "$(date '+%F %T') watcher start, watching PID $PID" >> "$LOG"
while ps -p "$PID" -o cmd= 2>/dev/null | grep -q "tbweight_e40"; do
  sleep 60
done
echo "$(date '+%F %T') tbweight process gone" >> "$LOG"
for _ in $(seq 1 30); do
  MEM=$(nvidia-smi --query-gpu=memory.used --format=csv,noheader,nounits 2>/dev/null | head -1 | tr -d " ")
  echo "$(date '+%F %T') gpu mem ${MEM:-?} MiB" >> "$LOG"
  if [ -n "${MEM:-}" ] && [ "$MEM" -lt 500 ]; then break; fi
  sleep 30
done
if pgrep -f "b18_256qam_narrow_code_e40|qm8_prb8_code_e40" > /dev/null 2>&1; then
  echo "$(date '+%F %T') expert already running, stop watcher" >> "$LOG"
  exit 0
fi
cd "$HOME/work/ai_phy_train" || exit 1
setsid nohup bash b18_256qam_narrow_code_e40.sh > logs/b18_qm8_prb8_code_e40.log 2>&1 < /dev/null &
echo "$(date '+%F %T') launched expert, wrapper pid $!" >> "$LOG"
