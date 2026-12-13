# 难样本（hard sample）捞回方案（2026-12-13）

> **一句话**：hard 样本 = **LDPC 解出需要 21–200 轮**的 CRC-OK 样本。cap 20 解不出的单元里，只有
> **`decode-failed` 的 RV0 首传**值得重试；`no-buffer` 重传是 donor，不参与。重试分两条路：**有 HARQ 重传就软合并**，
> **没有就单独 cap 200 重放**；结果按"谁解出的 + 迭代数"分成四类，迭代数写进母集，后处理时能区分真 hard 与"漏掉的 cap-20 样本"。

---

## 1. 定义与分类

| 类别 | 判定 | 是否入母集 | 说明 |
|---|---|---|---|
| **hard self** | 无重传，单独 cap 200 解出，`iterations_max > 20` | ✅ | 首传自己需要 21–200 轮 |
| **hard harq** | 有重传，软合并解出，`iterations_max > 20` | ✅（harq）| 合并需要 21–200 轮 |
| **missed cap-20 harq** | 有重传，软合并解出，`iterations_max ≤ 20` | ✅（harq）| cap 20 本应解出却被漏掉，是**遗漏样本**，不是 hard |
| **missed cap-20 self** | 无重传，单独解出，`iterations_max ≤ 20` | ✅（self）| 同上，属遗漏 |
| **still KO** | 两条路都失败 | ❌ | 写入新的 `index_ko.csv` |

- **hard 的判据用 `iterations_max`**（TB 内最坏码块），不是 `iterations` 均值：多码块 TB 的均值常 <21，用均值会误杀；
- 母集每条样本都带 `iterations` 与 `iterations_max`，所以"真 hard"与"漏掉的 cap-20"在母集里**天然可分**，不影响后续抽取。

### 1.1 为什么 no-buffer 不参与（重要）

NR 的 HARQ-IR 中，重传按 **RV** 从循环缓冲区取比特：rv=0 含约 79% 系统比特，rv=1 约 7.8%，rv=2 约 0.0%。
因此 **RV1/2/3 单独解码在低 SNR 下信息量不足**，必须与 RV0 做 LLR 软合并（等效码率下降）才能解。
`no-buffer` 判决的真实含义是"单独重放这次接收时，软缓冲里没有它的 RV0"；它与 RV0 **共享同一个 TB**，
在链回放里只能当 **donor**（提供 LLR / 参与合并），**本身不能成为样本**。
→ 候选池只取 `reason = decode-failed`（new_data=1、rv=0）的行。

---

## 2. 现状与数据事实

| 事实 | 数值 |
|---|---|
| Mac 批次 3 腿（1213a/b/c）| KO 7 307；其中 `decode-failed` 36 / 17 / 159；重放后 hard **2 个**（b: self 33/65；c: self 12/35）|
| w2 低 SNR 试点腿（`w2_harq_QPSK_ping_clip_1029g`, 3.86 dB）| KO 708；`decode-failed` **131**；cap 200 单独+链回放后 **0 恢复**（183 条链，52 条写成 bits，但候选都不在其中）|
| 211 已归档 | 采集 643 腿（w2 60 / s2_amc 132 / s2_mcs 451），dump 归档同数；母集 25.16M 样本 |
| 一次 cap 200 链回放的开销 | 小腿 ~10–40 s；5 万单元的大腿 ~1–3 min（14 路）|
| 单腿端到端（解包+重放+组装+建库）| **4–6 min**（解包 ~50 s 占大头）|

**结论**：恢复率由**采集本身的 SNR/链路条件**决定，不保证每腿都有；必须**先筛腿**（KO 里 `decode-failed` 多、
平均 SNR 低的腿优先），并按"每腿先估算候选数"控制成本。

---

## 3. 每腿流程（7 步）

```
0. 选腿       按 平均SNR↑/decode-failed 数↓ 排序
1. 解包       采集 tar.gz → work/cap/<leg>；dump tar.gz → work/dump
2. 取候选     index_ko.csv 中 reason=decode-failed（且 new_data=1）
3. 判链       候选在 dump 的 chain_iters.csv 里 chain_len>1？
                 ├─ 是 → 4a 链回放 cap 200（共享软缓冲，整条链）
                 └─ 否 → 4b 单独 cap 200 重放（--stage units，只放候选单元）
4. 分类       解出？→ 比 iterations_max 与 20：>20 = hard；≤20 = missed cap-20
5. 组装       hard dump：index.csv / index_self / index_harq_only / index_ko（仍 KO）/ units.txt / tb/
6. 质量闸     provenance + tbs/块尺寸（"第二道闸"）；不通过则拒绝该腿
7. 建库+审计  建到 datasets_full_<corpus>_hard；audit_dataset_vs_dump 逐行核对；记录 CSV
```

### 3.1 与现有工具的关系

| 步骤 | 工具 | 位置 |
|---|---|---|
| 解包/重放/组装/建库 | `hard_mine_211.sh`（驱动）| 211 `~/hard_mine_211.sh`（待入库）|
| 候选分类+组装 | **`hard_mine.py`** | `ai_train/`（已提交 `e1ee23ee1a`）|
| 单独重放 | `dump_tb.sh --stage units` + `OCUDU_REPLAY_DEC_ITERATIONS=200` | `ai_train/` |
| 链回放 | `dump_harq_chains.py --tb-out` （cap 200）| `ai_train/` |
| 质量闸 | `check_provenance.py`（`--drop-unproven` 可选）| `ai_train/` |
| 建库 | `build_mother_set.sh` | `ai_train/` |
| 审计 | `audit_dataset_vs_dump.py` / `audit_mother_set.py` | `ai_train/` |

---

## 4. 产物与命名

```
/mnt/corpus/hard_<corpus>/
  tb_<leg>/                 # 组装的 hard dump（index.csv、index_self/harq_only/ko、units.txt、tb/）
  chains/tb_<leg>/          # cap 200 链回放明细 chain_iters.csv + 写出的 bits
  ko/tb_<leg>/              # cap 200 单独重放（仅 decode-failed 候选）
/mnt/corpus/datasets_full_<corpus>_hard/
  <leg>_<MOD>_<self|harq>.npz
  _manifest_<leg>.csv
```

- **hard dump 的 `index_ko.csv`** 语义：本腿 `decode-failed` 候选里，cap 200 后**仍未解出**的单元；
- 母集文件名与普通母集同构，`iterations`/`iterations_max` 区分 hard 与 missed；
- 命名建议：`datasets_full_w2_hard`、`hard_w2`（与现有 `datasets_full_*` 并列，不混）。

---

## 5. 规模、优先级与预算

| 阶段 | 范围 | 预计 |
|---|---|---|
| P0 工具就绪 + 复核 | 3 腿（Mac 已有产物）| 已完成（2 个 hard）|
| P1 w2 低 SNR 腿 | 先 10 腿，按试点校准恢复率 | 10 × ~5 min ≈ **1 h** |
| P2 w2 全量 | 60 腿 | 5–6 h |
| P3 s2_amc 低 SNR 腿 | 先 20 腿 | ~2 h |
| P4 s2_mcs 低 SNR 腿 | 按 KO 统计筛 50–100 腿 | 4–10 h |

**选腿指标**（建库前先算，避免白跑）：
1. 平均 `snr_nominal` 低（<12 dB 优先）；
2. `decode-failed` 数多（>100 优先）；
3. 排除候选为 0 的腿（如试点腿只有 131 个候选但 0 恢复，需按恢复率动态止损）。

---

## 6. 质量闸（不通过不许建库）

| 闸 | 检查 |
|---|---|
| 来源 | 每条样本必须能溯源到**本次 cap 200 的 CRC-OK 解码**（单独或链合并），hard dump 由 `hard_mine.py` 保证 |
| 尺寸 | `tb_bits == tbs_bytes × 8`（tbs 已知时）|
| 块一致 | npz 的 packed TB 与 `tb/<unit>.bits` 逐字节一致（建库后审计）|
| 分类正确 | `iterations_max > 20` → hard；否则 missed；两者都保留但可区分 |

---

## 7. 已知限制与风险

1. **确定性**：同一单元 cap 20 与 cap 200 的判决可能不同（已验证：链回放记录的解码 hop/迭代数会变），
   `missed cap-20` 类样本正是由此产生；这类样本合法，但要在母集里可识别（靠迭代数）。
2. **211 上的 live 数据**：归档采集里有 `tb_live`（gNB 实时解码），链回放可用；但**不保证**每个候选都有 live 行，
   以便宜为主，provenance 以链回放/单独重放为准。
3. **恢复率不可预期**：试点腿 131 候选 → 0；Mac 腿 159 候选 → 1。必须按腿预算并动态止损（每腿最多 ~10 min）。
4. **磁盘**：逐腿解包（3–5 GB/腿）+ hard 母集（样本少，百 MB 级）；`/mnt/corpus` 余 493 GB 足够。
5. **不要**把 no-buffer 单元当候选（会浪费时间且产生错误标签）。

---

## 8. 验收标准（每阶段）

- 每腿：候选数、四类计数、still-KO 数写入 `hard_mine.log`；
- 建库后：`check_provenance` 通过、`audit_dataset_vs_dump` 0 问题；
- 汇总表：`hard_recovery.csv`（leg, candidates, hard_self, hard_harq, missed_self, missed_harq, still_ko, build_ok）。

---

## 9. 待决问题

1. `missed cap-20` 样本是否并入**普通母集**（而非 hard 母集）？建议：并入普通母集（它们本来就是正常样本），
   hard 母集只放 `iterations_max > 20` 的。
2. cap 是否固定 200？可选 256/300 观察恢复率与迭代分布（更慢）。
3. 是否对 hard 样本**做单独审计**（与普通母集分离）？建议：是，`audit_dataset_vs_dump` 已可复用。
4. 211 上驱动脚本 `hard_mine_211.sh` 是否入库（建议放入 `ai_train/` 或 `work_tmp/`）。
