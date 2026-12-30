#!/bin/bash

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

# Layer 1, narrow expert: the 6x6 recurrent trunk (Step 1's architecture) trained ONLY on alloc_nof_prb <= 8.
#
# WHY A SEPARATE RUN.  On the ruler the failures are concentrated in 256QAM x <=8 PRB (e20: -294 784 bits / -64 OK),
# and the width slice is a scheduler-known label, so the choice can be made statically in the receiver
# (OCUDU_DEPTH3_NARROW_MODEL, alloc_nof_prb <= 8) with no dynamic routing.  The data census is 101 993 samples
# (55.5% of w2v3c) on this side, so it is not a starved expert; the seven deployment BUCKETS are shapes and are NOT
# the same thing (see architecture_levers section 115(d)).
#
# WHAT IT CHANGES.  One variable against the full-width 6x6 run: --prb-max 8.  Data, loss, seed, batch, schedule and
# architecture are copied.  The monitor's own --prb-max 8 filter means the validation number is the narrow slice too.
#
# THE NEXT VARIANT, IF THIS ONE IS NOT ENOUGH.  The e20 ruler's four-segment cross-tab puts 74% of the 256QAM x <=8
# deficit at 24-26 dB, while --snr-weight centres on 256QAM's measured 20.91 dB threshold -- i.e. the current weighting
# decays to 0.4-0.06 exactly where the loss lives.  Adding `--snr-center 25` moves that Gaussian onto the measured
# peak; it is a second variable, so run it only after the pure width slice has a ruler number of its own.
#
# ETA.  101 993 samples / 16 = 6 375 steps/epoch at ~0.19 s/step on the 3060 Ti => ~20 min/epoch, ~40 h for 120.
#
# LAUNCH (background, after the full-width run releases 211):
#   cd ~/work/ai_phy_train
#   setsid nohup bash rec6x6_narrow.sh > logs/rec6x6_narrow.log 2>&1 < /dev/null &
set -u
NV=$(ls -d "$HOME"/work/ai_phy_train/.venv/lib/python3.12/site-packages/nvidia/*/lib 2>/dev/null | tr "\n" ":")
export LD_LIBRARY_PATH="$NV${LD_LIBRARY_PATH:-}"
export TF_GPU_ALLOCATOR=cuda_malloc_async
echo "=== rec 6x6 narrow (<=8 PRB), 80 const + 40 cosine  $(date +%F" "%T)"
cd "$HOME/work/ai_phy_train" || exit 1
exec .venv/bin/python -u "$HOME/work/ai_phy_train/lib/phy/upper/ai_signal_processors/depth3/ai_train/train_depth3.py" \
  --train "$HOME/work/ai_phy_train/data/datasets_train_w2v3c" \
  --val "$HOME/work/ai_phy_train/data/datasets_train_w2v3c" \
  --out "$HOME/work/ai_phy_train/runs/d3_w2v3c_c32b6x6rec-narrow_e120_decay" \
  --modulation QPSK --modcond --no-reporting-heads --c-hid 32 --blocks 6 --layout spatial \
  --dense-blocks --dense-skip-entry --se --recurrent-blocks 6 --recurrent-loops 6 \
  --prb-max 8 \
  --scale-init 0.03 --snr-weight 2 --snr-sigma 3 --loss-norm bits --smooth-k 0 \
  --epochs 120 --snapshot-every 1 --batch 16 --workers 6 --max-val 1000 \
  --no-val --monitor-every 5 --bler-samples 0 --select-on none \
  --seed 20261105 --lr 1e-3 --lr-decay cosine --lr-min 1e-4 --lr-decay-from 81
