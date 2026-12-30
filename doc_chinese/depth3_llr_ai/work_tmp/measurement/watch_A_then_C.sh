#!/bin/bash

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

# After A (ftA59k_e20) exits and the C mix dataset exists, launch C (ftCmix_e20).
set -u
LOG=$HOME/work/ai_phy_train/logs/watcher_ftA_then_C.log
echo "$(date '+%F %T') watcher start" >> "$LOG"
while ps -eo cmd= 2>/dev/null | grep -q "[f]tA59k_e20"; do sleep 60; done
echo "$(date '+%F %T') A gone" >> "$LOG"
for _ in $(seq 1 120); do
  if [ -f "$HOME/work/ai_phy_train/data/datasets_narrow_256QAM_mix/manifest.json" ]; then break; fi
  sleep 30
done
if pgrep -f "ftCmix_e20" > /dev/null 2>&1; then echo "C already running" >> "$LOG"; exit 0; fi
cd "$HOME/work/ai_phy_train" || exit 1
setsid nohup bash finetune_C_mix_e20.sh > logs/ftCmix_e20.log 2>&1 < /dev/null &
echo "$(date '+%F %T') launched C, wrapper pid $!" >> "$LOG"
