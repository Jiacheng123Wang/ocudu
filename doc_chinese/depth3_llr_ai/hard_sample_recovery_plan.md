# 难样本（hard sample）捞回方案（2026-12-14 更新）

> **一句话**：hard 样本 = **LDPC 解出需要 21–200 轮**的 CRC-OK 样本。cap 20 解不出的单元里只有 **`decode-failed` 的
> RV0 首传**值得重试；`no-buffer` 重传**从不单独 replay**（它单独解不出），只在候选所在的**链**里作为软合并成员参与。
> 结果按"谁解出的 + 迭代数"分类，`iterations_max` 进母集，可区分真 hard 与"漏掉的 cap-20 样本"。

---

## 1. 定义与分类

| 类别 | 判定 | 入 hard 集 | 说明 |
|---|---|---|---|
| **hard self** | 无重传，单独 cap 200 解出，`iterations_max > 20` | ✅ | 首传自己需要 21–200 轮 |
| **hard harq** | 有重传，软合并解出，`iterations_max > 20` | ✅（harq）| 合并需要 21–200 轮 |
| **missed cap-20 self / harq** | cap 200 解出但 `iterations_max ≤ 20` | ❌（只计数）| 属"漏掉的 cap-20 样本"，按 2026-12-14 决定**不并入** |
| **still KO** | 两条路都失败 | ❌ | 写进新的 `index_ko.csv` |

判据用 **`iterations_max`**（TB 内最坏码块）：多码块 TB 的均值常 <21，用均值会误杀。

### 1.1 为什么 no-buffer 不参与，但链里必须有它

NR 的 HARQ-IR 中 rv=0 含约 79% 系统比特、rv=1 约 7.8%、rv=2 约 0.0%。**RV1/2/3 单独解码信息量不足**，
必须与 RV0 做 LLR 软合并才能解；`no-buffer` 判决的含义就是"单独重放时软缓冲里没有它的 RV0"。
它和 RV0 共享同一个 TB，所以：

- **不当候选、不单独 replay**（单独 replay 也只会被 harness 拒绝）；
- 但在**候选所在的链**里，它是必要的合并成员——没有这些 LLR，候选链解不出来。

因此链回放的输入是"**候选所在的整条链**"，不是"只放候选那一个单元"。

---

## 2. 现状与数据事实（2026-12-14）

| 事实 | 数值 |
|---|---|
| Mac 批次 3 腿 | KO 7 307；decode-failed 36/17/159；重放后 hard **2**（b: self 33/65；c: self 12/35）|
| w2 10 腿试点 | 7 508 候选 → **300 hard**（9 self/291 harq）；过闸建库 192；耗时 73 min（7.3 min/腿，旧流程）|
| w2 单腿复测（新流程）| `16QAM_ping_1030a`：1 062 候选；链回放 index 100 000 → **5 036（5%）**；hard **71**（与全量回放一致）；**6 min/腿** |
| 闸拒绝的原因 | `pilot_ls_ratio < 0.75 at <0 dB` 为主：负 SNR 处相关性天然塌到 0.5–0.75，闸无法区分"太吵"与"配对错"→ 拒绝 |
| 211 归档 | 采集 643 腿（w2 60 / s2_amc 132 / s2_mcs 451），dump 归档同数 |

---

## 3. 每腿流程（8 步）

```
0. 选腿        按 平均SNR↑ / decode-failed 数↓ 排序；候选=0 的腿直接跳过
1. 解包        采集 tar.gz → work/<leg>/cap；dump tar.gz → work/<leg>/dump（跑完即删）
2. 取候选      index_ko.csv 中 reason=decode-failed 且 new_data=1（RV0）
3. 过滤链      filter_index_by_candidates.py：按 (rnti,harq) + frame 坐标重建链，
               只保留含候选的链（+ 候选 slot 起 400 slot 的同进程窗口）；
               index 行从 10 万级降到 5% 左右
4. 单独重放    只对候选本身（--stage units，cap 200）：可能解出 self-hard
5. 链回放      对过滤后的 index（cap 200，--tb-out 写 bits）：可能解出 harq-hard
6. 组装        hard_mine.py --hard-only：只保留 iterations_max>20；同时写新的 index_ko.csv
               并 stamp 分区文件比 index.csv 新（否则 builder 会重跑标注把 harq 重标成 self）
7. 建库        build_mother_set.sh + GATE_LOG + KEEP_GATED=1：
               被观测级闸拒绝的样本以 gate_ok=0 保留（不丢、也不混入可认证集）
8. 合并+审计   merge_hard_samples.py 按 (群体, gate_ok) 拆分；audit_dataset_vs_dump 逐行核对
```

### 3.1 工具与位置

| 步骤 | 工具 | 备注 |
|---|---|---|
| 过滤链 | `filter_index_by_candidates.py` | 按 frame*20+slot%20 排序（与 `build_chains` 一致），否则会丢样本 |
| 单独重放 | `dump_tb.sh --stage units`（`OCUDU_REPLAY_DEC_ITERATIONS=200`）| 只放 decode-failed 候选 |
| 链回放 | `dump_harq_chains.py --tb-out`（cap 200）| 输入为过滤后的 index |
| 分类+组装 | `hard_mine.py --hard-only` | 四类结果 + 新 index_ko |
| 建库 | `build_mother_set.sh` + `--keep-gated`/`--gate-log` | 闸拒绝保留并打标 |
| 合并 | `merge_hard_samples.py` | 输出 `hard_samples_<pop>.npz` 与 `_lowSnr.npz` + manifest |
| 审计 | `audit_dataset_vs_dump.py` / `audit_mother_set.py` | 逐行/逐文件 |
| 批次驱动 | `hard_batch.sh` | 12 job、nice 10；临时目录逐腿删除 |

---

## 4. 产物与命名

```
/mnt/corpus/datasets_w2s3_hard/
  hard_samples_self.npz            # gate_ok=1，self hard
  hard_samples_harq.npz            # gate_ok=1，harq hard
  hard_samples_self_lowSnr.npz     # gate_ok=0（负 SNR 尾巴，闸无法认证）
  hard_samples_harq_lowSnr.npz     # gate_ok=0
  _manifest.csv                    # leg, population, gate_ok, unit, modulation, iterations,
                                   # iterations_max, nof_tb_bits, snr_db —— 逐样本可溯源
/mnt/corpus/hard_<corpus>/         # 逐腿 hard dump（index.csv、index_ko、tb/、chains/）
```

- **一个群体一个文件**（不再每腿一个 npz）；
- `gate_ok=0` 的样本单独放，训练侧可自行决定是否使用；
- hard dump 的 `index_ko.csv` = 本腿候选里 cap 200 后仍未解出的单元。

---

## 5. 规模与预算（按 6 min/腿）

| 批次 | 腿数 | 预计 |
|---|---|---|
| w2 全量 | 60 | **~6 h** |
| s2_amc | 132 | ~13 h |
| s2_mcs | 451 | ~45 h |

---

## 6. 质量闸

| 闸 | 检查 | 失败处理 |
|---|---|---|
| 来源 | 样本必须来自本次 cap 200 的 CRC-OK 解码（单独或链合并）| hard_mine 保证 |
| 尺寸 | `tb_bits == tbs_bytes×8` | 拒 |
| 块一致 | npz packed TB 与 `tb/<unit>.bits` 逐字节一致 | 审计拒 |
| 观测级闸 | `pilot_ls_ratio` 分段下限、`delta ∈ [−12,+40] dB` | **保留但标 gate_ok=0**（不混入可认证集）|

---

## 7. 已知限制（负 SNR 是唯一的真问题）

- 闸在 <0 dB 段失去区分力：正常样本的相关性也会塌到 0.5–0.75 → 一律 gate_ok=0；
- 因此 hard 集会分成"可认证"与"low-SNR"两份，使用方需知情；
- 链回放的迭代数会因 cap 不同而变化（同一链 cap 20 记录 2 轮、cap 200 记录 45 轮），所以"missed cap-20"类由迭代数识别；
- 逐腿解包 3–5 GB，必须跑完即删。

---

## 8. 验收标准

- 每腿记录：候选数、hard_self、hard_harq、missed、still_ko、build_ok（`~/hard_recovery_<corpus>.csv`）；
- 合并后：`audit_mother_set.py` 0 问题；manifest 行数 = 各 npz 行数之和；
- 每批结束给出：可认证 vs low-SNR 的比例、迭代分布、按腿/调制的统计。

---

## 9. 已决与待决

| 项 | 决定 |
|---|---|
| missed cap-20 是否并入母集 | **不并入**（只计数）|
| no-buffer 是否 replay | **不**；只作为候选链成员参与合并 |
| 低 SNR（gate 拒绝）样本 | **保留在 `*_lowSnr.npz`**，manifest 标 `gate_ok=0` |
| 链回放范围 | 只回放候选所在链（+400 slot 窗口）|
| 驱动脚本 | 已入库（`hard_batch.sh` 等）|
