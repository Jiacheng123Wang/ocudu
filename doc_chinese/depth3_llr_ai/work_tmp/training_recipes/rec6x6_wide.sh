#!/bin/bash

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

# Layer 1, wide expert: the 6x6 recurrent trunk trained ONLY on alloc_nof_prb >= 9.
#
# The complement of rec6x6_narrow.sh and the other half of the two-expert split; one variable against the full-width
# 6x6 run.  81 631 samples (44.5% of w2v3c), ~16 min/epoch on the 3060 Ti, ~32 h for 120.
#
# LAUNCH (after the narrow expert, or on a second GPU):
#   cd ~/work/ai_phy_train
#   setsid nohup bash rec6x6_wide.sh > logs/rec6x6_wide.log 2>&1 < /dev/null &
set -u
NV=$(ls -d "$HOME"/work/ai_phy_train/.venv/lib/python3.12/site-packages/nvidia/*/lib 2>/dev/null | tr "\n" ":")
export LD_LIBRARY_PATH="$NV${LD_LIBRARY_PATH:-}"
export TF_GPU_ALLOCATOR=cuda_malloc_async
echo "=== rec 6x6 wide (>=9 PRB), 80 const + 40 cosine  $(date +%F" "%T)"
cd "$HOME/work/ai_phy_train" || exit 1
exec .venv/bin/python -u "$HOME/work/ai_phy_train/lib/phy/upper/ai_signal_processors/depth3/ai_train/train_depth3.py" \
  --train "$HOME/work/ai_phy_train/data/datasets_train_w2v3c" \
  --val "$HOME/work/ai_phy_train/data/datasets_train_w2v3c" \
  --out "$HOME/work/ai_phy_train/runs/d3_w2v3c_c32b6x6rec-wide_e120_decay" \
  --modulation QPSK --modcond --no-reporting-heads --c-hid 32 --blocks 6 --layout spatial \
  --dense-blocks --dense-skip-entry --se --recurrent-blocks 6 --recurrent-loops 6 \
  --prb-min 9 \
  --scale-init 0.03 --snr-weight 2 --snr-sigma 3 --loss-norm bits --smooth-k 0 \
  --epochs 120 --snapshot-every 1 --batch 16 --workers 6 --max-val 1000 \
  --no-val --monitor-every 5 --bler-samples 0 --select-on none \
  --seed 20261105 --lr 1e-3 --lr-decay cosine --lr-min 1e-4 --lr-decay-from 81
