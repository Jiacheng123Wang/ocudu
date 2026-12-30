#!/bin/bash

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

# Layer 2 + per-TB objective: the 6x6 recurrent trunk trained with --tb-focus weight, i.e. each transport block's
# mean BCE gets a focus weight up to 1+lambda when it sits near or above the decodability edge tau.
#
# WHY.  Delivered bits are per-TB all-or-nothing (CRC); the historical --loss-norm bits is a bit average, which can
# improve while a TB stays undecodable.  The e20->e30 observation (train 0.10342->0.10147, ruler 11.32M->10.85M) is
# exactly that failure mode.  See architecture_levers section 116.
#
# WHAT IT CHANGES.  ONE variable against runs/d3_w2v3c_c32b6x6rec_..._e120_decay: the objective.  Data, architecture,
# seed, batch and schedule are identical.  Validation stays on the standard unweighted loss (the flag only acts when
# training=True), so the val number remains comparable.
#
# CALIBRATION (do this before the 120-epoch run).  Run 5-10 epochs and read `tb>tau` on the epoch line:
#   * 100% -> tau is too low, raise it (the focus is training everything, not the edge);
#   * 0%   -> tau is too high, lower it;
#   * aim for 5-20% (only the genuinely marginal TBs get the extra pull).
# Then run the full 120 epochs and measure the e117-e120 SWA on the ruler.
#
# THE STRONGER, MORE EXPENSIVE VARIANT: hinge on the decoder's own per-codeword BCE instead of the main BCE.  It is
# the closest cheap objective to "can this TB decode", but it needs the code-loss path and costs ~1.65x training.
# Replace the --tb-focus line with:
#   --tb-focus code --code-loss-weight 0.1 --code-loss-samples 1 --code-loss-iterations 2 \
#   --tb-tau 0.30 --tb-sigma 0.10 --tb-lambda 0.5 \
# and calibrate tau on the CODE-BCE scale (the `tb>tau` line then reports codewords, not main-BCE TBs).
#
# LAUNCH (after the current 120-epoch baseline releases 211):
#   cd ~/work/ai_phy_train
#   setsid nohup bash rec6x6_tbfocus.sh > logs/rec6x6_tbfocus.log 2>&1 < /dev/null &
set -u
NV=$(ls -d "$HOME"/work/ai_phy_train/.venv/lib/python3.12/site-packages/nvidia/*/lib 2>/dev/null | tr "\n" ":")
export LD_LIBRARY_PATH="$NV${LD_LIBRARY_PATH:-}"
export TF_GPU_ALLOCATOR=cuda_malloc_async
echo "=== rec 6x6, per-TB focus weight, 80 const + 40 cosine  $(date +%F" "%T)"
cd "$HOME/work/ai_phy_train" || exit 1
exec .venv/bin/python -u "$HOME/work/ai_phy_train/lib/phy/upper/ai_signal_processors/depth3/ai_train/train_depth3.py" \
  --train "$HOME/work/ai_phy_train/data/datasets_train_w2v3c" \
  --val "$HOME/work/ai_phy_train/data/datasets_train_w2v3c" \
  --out "$HOME/work/ai_phy_train/runs/d3_w2v3c_c32b6x6rec_tbfocus_e120_decay" \
  --modulation QPSK --modcond --no-reporting-heads --c-hid 32 --blocks 6 --layout spatial \
  --dense-blocks --dense-skip-entry --se --recurrent-blocks 6 --recurrent-loops 6 \
  --tb-focus weight --tb-tau 0.30 --tb-sigma 0.10 --tb-lambda 1.0 --tb-norm bits \
  --scale-init 0.03 --snr-weight 2 --snr-sigma 3 --loss-norm bits --smooth-k 0 \
  --epochs 120 --snapshot-every 1 --batch 16 --workers 6 --max-val 1000 \
  --no-val --monitor-every 5 --bler-samples 0 --select-on none \
  --seed 20261105 --lr 1e-3 --lr-decay cosine --lr-min 1e-4 --lr-decay-from 81
