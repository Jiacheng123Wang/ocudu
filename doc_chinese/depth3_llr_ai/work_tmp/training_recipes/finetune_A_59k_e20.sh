#!/bin/bash

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

# A: fine-tune the #13 Ce+B+code SWA (1121, full w2v3c) on the w2v3c narrow-256QAM 59K, 20 epochs at 1e-4.
# The point is domain adaptation with a small LR: the base already carries the 1121/full-distribution features; the
# 59K only specialises the 256QAM x <=8 cell, and the low LR keeps the rest from being overwritten.
set -u
NV=$(ls -d "$HOME"/work/ai_phy_train/.venv/lib/python3.12/site-packages/nvidia/*/lib 2>/dev/null | tr "\n" ":")
export LD_LIBRARY_PATH="$NV${LD_LIBRARY_PATH:-}"
export TF_GPU_ALLOCATOR=cuda_malloc_async
echo "=== A: ft #13 base on w2v3c narrow 59K, 20 ep, lr 1e-4  $(date +%F" "%T)"
cd "$HOME/work/ai_phy_train" || exit 1
exec .venv/bin/python -u "$HOME/work/ai_phy_train/lib/phy/upper/ai_signal_processors/depth3/ai_train/train_depth3.py" \
  --train "$HOME/work/ai_phy_train/data/datasets_train_w2v3c" \
  --val "$HOME/work/ai_phy_train/data/datasets_monitor" \
  --out "$HOME/work/ai_phy_train/runs/d3_w2v3c_c32b18dense_e2e-cond-norep-sw2s3-dskip-entry-se_ftA59k_e20" \
  --modulation QPSK --modcond --no-reporting-heads --c-hid 32 --blocks 18 --layout spatial \
  --dense-blocks --dense-skip-entry --se --qm 8 --prb-max 8 \
  --init "$HOME/work/ai_phy_train/base13_swa.keras" \
  --scale-init 0.03 --snr-weight 2 --snr-sigma 3 --loss-norm bits --smooth-k 0 \
  --epochs 20 --snapshot-every 1 --batch 16 --workers 6 --max-val 1000 \
  --no-val --monitor-every 5 --bler-samples 0 --select-on none \
  --seed 20261105 --lr 1e-4
