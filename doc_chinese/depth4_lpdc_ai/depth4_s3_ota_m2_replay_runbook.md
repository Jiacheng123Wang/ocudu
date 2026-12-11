# depth4 S3-OTA M2 回放 runbook（v1.0）

> 日期：2026-12-11；状态：**M2 pilot 已通过**。
> 参考 `depth3_llr_ai/gate_measurement_runbook.md` 的尺子/串行/PURE 纪律，改成 depth4 decode 段的回放：
> 前端仍是 CPU 经典链（B 腿），解码段由 `OCUDU_DEPTH4_MODEL` 打开，逐单元走 `ul_chain_replay_cpu`。

---

## 0. 一分钟版

```bash
# 0) 二进制：必须是带 depth4 seam 的 CPU replay（M1 之后重新构建的）
cmake --build build --target ul_chain_replay_cpu -j8

# 1) 模型：D=8（速率匹配块上 D=4 会 CRC 失败，见 §5）
cd lib/phy/upper/ai_signal_processors/depth4/ai_train
~/ai_ce_work/venv/bin/python make_depth4_engine_vectors.py \
  --groups 8 --rounds 8 --count 1 --out /tmp/depth4_engine/g8d8
(cd /tmp/depth4_engine/g8d8 && xcrun coremlcompiler compile depth4_g8_d8.mlpackage .)

# 2) 回放（5000 尺子；脚本自动筛 TBS 261/262 + BG1）
~/ai_ce_work/venv/bin/python run_m2_replay.py \
  --corpus ../../../../lib/phy/upper/ai_signal_processors/test/ruler_s2_amc_5000_corpus \
  --index  ../../../../lib/phy/upper/ai_signal_processors/test/ruler_s2_amc_5000_index.csv \
  --model  /tmp/depth4_engine/g8d8/depth4_g8_d8.mlmodelc \
  --out    /tmp/m2_ruler.csv
```

环境由脚本设置：`OCUDU_DEPTH4_MODEL`、`OCUDU_DEPTH4_COMPUTE_UNITS=all`、`OCUDU_DEPTH4_STARTUP_GRACE_S=0`、
`OCUDU_DEPTH4_DEBUG=1`、`OMP_NUM_THREADS=1`；**串行**（不并发回放，depth3 的 −36 dB 假 SINR 教训同样适用）。

---

## 1. 输入

| 项 | 位置 | 说明 |
|---|---|---|
| 5000 尺子 | `lib/phy/upper/ai_signal_processors/test/ruler_s2_amc_5000_corpus/` + `_index.csv` | 10 000 文件；index 有 `unit,tb_bits,crc,sinr_db,iterations,slot,tbs_bytes` |
| 全腿捕获 | `~/ai_depth3/full_leg_measurement/corpus/corpus_s2_amc_ping_{1102a,1121a,1121b,1121c}/` + 对应 `dumps/.../index.csv` | 每腿 50 000；索引同上 |
| 经典参照 | 尺子 `_clean_cpu.csv` / 全腿 `dumps/.../index.csv` | 同一单元的 classic CRC；M2 不重跑 |
| replay 二进制 | `build/lib/phy/upper/channel_processors/ul_chain_replay_cpu` | 带 depth4 seam；记 sha256 |
| 模型 | `depth4_g8_d8.mlmodelc` | **D=8**；D=4 在速率匹配块上不够 |

★ 单元 = `corpus/<unit>.txt`（PDU 侧车）+ `.bin`（接收网格）；replay 的 `--out <prefix>` 会写
`<prefix>.txt`、`<prefix>.bin`、`<prefix>_h.bin`、`<prefix>_ce.txt`，用 `/tmp` 即可。

---

## 2. 资格：先看 index，再看 decoder gate

M2 的第一版只支持**一格**：

| 条件 | 取值 |
|---|---|
| TBS | **261 / 262 字节**（对应 K=2112 = 22×96） |
| BG | **BG1**（sidecar `ldpc_base_graph=1`） |
| `rv` / `new_data` | 0 / 1 |
| 解码器 gate | `full_length=6336`（Z=96）、`rm_length ≤ full_length`、`Nref=0` 或 ≥6336、`msg_length=2112`、CRC16/24A |
| 前端 | `--phy_pipeline cpu --pusch_receiver_backend classic`（B 腿） |

脚本先按 index 的 `tbs_bytes∈{261,262}` + sidecar 的 BG1/rv/new_data 过滤；解码器自己的
`depth4 gate:` 行再确认（`OCUDU_DEPTH4_DEBUG=1` 时打印）：

```
depth4 gate: model=1 new_data=1 bg=1 rv=0 full=6336 rm=2592 Nref=25344 msg=2112 crc=69665
```

`crc=69665` = `0x11021` = CRC16。`model=0` 表示 `OCUDU_DEPTH4_MODEL` 没加载成功。

---

## 3. 模型：D=8

- 构建：`make_depth4_engine_vectors.py --groups 8 --rounds 8 --count 1 --out /tmp/depth4_engine/g8d8`；
- 编译：`xcrun coremlcompiler compile depth4_g8_d8.mlpackage /tmp/depth4_engine/g8d8/`；
- 为什么不是 D=4：M1 的无噪声全码字 D=4 16/16，但**速率匹配块**（E=2592、6336 个码字位里 3744 个擦除）
  在 D=4 下 0/5 CRC 失败；D=8 7/7 通过（§5）。D=8 的时延约 8 ms 量级（D=4 实测 4.03 ms，D33），
  这是参考臂的代价，先记录。

---

## 4. 运行

### 4.1 脚本（推荐）

```bash
~/ai_ce_work/venv/bin/python run_m2_replay.py \
  --corpus <corpus dir> --index <index.csv> \
  --model  /tmp/depth4_engine/g8d8/depth4_g8_d8.mlmodelc \
  --out    <out.csv> [--limit N] [--all-units]
```

输出列：`unit,rc,status,replay_crc,tbs_bytes,tbs_bits,gate,model_crc,wall_s`；
`model_crc=1` 表示模型路径 CRC 通过（`last_depth4=true`）；`model_crc=0` 表示模型失败、回退经典；
`gate` 为空表示该单元不在 depth4 包络里。

### 4.2 单单元（调试）

```bash
OCUDU_DEPTH4_DEBUG=1 \
OCUDU_DEPTH4_MODEL=/tmp/depth4_engine/g8d8/depth4_g8_d8.mlmodelc \
OCUDU_DEPTH4_COMPUTE_UNITS=all OCUDU_DEPTH4_STARTUP_GRACE_S=0 \
build/lib/phy/upper/channel_processors/ul_chain_replay_cpu \
  <corpus>/<unit> --phy_pipeline cpu --pusch_receiver_backend classic --out /tmp/m2/<unit>/cap
```

`--out` 是**前缀**，不是目录；每单元一个目录。

---

## 5. M2 pilot 结果（2026-12-11）

| 输入 | eligible | gate | 模型 CRC OK | 回退 | replay CRC OK | 交付比特 |
|---|---|---|---|---|---|---|
| 5000 尺子 | 5 | 5 | **5** | 0 | 5 | 10 440 |
| 全腿 1121a（`--limit 20`） | 2 | 2 | **2** | 0 | 2 | 4 176 |
| 合计 | 7 | 7 | **7** | 0 | 7 | 14 616 |

- **D=8：7/7**；同一批 5 个尺子单元用 **D=4：0/5**（模型 CRC 失败、经典回退，replay CRC 仍 OK）。
- 5 个尺子单元：`cap_21776…`、`cap_55430…`、`cap_61604…`、`cap_79568…`、`cap_91609…`；
  TBS=261 B、BG1、64QAM、SNR 25.5–29.2 dB、`E=2592`、`filler=8`。
- 经典参照：尺子 `_clean_cpu.csv` 与 1121a index 对应单元均 `crc=OK`；M2 **不重跑经典**。

★ **覆盖很窄**：尺子 5/5000、1121a 2/50000。第一版只支持 Z=96/BG1/TBS 261；要扩大参考，
下一版包络要加更多 Z/BG（或换含 Z=96 的捕获）。这是"参考臂"的覆盖，不是 M2 的失败。

---

## 6. 判据与记录

| 指标 | 定义 |
|---|---|
| 交付比特 | Σ_{replay `crc=OK`} tbs_bytes×8（与 depth3 的尺子口径一致） |
| 模型覆盖率 | gate 命中 / 回放单元 |
| 模型成功率 | `model_crc=1` / gate 命中 |
| 回退率 | `model_crc=0` / gate 命中 |
| replay 一致 | 模型/回退后的 replay CRC 与经典 index 的 CRC 一致 |
| 时延 | `wall_s`（整跳）与模型 p50/p99（D=8，后续加） |

必须记录：二进制 sha256、模型 sha256、`OCUDU_DEPTH4_COMPUTE_UNITS`、单元表 sha256、是否并发（应为 0）。

---

## 7. 全量 / 全腿

```bash
# 5000 全量（只有 5 个 eligible，其余会被过滤）
~/ai_ce_work/venv/bin/python run_m2_replay.py --corpus <ruler_corpus> --index <ruler_index> \
  --model /tmp/depth4_engine/g8d8/depth4_g8_d8.mlmodelc --out /tmp/m2_ruler_full.csv

# 全腿 1121a（同样只有少数 eligible；先用 --limit 20 验证）
~/ai_ce_work/venv/bin/python run_m2_replay.py \
  --corpus ~/ai_depth3/full_leg_measurement/corpus/corpus_s2_amc_ping_1121a \
  --index  ~/ai_depth3/full_leg_measurement/dumps/corpus_s2_amc_ping_1121a/index.csv \
  --model  /tmp/depth4_engine/g8d8/depth4_g8_d8.mlmodelc --out /tmp/m2_1121a.csv
```

★ 若要更大的 M2 样本：先扩包络（更多 Z/BG），或从全腿里挑 Z=96 的单元；不要用"块数"，用交付比特。

---

## 8. 坑

| 坑 | 症状 | 避免 |
|---|---|---|
| 用旧 `ul_chain_replay_cpu` | 没有 depth4 gate/模型调用 | 先 `cmake --build build --target ul_chain_replay_cpu` |
| 用 D=4 模型 | 模型 CRC 0/5，全部回退 | 用 D=8；D=4 只适合 M1 全码字 |
| 忘了 `OCUDU_DEPTH4_MODEL` | `model=0`，全经典 | 脚本会设；单单元手动设 |
| 启动宽限 | 前 30 s 不触发 | 回放设 `OCUDU_DEPTH4_STARTUP_GRACE_S=0` |
| 并发回放 | 假 SINR/结果翻转 | 串行；`OMP_NUM_THREADS=1` |
| 用块数下结论 | 大块被低估 | 用交付比特（tbs_bytes×8） |
| 把 `gate` 当模型成功 | 只有 `model_crc=1` 才是模型成功 | 看 helper 行 |

---

## 9. 下一步

M2 通过后：**M3 attach**（B 腿 CPU 前端 + D=8 模型，`--phy_pipeline cpu --pusch_receiver_backend classic`）
与 **M4 iperf**（B 腿 vs C 腿 `--phy_pipeline npu` depth3 前端对照），记录覆盖率/回退率/整跳时延/吞吐；
D=8 的 ~8 ms 是参考臂的已知代价，P0 的 attach 仍以经典回退为安全网。
