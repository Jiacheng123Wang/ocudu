# `depth3_cebd120swa_1127` — the 18-block arm, shipped as a SECOND model (not the default)

The 18-block sibling of the default: **248 593 parameters**, c32 width, 18 dense blocks with channel attention (SE) and
an entry-skip dense projection — the same recipe as `depth3_ceb36_e120d_1128` at half the depth. It is the equal-weight
average of epochs **117–120** (`CeBd120swa`, short name `CeBd120` in the measurement records) of the 120-epoch decay run
`d3_w2v3c_c32b18dense_e2e-cond-norep-sw2s3-dskip-entry-se_e120_decay`.

It is here because it is the **cheap arm**: on this ANE it costs about half what the default costs per reception, and on
the 5 000-unit ruler it still delivers **11 815 320 bits (+2.16 %)** against the classical chain. It is selected with
`--expert_phy.pusch_receiver_model`, never by leaving the knob out.

| File | What |
|---|---|
| `CeBd120swa.mlmodelc` | the full-band (612 subcarrier) deployment graph, **byte-identical weights** to the bundle that was measured |
| `buckets/base_w{108,180,252,324,396,468,540}.mlmodelc` | the seven narrow-band graphs of the same weights (generated 2026-11-29) |
| `depth3_scales.txt` (+ a copy inside `buckets/`) | `s_llr=20 a_noise=4 b_noise=-1`, fitted on `datasets_monitor_1102a` (60 samples) |
| `provenance.txt` | run, snapshot hashes, SWA hash, export/calibration commands, and the byte-identity check for the buckets |
| `export.log` | the bucket export of 2026-11-29 |

## What it declares

`depth3_layout=modcond`, `depth3_nsc=612` (each bucket declares its own width), `depth3_head_stride=8`,
`depth3_qm_set=2,4,6,8`, `depth3_snr_range=1.28,34.77`, and **two** heads (`llr`, `post_eq_noise`) with no
`depth3_sinr_cal` — RSRP/EPRE/SINR come from the shared measurement layer, exactly as in the default.

## What it measures

| Evidence | Result |
|---|---|
| **Ruler 5 000** (CPU baseline 11 565 432) | **11 815 320 (+2.16 %)**, 7 unique units / 18 256 bits against the joint union of measured arms |
| Its own history | the 80→120-epoch decay **cost** this arm 56 000 bits against its own constant-80 tail (11 871 320), and the loss sits almost entirely in **≤3 PRB (−111 912 bits, −58 units)** — see the note below |

## Latency on this rig (`coreml_latency_probe`, `cpu_ne`, isolated)

| width | 108 | 180 | 252 | 324 | 396 | 468 | 540 | 612 |
|---|---|---|---|---|---|---|---|---|
| p50 (µs) | **240** | **310** | 503 | 569 | 1 055 | 1 947 | 1 418 | **1 502** |

For comparison, the default (36 blocks): 393 / 519 / … / 2 974. Narrow receptions are ~1.6× cheaper here and the
full-band case is half the price, which is what makes this the arm to reach for when the default's ~0.8 ms per narrow
reception is too much or when the machine is busy.

## Two caveats, both measured

1. ★ **Its buckets are a coarser approximation than the default's.** SE averages the whole input window, so a narrow
   bucket is an approximation of the full-band function. On real planes the LLR RMS difference is **0.44 LSB at w108**
   (the 36-block bundle: 0.22), and on the first 200 ruler units the bucketed arm delivered **669 656 bits against the
   full-band arm's 673 608 — 2 units, −0.59 %** (the 36-block bundle: −0.37 % over 500 units).
2. ★ **Do not use it for attach or for ≤3 PRB traffic.** The 80→120-epoch decay collapsed this arm's narrow-band
   behaviour: it loses 111 912 bits at ≤3 PRB against its own 80-epoch tail. The default is positive there (+33 336 on
   the same segment). This arm is for **wide, high-modulation** grants; the default is the one for signalling.

## How it is selected

```bash
# this arm, explicitly (the default is untouched)
gnb -c <config> --expert_phy.phy_pipeline npu \
  --expert_phy.pusch_receiver_model \
  lib/phy/upper/ai_signal_processors/depth3/ai_assets/depth3_cebd120swa_1127/CeBd120swa.mlmodelc
```

`--expert_phy.phy_pipeline npu` implies the AI receiver; a model knob is what makes it this arm instead of the default.
An absolute path is the safe form (the build's default model lives elsewhere in the tree).

## Why the weights are the measured ones

The bundle that scored 11 815 320 was exported on 2026-11-27 **without** buckets. Rather than ship a second, unmeasured
graph, the four tail snapshots were fetched from the training host, the SWA was regenerated with `avg_weights.py`
(222 weight tensors, as recorded), re-exported, and the result checked against the measured bundle: the full-band
`weights/weight.bin` is **byte-identical** (`9bdf728d…`, 505 408 B). The `.keras` file hash differs from the recorded
`ca5833a8…` because saving re-serialises the archive's metadata — the weights are what the check above pins.
