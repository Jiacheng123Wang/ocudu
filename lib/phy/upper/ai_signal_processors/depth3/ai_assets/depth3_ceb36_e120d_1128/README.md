# `depth3_ceb36_e120d_1128` — the **default** bundle since 2026-11-29

One modulation-conditioned depth-3 receiver: **496 345 parameters**, c32 width, **36 dense blocks** with channel
attention (SE) and a dense cross-block projection that also sees the entry plane
(`--dense-blocks --dense-skip-entry --se`). Trained on the w2v3c corpus (183 624 samples, seeds 20261105 / sw2s3)
with a cosine decay from 1e-3 to 1e-4 over epochs 81–120, continued from the 36-block / 80-epoch run. The shipped
weights are the equal-weight SWA of epochs **117–120** (`e120dswa.keras`, sha256 `29637ac0…`, 438 tensors).

| File | What |
|---|---|
| `CeB36_e120d.mlmodelc` | the full-band (612 subcarrier) deployment graph |
| `buckets/base_w{108,180,252,324,396,468,540}.mlmodelc` | the seven narrow-band graphs of the same weights |
| `depth3_scales.txt` (+ a copy inside `buckets/`) | the sidecar `read_scales()` reads next to the model: `s_llr=20 a_noise=4 b_noise=-1` |
| `provenance.txt` | run directory, snapshot hashes, SWA hash, export and calibration commands |
| `export.log`, `calibrate.log` | the export and calibration records this directory was built from |

## What it declares

| Key | Value |
|---|---|
| `depth3_layout` | `modcond` — one set of weights serves Qm = 2, 4, 6 and 8 |
| `depth3_nsc` | `612` (the main graph); each bucket declares its own width |
| `depth3_head_stride` | `8` |
| `depth3_qm_set` | `2,4,6,8` |
| `depth3_snr_range` | `1.28,34.77` (the training data's range, identical in all eight graphs) |
| outputs | **two** heads: `llr`, `post_eq_noise` |
| `depth3_sinr_cal` | **absent by design** — RSRP/EPRE/SINR are published from the shared measurement layer, so there is no calibrated publication to declare |

## What it measures

| Evidence | Result |
|---|---|
| **Ruler 5 000** (`ruler_s2_amc_5000`, CPU baseline 11 565 432) | **11 983 424 (+3.61%)**, 4 248/5 000 CRC-OK, McNemar 143 : 0, 95 % CI [+345 408, +493 160] |
| vs the previous best (`CeB36_80`, 11 961 632) | +21 792 (+0.18 %, p = 0.096) — nominally first, **not significant** |
| vs the same architecture without SE (`Ce36_e120d`, 11 956 448) | +26 976 (+0.23 %, p = 0.016) |
| **Four legs, 50 000 units each** (self, 2026-11-29) | **1 753 940 704 (+6.33 %)**, every leg positive: 1102a +3.53 %, 1121a +7.65 %, 1121b **+10.81 %**, 1121c +2.80 % — 0.76 points above the previous leader (`CeB36_80`, +5.57 %) |
| **On air**, 2026-11-28, 5 min, n78 / 20 MHz / 30 kHz / 1 ANE | **21.8 MB and 32 874 transport blocks delivered, 0 RLF, 0 HARQ give-up**, 94 % of receptions on the 108/180 buckets, `[ul_equalization_demod]` p50 **831 µs**, `[ul_pipeline]` p50 **1.43 ms** |

## Latency on this rig (`coreml_latency_probe`, `cpu_ne`, isolated, best of three where repeated)

| width | 108 | 180 | 252 | 324 | 396 | 468 | 540 | 612 |
|---|---|---|---|---|---|---|---|---|
| p50 (µs) | 393–397 | 519–538 | 905 | 953 | 2 053 | 3 846 | 2 751 | 2 974 |

Sizes 252–612 were measured in one pass while the machine was busy, so treat them as ±20 %: what matters is the shape
(≤324 is ~1 ms, ≥396 is 2–4 ms) and the fact that **the runtime serves 94 % of air receptions from 108/180**. The full
measurements, and the leg that shows what happens when a wide allocation meets a loaded host, are in
`doc_chinese/depth3_llr_ai/ceb36_e120d_npu_live_deployment_plan.md`.

## The buckets are an approximation for THIS model, and only for SE models

The trunk is fully convolutional, so for a model without SE a bucket reproduces the full-band outputs **bit for bit**
(measured: 0 differing units out of 500). SE breaks that: the squeeze averages the whole input window, so a narrower
window gives every block a slightly different gate — everywhere, not just at the crop edge. Measured on real planes:
**0.218 LSB RMS at w108, 0.120 at w180, 0.035 at w540** (1 LSB = one step of the 8-bit LLR quantiser), and on the first
500 ruler units 2 units and 6 120 bits (**−0.37 %**) against the full-band arm. That is the price of flying this model at
a usable latency, and `doc_chinese/depth3_llr_ai/work_tmp/analysis/bucket_equiv.py` is the tool that measures it.

## How it is selected

```bash
# the build's default: no model knob at all
gnb -c <config> --expert_phy.phy_pipeline npu

# this bundle explicitly (same artifact)
gnb -c <config> --expert_phy.phy_pipeline npu \
  --expert_phy.pusch_receiver_model <this dir>/CeB36_e120d.mlmodelc

# the previous default, kept in the tree for rollback
gnb -c <config> --expert_phy.phy_pipeline npu \
  --expert_phy.pusch_receiver_model ../depth3_e4_real_1023/d3_e4.mlmodelc
```

`--expert_phy.phy_pipeline npu` implies the AI receiver; without a model knob the build binds
`OCUDU_DEPTH3_DEFAULT_MODEL`, which points here (cache variable — an existing build directory keeps its old value until
`cmake -U OCUDU_DEPTH3_DEFAULT_MODEL -S . -B build`).

## History of this directory

`depth3_modcond_ft` (c64, default until 2026-10-19), `depth3_modcond_c32h` (default 2026-10-19 → 10-23),
`depth3_modcond_r7` (trial, never the default), `depth3_e1_2heads_1022`, `depth3_e17_1102` and `depth3_w2cond_1102`
(replay exports of 2026-11-02) were **removed on 2026-11-29**, when this bundle became the default. Their READMEs and
measurements remain in the repository's history (`git log --diff-filter=D -- '*ai_assets*'`), and
`depth3_e4_real_1023` stays in the tree because it is the last proven default and therefore the rollback.
