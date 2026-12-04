# s2w2v1 训练集抽取策略（2026-12-04，**3× w2v3c**）

> **一句话**：s2w2v1 = **w2 + s2_amc 两个 Cap20 全库母集合并**（8,603,970 行；不同采集批次、无重复），
> 训练集按 **3× w2v3c（550,872 行）**抽取：**全带基座（~486K）+ 悬崖带（20K，4–5 PRB×24–26×256，`iterations 7–20` 优先）+
> hard（10K，7–10/11–15/16–20 3:2:1）+ >8 PRB（20K）+ easy 锚点（15K）**；用 **b18 + 掩码 SE（`--se-squeeze alloc`）**训练，
> 与排行榜 #5（`CeBd41_e80swa`，11,937,280）同构对比。

---

## 1. 为什么是 s2w2v1

| 数据/模型 | 问题 |
|---|---|
| w2v3c（183,624，Cap6）| 只有 `iterations<=6`；悬崖带（4–5×24–26）仅 95/319 |
| 259K mix（w2v3c 59K + v1 200K）| 77% 是 v1 老 leg，偏置大；只适合窄带专家 |
| 从零专家（v1 200K）| −18%；无 w2v3c 全带先验 |
| #4-FT（259K 窄带微调）| 窄带 +0.12%，宽带 −1.35% |

**Cap20 的 w2 + s2_amc 母集**把 `iterations 7–20` 的 CRC-OK 样本保留下来（悬崖带 149,161，hard 13,574）；
s2w2v1 就是围绕“**全带基座 + 悬崖带**”重抽，规模定在 w2v3c 的 **3×**，便于与 #5 做干净的数据规模对照。

---

## 2. 数据源（两个 Cap20 母集，不重复）

| 母集 | npz | 行数 | 悬崖带（4–5×24–26×256）| 其中 hard（7–20）|
|---|---|---|---|---|
| `/mnt/corpus/datasets_full_w2` | 240 | 3,110,336 | 8,272 | 895 |
| `/mnt/corpus/datasets_full_s2_amc` | 968 | 5,493,634 | 140,889 | 12,679 |
| **s2w2v1（合并）** | **1,208** | **8,603,970** | **149,161** | **13,574** |

- 两个母集是**不同采集批次**，按用户确认**不存在重复样本**，不需要跨集去重；
- 字段：`X, H, bits, tb_bits, nof_bits, nof_tb_bits, alloc_first_prb, alloc_nof_prb, dmrs_bitmap, qm, snr_nominal,
  rnti, n_id, rv, uci_*, iterations, iterations_max, source, unit`；
- 难度：`iterations 1–6` = easy，`7–10 / 11–15 / 16–20` = hard 三档；`iterations>iterations_max` 的失败样本排除。

---

## 3. 3× 预算与构成（**550,872 行**）

| 层 | 数量 | 说明 |
|---|---|---|
| **A. 全带基座** | **485,872** | 全 qm（QPSK/16/64/256）、全 PRB（1–51）；按 w2v3c 的 qm/PRB/SNR 分布抽 |
| **B. 悬崖带** | **20,000** | 256QAM×4–5 PRB×24–26 dB；其中 `iterations 7–20` ≥50%（~10K）|
| **C. Hard 带** | **10,000** | 全 PRB/全 SNR 的 `iterations 7–10/11–15/16–20`，3:2:1 |
| **D. >8 PRB** | **20,000** | 256QAM 9–51 PRB，按 w2v3c 的 >8 分布；防宽带遗忘 |
| **E. Easy 锚点** | **15,000** | `iterations 1–6`，不重复 |
| **合计** | **550,872** | **= 3× w2v3c（183,624）** |

- 3× = **550,872**，只占 s2w2v1 母集 8,603,970 的 **6.4%**；
- 若 3× 仍不够，可扩到 5×（~918K，占 10.7%），但先验证 3×。

---

## 4. 112 分箱（PRB×SNR）与配额

- **分箱**：PRB（1–51）× SNR 6 带（`<20, 20–22, 22–24, 24–26, 26–28, 28+`）；窄带（≤8）与宽带（>8）分开；
- **目标量**：每箱 = 该箱在 w2v3c（部署分布）中的占比 × 3× 预算；
- **悬崖箱**（4–5×24–26）额外 **×5–10**；
- **hard 箱**（`iterations 7–20`）在悬崖箱内再 **×2**；
- **小箱保底**：PRB 21/23/26/28 等稀有宽度设绝对下限；
- **上限**：单箱 ≤ 该箱可用样本；不够时用相邻箱补。

---

## 5. 抽取步骤

1. **扫描**（已完成）：`(PRB, SNR带, qm, iterations带, source)` 的可用量在 `/tmp/w2_scan.json`、`/tmp/s2_amc_scan.json`；
2. **配额**：按 §3/§4 算每箱目标；`min(可用, 目标)`；缺口用相邻箱补；
3. **easy/hard 分层**：同一箱内按 1–6 / 7–10 / 11–15 / 16–20 分层；
4. **去重**：同一母集内按 `unit` 去重；两个母集之间**不去重**（不同批次）；
5. **输出**：`datasets_s2w2v1/{X,H,bits,...,iterations,iterations_max,units}` + `manifest.json` + `selection.csv`；
6. **校验**：qm/PRB/SNR/iterations 分布 vs 目标；4–5×24–26 的 hard 比例；1,956 个 256QAM≤8 的覆盖；与 w2v3c 的部署分布对比。

---

## 6. 与其他数据集的关系

| 数据集 | 定位 |
|---|---|
| w2v3c（183K）| 旧 Cap6 全带基座（对照）|
| 259K mix | w2v3c 窄带 59K + v1 老 leg 200K（窄带微调）|
| 150K target | 窄带专家（从 259K 裁）|
| **s2w2v1（3× = 550,872）** | **Cap20 全带 + 悬崖/hard 重采样，用于全带模型** |

---

## 7. 训练配置（与 #5 同构对比）

- **网络**：b18（18 块、c32、dense、`--dense-skip-entry`），与 #5（`CeBd41_e80swa`）同构；
- **SE**：`--se --se-squeeze alloc`（A1 掩码 SE，已实现）；
- **数据**：s2w2v1 3×（550,872）；
- **对比口径**：全带 5,000（目标 ≥ #5 的 11,937,280）、1,956 桶/全带（目标 ≤0.3% vs #5 的 2.16%）、时延（b18 ~260 µs）；
- **公平性**：同结构、同 SE、同 5,000 尺子、同 203 二进制；变量是数据量（183K vs 550K）。

---

## 8. 工具链与实测回填

### 8.1 工具链（谁在什么阶段做了什么）

| 阶段 | 工具/脚本 | 位置 | 作用 |
|---|---|---|---|
| **母集扫描** | `scan_w2.py` / `scan_s2_amc.py`（numpy）| 211 的 `/tmp/` | 只读元数据（`qm`/`alloc_nof_prb`/`snr_nominal`/`iterations`/`source`），统计 PRB×SNR×qm×iterations 的可用量；输出 `/tmp/w2_scan.json`、`/tmp/s2_amc_scan.json` |
| **配额与抽取** | `make_s2w2v1.py`（numpy）| `doc_chinese/depth3_llr_ai/work_tmp/analysis/` | 按 3× 预算和 PRB×SNR 分箱配额，从 w2 + s2_amc 的 8.6M 行选 550,872；用 `np.lib.format.open_memmap` 逐数组写 `X/H/bits/.../iterations/units`，并写 `manifest.json` + `selection.csv` |
| **运行** | `ssh nuc5GC` + `scp` + `nohup python3 make_s2w2v1.py` | 211 | 后台运行；日志 `~/work/ai_phy_train/logs/make_s2w2v1.log` |
| **校验** | `python3` + `numpy`（读回输出数组）| 211 | 总行数、各层量、`qm`/`prb`/`snr`/`iterations` 分布、悬崖 hard 比例、1,956 单元覆盖 |
| **训练** | `train_depth3.py`（b18 + `--se-squeeze alloc`）| `lib/phy/upper/ai_signal_processors/depth3/ai_train/` | 用 s2w2v1 训练全带模型 |
| **桶导出** | `make_bucket_bundle.sh`（8 宽度）| `doc_chinese/depth3_llr_ai/` | 导出 108–612 的 8 个桶 |
| **测量** | `measure_arm.py`（203 官方二进制）| `doc_chinese/depth3_llr_ai/` | 5,000 全带 + 1,956 桶/全带 |

### 8.2 实测回填（抽取进行中，待完成）

| 项 | 值 |
|---|---|
| 抽取脚本 | `doc_chinese/depth3_llr_ai/work_tmp/analysis/make_s2w2v1.py` |
| 扫描脚本 | `/tmp/scan_w2.py`、`/tmp/scan_s2_amc.py`（211）|
| 产物路径（211）| `~/work/ai_phy_train/data/datasets_s2w2v1` |
| 总行数 | **532,426**（选中；目标 550,872，少 3.3%）|
| 全带基座 / 悬崖 / hard / >8 / easy | 待填（目标 485,872 / 20K / 10K / 20K / 15K）|
| 悬崖 hard 比例 | 待填（目标 ≥50%）|
| 与 w2v3c 的分布偏差 | 待填 |
| 状态 | 2026-12-04 16:00 抽取运行中（`X.npy` 21 GB / 约 66 GB）|
