# `depth3_ce120d_1128` — the 18-block arm (ruler #4), shipped as a SECOND model

The cheap arm: **243 337 parameters**, c32 width, 18 dense blocks, **no SE**, with the entry-skip dense projection
(`--dense-skip-entry`). It is the equal-weight average of epochs **117–120** (`Ce120d` in the measurement records) of the
120-epoch decay run `d3_w2v3c_c32b18dense_e2e-cond-norep-sw2s3-dskip-entry_e120_decay` — the *other* 18-block arm, not
the SE one (that one is `CeBd120`, and it is NOT this).

It is here because it is the **best deployment candidate per unit cost**: **ruler #4 with 11 940 720 bits (+3.24 %)**,
and on four 50 000-unit legs **1 745 174 616 (+5.80 %)** — 91.6 % of the 36-block/dense/SE arm's gain for half the
parameters, and it costs less per reception than every other arm measured. It is selected with
`--expert_phy.pusch_receiver_model`, never by leaving the knob out.

| File | What |
|---|---|
| `Ce120d.mlmodelc` | the full-band (612) deployment graph, **byte-identical weights** to the measured bundle (`74855bfc…`) |
| `buckets/base_w{108,180,252,324,396,468,540}.mlmodelc` | the seven narrow-band graphs of the same weights (generated 2026-11-29) |
| `depth3_scales.txt` (+ a copy inside `buckets/`) | `s_llr=20 a_noise=4 b_noise=-1` |
| `provenance.txt` | run, snapshot hashes, SWA hash, export/compile commands, the reproduction hashes, and the bucket export with its weight check |
| `export.log` | the bucket export of 2026-11-29 |

## What it declares

`depth3_layout=modcond`, `depth3_nsc=612` (each bucket declares its own width), `depth3_head_stride=8`,
`depth3_qm_set=2,4,6,8`, `depth3_snr_range=1.28,34.77`, and **two** heads (`llr`, `post_eq_noise`) with no
`depth3_sinr_cal` — RSRP/EPRE/SINR come from the shared measurement layer, as in the default.

## What it measures

| Evidence | Result |
|---|---|
| **Ruler 5 000** (CPU baseline 11 565 432) | **11 940 720 (+3.24 %)**, ruler **#4** |
| **Four legs, 50 000 units each** (self, 2026-11-29) | **1 745 174 616 (+6.33 % → +5.80 %)** — every leg positive: 1102a +3.12 %, 1121a +6.85 %, 1121b **+10.35 %**, 1121c +2.52 % |
| Against the 36-block arms | +0.21 pp above `CeB36_80` (+5.57 %), −0.50 pp below `CeB36_e120d` (+6.33 %) — i.e. **91.6 % of that arm's gain for half the parameters** |

## Latency on this rig (`coreml_latency_probe`, `cpu_ne`, isolated)

| width | 108 | 180 | 252 | 324 | 396 | 468 | 540 | 612 |
|---|---|---|---|---|---|---|---|---|
| p50 (µs) | **195** | **240** | 360 | 461 | 691 | 833 | 1 092 | **1 164** |

For comparison, the default (36 blocks, SE): 393 / 519 / … / 2 974. This arm is **~2× cheaper at the two widths that
serve 94 % of air traffic and 2.6× cheaper at full band**, which is why it exists here.

## ★ Its buckets are exact, and that is the difference from the SE arms

The trunk is fully convolutional and this model has no global operation, so a narrow bucket reproduces the full-band
outputs up to fp16 rounding: measured on real planes, **0.004 LSB RMS at w108** and 0.001 at w540 (1 LSB = one step of
the 8-bit LLR quantiser). The default's SE arms are approximations by construction — 0.218 (36 blocks) and 0.440
(18 blocks with SE) at w108. So this is the arm to use when you want a bucket that does not move the function at all.

## How it is selected

```bash
# this arm, explicitly (the build default is untouched)
gnb -c <config> --expert_phy.phy_pipeline npu \
  --expert_phy.pusch_receiver_model \
  lib/phy/upper/ai_signal_processors/depth3/ai_assets/depth3_ce120d_1128/Ce120d.mlmodelc
```

`--expert_phy.phy_pipeline npu` implies the AI receiver; a model knob is what makes it this arm instead of the default.
An absolute path is the safe form.

## Why the weights are the measured ones

The bundle that scored 11 940 720 shipped from 203 as a **full-band-only** graph. Generating buckets from any other
`.keras` would have shipped a different set of weights, so the export was reproduced from the recorded artefact:
`e120dswa.keras` sha256 **`d9872918…`** (the hash in the provenance), re-exported with the seven buckets, and the result
checked against the deployed bundle — the full-band `weights/weight.bin` is **byte-identical** (`74855bfc…`).

**One declaration changed on purpose**: the 2026-11-25 bundle declared `depth3_snr_range=0.00,48.00` (the exporter's
default at the time), while its sibling bundles and this corpus declare `1.28,34.77`. This export declares `1.28,34.77`
in all eight graphs so the three shipped arms agree; the domain gate reads that key and the weights do not depend on it.
