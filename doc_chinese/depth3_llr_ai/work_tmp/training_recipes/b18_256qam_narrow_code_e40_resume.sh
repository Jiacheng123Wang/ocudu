#!/bin/bash

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

# 256QAM x <=8 PRB expert, c32b18 Ce+B + the codeword-constraint loss (leaderboard #13).
#
# WHY THIS CELL.  The e20 four-segment/PRB cross-tab puts essentially the whole deficit in 256QAM x 4-5 PRB x
# 24-26 dB (self_hard -337 416, of which -337 320 is 256QAM).  The user's instruction: attack the cell where the
# network loses the most to CPU first, and use c32b18 because the project already has many comparable c32b18 arms.
#
# DATA.  The v1 narrow set: 199 998 samples, qm=8 and alloc_nof_prb<=8, rv=0.  `--qm 8 --prb-max 8` is a
# no-op on it (already filtered) and is kept so the same recipe also works on a raw mother set.
# ARCH.  18 blocks / c32 / dense / --dense-skip-entry / --se, modcond (16-channel plane, stride 8) so the artifact
# stays contract-compatible with the current receiver; only the training slice changes.
# CODE LOSS.  Exact recipe of leaderboard #13 (ceb18_code_loss_40.sh): --code-loss-weight 0.1
# --code-loss-iterations 2 --code-loss-samples 2 --code-loss-from 5.  That arm's 40-round SWA is 11 867 848
# (+0.10% vs the same recipe without the term, p=0.42, i.e. a statistical tie), so it is the safe full-width
# reference for this expert.
# ETA.   3 706 steps/epoch at batch 16, ~5-7 min/epoch on the 3060 Ti => ~4-5 h for 40 constant epochs.
#
# THE VAL.  The training set is NOT a validation set: using it as --val would make any val loss look
# optimistic.  `datasets_monitor` is the held-out monitor (1 630 samples, s2 family; the 1102a path is on 107,
# not 211).  `--no-val` keeps it a reference only, so training/selection are unchanged either way; if the #13
# arm is to be matched bit-for-bit in provenance, note that it used datasets_train_w2v3c as --val.
#
# LAUNCH (211 is free):
#   cd ~/work/ai_phy_train
#   setsid nohup bash b18_256qam_narrow_e40.sh > logs/b18_qm8_prb8_e40.log 2>&1 < /dev/null &
set -u
NV=$(ls -d "$HOME"/work/ai_phy_train/.venv/lib/python3.12/site-packages/nvidia/*/lib 2>/dev/null | tr "\n" ":")
export LD_LIBRARY_PATH="$NV${LD_LIBRARY_PATH:-}"
unset TF_GPU_ALLOCATOR   # the async allocator OOMed the 8 GB 3060 Ti at e8; the default BFC allocator is the fix to try first
echo "=== c32b18, 256QAM x <=8 PRB, 40 const  $(date +%F" "%T)"
cd "$HOME/work/ai_phy_train" || exit 1
exec .venv/bin/python -u "$HOME/work/ai_phy_train/lib/phy/upper/ai_signal_processors/depth3/ai_train/train_depth3.py" \
  --train "$HOME/work/ai_phy_train/data/datasets_narrow_256QAM" \
  --val "$HOME/work/ai_phy_train/data/datasets_monitor" \
  --out "$HOME/work/ai_phy_train/runs/d3_w2v3c_c32b18dense_e2e-cond-norep-sw2s3-dskip-entry-se_qm8_prb8_code_e40" \
  --modulation QPSK --modcond --no-reporting-heads --c-hid 32 --blocks 18 --layout spatial \
  --dense-blocks --dense-skip-entry --se --qm 8 --prb-max 8 \
  --scale-init 0.03 --snr-weight 2 --snr-sigma 3 --loss-norm bits --smooth-k 0 \
  --code-loss-weight 0.1 --code-loss-iterations 2 --code-loss-samples 2 --code-loss-from 5 \
  --epochs 40 --snapshot-every 1 --batch 16 --workers 6 --max-val 1000 \
  --no-val --monitor-every 5 --bler-samples 0 --select-on none \
  --seed 20261105 --lr 1e-3 --resume
