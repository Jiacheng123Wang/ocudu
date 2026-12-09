# depth4 — the LDPC-including network

The product code for the next contract. The design is now settled enough for **P0** (integration first flight), and the
first, offline piece lives here:

| Path | What it is |
|---|---|
| `ai_train/depth4_ldpc.py` | NumPy reference for the two pieces P0 needs before any ANE work: the **code-word assembly** (codeword bit -> rate-matched position, known filler, or erasure) and the **grouped-layered normalized min-sum** decoder (G groups, D rounds; `G=1` is flooding, `G=46` is fully layered). |
| `test/test_depth4_assembly.py` | The unit tests that must pass before export: the assembly against the reference rate dematcher (240 geometries), the Gold descrambling sequence, puncture/filler/erasure semantics, scale invariance at `beta=0`, `G=1`/`G=46` against independent flooding/serial references, the base graph against `nr_ldpc`, and a syndrome-drop test on a valid codeword. |

Still to arrive (P0, in order): the grouped-layered Keras/Core ML graph, the four-input/two-output engine entry
(`init_depth4` / `predict_depth4`), and the C++ seam that lets the model replace the CPU LDPC decode for the supported
envelope. Those move here only when their tests pass, as before.

The design record is `doc_chinese/depth4_lpdc_ai/`: the network design (`depth4_lpdc_ai_network_design_v2_draft.md`,
v2.3), the P0 plan (`depth4_lpdc_ai_p0_integration_plan.md`), the process log
(`depth4_lpdc_ai_design_and_implementation.md`, D25-D27) and the literature survey
(`survey/depth4_lpdc_ai_neural_ldpc_decoding_survey.md`, v1.2).

## Why the reference is NumPy-only

The tests must run on a machine without TensorFlow or Core ML, because they are the ground truth the Keras and Core ML
graphs are checked against. `depth4_ldpc.py` therefore carries the base-graph constants, the assembly formula and the
message passing itself, and the test cross-checks them against the existing reference implementations
(`ldpc_decode.dematch_indices`, `dd_label.gold_seq`, `nr_ldpc`).

## The schedule is not flooding

`G=1` is flooding and is **rejected** by our own Metal measurement (`metal_ldpc/PLAN.md` §4.11: flooding needs more
than 50 iterations to reach what layered reaches in 6, ~2 dB apart, and never aligns). `G=46` is fully layered, but it
costs 46 boundaries per round; `G=4..8` is the candidate. `G=46` is used as the fidelity reference, not as the deployed
graph. See design D27 and the P0 plan §3.7 for the boundary cost of each G.
