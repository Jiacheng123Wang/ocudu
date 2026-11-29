# depth3 — models and training code for the depth-3 receiver

The depth-3 receiver treats **channel estimation, equalisation and demapping as one unit**, so its models
and training code live here rather than under the classical channel estimator's tree. The neighbouring
`signal_processors/channel_estimator/metal/ai_assets/` directory belongs to the *classical* estimator and
holds its `helena_*` models; the two chains are not the same thing.

(Moved here on 2026-10-19 from `signal_processors/channel_estimator/metal/ai_assets/depth3_*`, with every
path reference updated. Chinese design records stay in `doc_chinese/llr_ai_detection/`; this tree's
documentation is English.)

| Path | Role |
|---|---|
| `ai_assets/` | **Every shipped artifact lives here** (including each bundle's `buckets/` directory — the narrow-band graphs of the same weights, see the bundle's own README): the `.mlmodelc` bundles are products, and the tree beside them is code. The rule that goes with the move: an artifact enters this directory only after it has passed the acceptance gates of design section 22.7, so what is here is what may be flown. A model still being trained or measured stays in `doc_chinese/*/work_tmp/`. |
| `ai_assets/depth3_ceb36_e120d_1128/` | ★ **Default model** (`OCUDU_DEPTH3_DEFAULT_MODEL`) since 2026-11-29: 496 345 parameters, c32 width, 36 dense blocks with channel attention (SE) and an entry-skip dense projection, **two** heads, shipped as the equal-weight average of epochs 117–120 of the 120-epoch decay run. It leads the workflow's 5 000-unit ruler with **11 983 424** delivered bits (+3.61 % over the classical chain, McNemar 143 : 0), and it ships **eight** compiled graphs (612 + seven buckets) because the full-band one costs ~3 ms per reception while 94 % of air receptions are narrow. Its README carries the contract, the measurements, the latency table and the one caveat that matters: for a model with SE the narrow buckets are an **approximation** of the full-band function, not a re-layout. |
| `ai_assets/depth3_cebd120swa_1127/` | ★ **Second model, not the default**: the 18-block sibling of the default (248 593 parameters, same recipe at half the depth, the e117–e120 average of the same 120-epoch decay). Ruler **11 815 320 (+2.16 %)**, and it costs about half what the default costs per reception (narrow 240–310 µs, full band 1 502 µs), so it is the arm to reach for when the default's ~0.8 ms per narrow reception is too much. Selected only with `--expert_phy.pusch_receiver_model`; its buckets are a coarser approximation (−0.59 % on 200 units) and **it must not be used for attach or ≤3 PRB traffic**, where the long decay cost it 111 912 bits. Its README carries both numbers. |
| `ai_assets/depth3_e4_real_1023/` | The previous default (2026-10-23 → 2026-11-29), 26 185 parameters, two heads, declares the SNR range its corpus covered (0.00–48.00 dB) and no calibration. Kept as the **rollback**: selectable in one `--expert_phy.pusch_receiver_model`. |
| `ai_train/` | The training, data and calibration code, plus a design/data/training/testing summary |
| `test/` | The contract tests, registered in the project's unit-test suite via CTest |

`ai_assets/depth3_1102_measurements.md` is the measurement record for the 2026-11-02 replay exports that were
removed in the 2026-11-29 cleanup; the numbers stay, the bundles do not.

The default is set in `apps/units/flexible_o_du/o_du_low/CMakeLists.txt`
(`OCUDU_DEPTH3_DEFAULT_MODEL`). It is a **cache variable**: an existing build directory keeps the old
path until it is reconfigured with `cmake -U OCUDU_DEPTH3_DEFAULT_MODEL -S . -B build`. Either bundle can
be selected per run with `--expert_phy.pusch_receiver_model=<path>` without touching the default.

**2026-11-29 cleanup**: `depth3_modcond_ft` (c64, default until 2026-10-19), `depth3_modcond_c32h`
(default 2026-10-19 → 10-23), `depth3_modcond_r7` (trial, never the default), `depth3_e1_2heads_1022`
and the two 2026-11-02 replay exports (`depth3_e17_1102`, `depth3_w2cond_1102`) were removed when this
bundle became the default. Their READMEs and measurements remain in the history; `depth3_e4_real_1023`
stays because it is the last proven default and therefore the rollback.

Authoritative design record: `doc_chinese/llr_ai_detection/llr_ai_detection_design_and_implementation.md`
(the §19.2xx series) and `doc_chinese/llr_ai_detection/model_network_design.md`.
