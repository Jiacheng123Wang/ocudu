# w2v4 训练集抽取策略（2026-12-04）

> **一句话**：w2v4 是给**全带模型**用的训练集 —— 从 **Cap20 的 w2 母集**（`/mnt/corpus/datasets_full_w2`）重新抽，
> 目标 = **全带基座（全调制/全宽度）+ 悬崖带（4–5 PRB×24–26×256QAM，`iterations 7–20` 优先）+ easy/hard 平衡 +
> 按部署分布的 PRB×SNR 分箱配额**；不是窄带为主，也不是 v1 老 leg 全量。
>
> **本文是“怎么抽”的策略记录**；执行脚本、产物路径与实测分布补在本文件末尾（§8 留白，抽完回填）。

---

## 1. 为什么需要 w2v4

| 数据/模型 | 问题 |
|---|---|
| w2v3c（183,624，Cap6）| 只有 `iterations<=6` 的样本；悬崖带（4–5×24–26）样本极少（95/319）|
| 259K mix（w2v3c 59K + v1 200K）| 77% 是 v1 老 leg，偏置大；只适合窄带专家，不适合全带 |
| 从零专家（v1 200K）| −18%；没有 w2v3c 全带先验 |
| #4-FT（259K 窄带微调）| 窄带 +0.12%，宽带 −1.35%（51 PRB −45,136）⇒ 全带模型必须保留宽带数据 |

**Cap20 母集新增了 `iterations 7–20` 的 CRC-OK 样本**——经典链也吃力、但标签可信的“悬崖”样本；w2v4 就是围绕它们重抽。

---

## 2. 数据源与字段

| 项 | 值 |
|---|---|
| 母集 | `/mnt/corpus/datasets_full_w2`（Cap20，240 个 npz，145 GB）|
| 字段 | `X, H, bits, tb_bits, nof_bits, nof_tb_bits, alloc_first_prb, alloc_nof_prb, dmrs_bitmap, qm, snr_nominal, rnti, n_id, rv, uci_*, iterations, iterations_max, source, unit` |
| 旧 w2v3c | `datasets_train_w2v3c`，183,624（qm 32K/32K/32K/87.6K；PRB 1–51；**无 `iterations`**）|
| 难度字段 | `iterations`（实际迭代次数）、`iterations_max`（该样本上限）；`iterations 1–6` = easy，`7–20` = hard/悬崖 |

**标签判据**：只保留 CRC-OK（`iterations<=iterations_max` 且样本已入母集）；`iterations>iterations_max` 的失败样本排除。

---

## 3. w2v4 的构成（目标 ~200K）

| 层 | 内容 | 目标量 | 说明 |
|---|---|---|---|
| **A. 全带基座** | 全 qm（QPSK/16/64/256）、全 PRB（1–51）| **~150K** | 按 w2v3c 的 qm/PRB 分布抽；保证宽带不掉 |
| **B. 悬崖带** | 256QAM × 4–5 PRB × 24–26 dB | **~20K** | 其中 `iterations 7–20` ≥50%；相对 A 中该格 5–10× |
| **C. Hard 带** | `iterations 7–10 / 11–15 / 16–20` | **~10K** | 全 PRB/全 SNR；按 3:2:1 配 |
| **D. Easy 带** | `iterations 1–6` | **~15K** | 只做锚点，不重复 |
| **E. HARQ/self** | `source=harq` 10–15%；self≥4 约 10% | 含在 A–D 内 | 不再 50% HARQ |
| **F. >8 PRB** | 256QAM 9–51 PRB | **~20K** | 按 w2v3c 的 >8 分布；防宽带遗忘 |

**合计约 200–215K**：全带基座 ~70%，悬崖/hard ~15%，>8 PRB ~10%，easy ~7%。

---

## 4. 112 分箱（PRB×SNR）与配额

- **分箱**：PRB（1–51）× SNR 6 带（`<20, 20–22, 22–24, 24–26, 26–28, 28+`）；窄带（≤8）与宽带（>8）分开统计；
- **目标量**：每个箱 = 该箱在 w2v3c（部署分布）中的占比 × 总预算；
- **悬崖箱**（4–5 PRB×24–26）额外 **×5–10**；
- **hard 箱**（`iterations 7–20`）在悬崖箱内再 **×2**；
- **小箱保底**：PRB 21/23/26/28 等稀有宽度设绝对下限，避免被大箱淹没；
- **上限**：单箱不超过该箱可用样本；不够时用相邻箱补。

---

## 5. 抽取步骤

1. **扫描**：统计 `(PRB, SNR带, qm, iterations 带, source)` 的可用样本数；
2. **配额**：按 §4 算每箱目标；`min(可用, 目标)`；缺口用相邻箱补；
3. **easy/hard 分层**：同一箱内按 `iterations` 分层（1–6 / 7–10 / 11–15 / 16–20）；
4. **去重**：同一 `unit` 不重复（悬崖箱可显式上采样，但要在 manifest 记录倍数）；
5. **输出**：`datasets_w2v4/{X,H,bits,tb_bits,nof_bits,nof_tb_bits,alloc_first_prb,alloc_nof_prb,dmrs_bitmap,qm,snr_nominal,rnti,n_id,rv,uci_*,iterations,iterations_max,units}` + `manifest.json` + `selection.csv`；
6. **校验**：
   - qm/PRB/SNR/iterations 分布 vs 目标；
   - 4–5×24–26 的 hard 比例；
   - 1,956 个 256QAM≤8 单元的覆盖；
   - 与 w2v3c 的部署分布对比。

---

## 6. 与其他数据集的关系

| 数据集 | 定位 |
|---|---|
| w2v3c（183K）| 旧 Cap6 全带基座（对照）|
| 259K mix | w2v3c 窄带 59K + v1 老 leg 200K（窄带微调用）|
| 150K target | 窄带专家用（从 259K 裁）|
| **w2v4** | **Cap20 全带 + 悬崖/hard 重采样，用于全带模型** |

---

## 7. 配套：模型侧的两个开关

- **A1 掩码 SE**（已实现，`--se-squeeze alloc`）：让桶的 SE 门控与 W 无关；
- **A3 宽度抖动**（待实现）：训练时随机 W，让训练图 = 部署桶图；
- w2v4 解决“数据覆盖”，A1/A3 解决“桶 vs 全带”，两者不互相替代。

---

## 8. 实测回填（待补）

> 抽完 w2v4 后在此记录：总行数、各层实际量、PRB/SNR/iterations 分布、与目标的偏差、脚本路径、commit。

| 项 | 值 |
|---|---|
| 抽取脚本 | `doc_chinese/depth3_llr_ai/work_tmp/analysis/make_w2v4.py`（待建）|
| 产物路径（211）| `~/work/ai_phy_train/data/datasets_w2v4`（待建）|
| 总行数 | 待填 |
| 悬崖带 hard 比例 | 待填 |
| 与 w2v3c 的分布偏差 | 待填 |
