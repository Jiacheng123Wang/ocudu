#!/bin/bash

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

# The next experiment after the Layer-2 negative result: put the PER-TB objective on the known-good 36-block Ce+B
# baseline, not on the failed 6x6 recurrent trunk.
#
# WHY THIS PAIRING.  The recurrent trunk's capacity, not its training target, is what lost 0.59-0.76 pp at the same
# 40 epochs (recurrent_trunk_closeout.md).  The per-TB objective (architecture_levers section 118) is orthogonal: it
# changes how a TB's BCE enters the loss, not how many parameters the trunk has.  Testing it on b36 keeps capacity
# constant, so a win/loss is attributable to the objective.
#
# ONE VARIABLE.  Against the b36 Ce+B 40-epoch SWA (11 856 112), the only change is --tb-focus weight.  Everything
# else (36 blocks, dense, entry, SE, data, seed, batch, LR, epochs) is the historical 40-epoch recipe.
#
# CALIBRATION.  Watch `tb>tau` on the epoch line: at random init it is 100%; as training progresses it should fall.
# Aim for 5-20%.  If it is still 100% at e10, raise tau; if it is 0% early, lower it.
#
# SECOND VARIABLE (only after this one has a ruler number): add --snr-center 25 to move the SNR weight onto the
# measured 24-26 dB deficit peak.  Do not add it in the first run.
#
# ETA.  36 blocks at ~46 min/epoch on the 3060 Ti today (the historical 27 min was a faster machine state), so 40
# epochs ~31 h.  A 20-epoch pilot first is acceptable if the `tb>tau` calibration needs a look.
#
# LAUNCH (211 is free; the recurrent run was stopped at e42):
#   cd ~/work/ai_phy_train
#   setsid nohup bash b36_tbfocus_pilot40.sh > logs/b36_tbfocus_e40.log 2>&1 < /dev/null &
set -u
NV=$(ls -d "$HOME"/work/ai_phy_train/.venv/lib/python3.12/site-packages/nvidia/*/lib 2>/dev/null | tr "\n" ":")
export LD_LIBRARY_PATH="$NV${LD_LIBRARY_PATH:-}"
export TF_GPU_ALLOCATOR=cuda_malloc_async
echo "=== b36 Ce+B, per-TB focus, 40 const  $(date +%F" "%T)"
cd "$HOME/work/ai_phy_train" || exit 1
exec .venv/bin/python -u "$HOME/work/ai_phy_train/lib/phy/upper/ai_signal_processors/depth3/ai_train/train_depth3.py" \
  --train "$HOME/work/ai_phy_train/data/datasets_train_w2v3c" \
  --val "$HOME/work/ai_phy_train/data/datasets_train_w2v3c" \
  --out "$HOME/work/ai_phy_train/runs/d3_w2v3c_c32b36dense_e2e-cond-norep-sw2s3-dskip-entry-se_tbfocus_e40" \
  --modulation QPSK --modcond --no-reporting-heads --c-hid 32 --blocks 36 --layout spatial \
  --dense-blocks --dense-skip-entry --se \
  --tb-focus weight --tb-tau 0.30 --tb-sigma 0.10 --tb-lambda 1.0 --tb-norm bits \
  --scale-init 0.03 --snr-weight 2 --snr-sigma 3 --loss-norm bits --smooth-k 0 \
  --epochs 40 --snapshot-every 1 --batch 16 --workers 6 --max-val 1000 \
  --no-val --monitor-every 5 --bler-samples 0 --select-on none \
  --seed 20261105 --lr 1e-3
