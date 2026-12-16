# 难样本（hard sample）捞回方案（2026-12-16 更新：air-HARQ 优先）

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

> **2026-12-16 补充**：空口 gNB 的 LDPC 迭代上限是 **6**（`OCUDU_HELENA` 默认）。6 轮内 CRC-KO 的 TB，gNB 会调度
> HARQ 重传。因此 `iterations_max > 6` 只是"空口会失败"，并不自动等于 self-hard：**只要有重传，优先按 HARQ 合并
> 解码来标**（见 §10）。真正的 self-hard 只存在于"没有重传"的极少数单元。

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


---

## 10. air-HARQ 优先规则（2026-12-16，适用于两条流程）

### 10.1 为什么

空口 gNB 用 **cap 6** 解码（`OCUDU_HELENA` 默认）；6 轮内 CRC-KO 的 TB，gNB 会调度 HARQ 重传。用 cap 200 做 dump 时，
这类首传可能"自己"在第 45 轮解出，被标成 **self-hard**；但在空口它本来要靠**合并解码**（与重传的 LLR 相加）才能解，
且合并后往往只需几轮（**harq-easy**）。同一 TB 若同时存在 self-hard 与 harq-easy 两种表示，应保留 **harq 合并** 的那一份。

### 10.2 判定（对每条有重传链的首传 `H`）

| 条件 | 标签 | `iterations` / `iterations_max` 来源 |
|---|---|---|
| `H` 自身 ≤6 轮解出 | **self**（easy）| 自身 |
| `H` 自身 >6 轮且**无**重传链 | **self-hard**（稀少）| 自身 |
| `H` 自身 >6 轮、有重传链，**cap 6 链回放**能解 | **harq-easy** | 链回放（≤6）|
| `H` 自身 >6 轮、有重传链，cap 6 不能解，**cap 200 链回放**能解 | **harq-hard** | 链回放（>6）|
| 链回放也解不出 | 保留 **self**（或 KO）| 自身 |

> 这一规则对**回头挖掘**（从旧的 cap-20 dump 找 21–200 轮样本）同样适用：找到的 self-hard 候选如果有重传链，
> 先做 cap 6 合并判定；能合并解出就按 harq-easy 入集，不要再标 self-hard。

### 10.3 实现

| 工具 | 作用 |
|---|---|
| `dump_harq_chains.py --include-ok-heads` | 链回放时也包含"首传自解"的链（默认会跳过它们）|
| `prefer_harq.py --dump <dump> --corpus <leg> --binary <replay> --air-cap 6 --cap 200` | 读 `index_self.csv` 中 `iterations_max>6` 且有重传链的行；先 cap 6 再 cap 200 链回放；把能合并解出的行从 `index_self.csv` 移到 `index_harq_only.csv`（`label_from=harq`、`donor=decoded_unit`、`iterations*` 取链回放值），并为分区文件设置比 `index.csv` 更新的修改时间（否则 builder 会重跑标注）|
| `harq_backfill.py`（尺寸校验）| 链回放的块大小必须等于首传的 tbs（否则丢弃该标签；leg 1213d 曾因此被 provenance 闸拒）|

### 10.4 实测（1213a–1213e，重做后）

| 腿 | 重做前 self `it_max>6` | 重做后 self `it_max>6` | harq-easy | harq-hard |
|---|---:|---:|---:|---:|
| 1213a | 502 | **11** | 491 | 0 |
| 1213b | 904 | **22** | 2392 | 71 |
| 1213c | 1039 | **29** | 2786 | 6 |
| 1213d | 953 | **40** | 2013 | 13 |
| 1213e | 535 | **22** | 1157 | 19 |

→ 绝大多数"self-hard"经 air-HARQ 重判后变为 harq-easy；剩余的 self-hard 每个腿只有几十条（0.05% 量级）。
这也说明 **self-hard 应该非常稀少**：只有"6 轮失败、>6 轮能解、且 gNB 没有重传（如资源不足）"的单元才是它。

---

## 11. 直接从原始采集开始的 dump/建库/归档流程（106 批次，2026-12-16）

> 与 §3 的"回头挖掘"不同：这里采集是新的，dump 直接以 **cap 200** 做，建库后 `iterations`/`iterations_max`
> 自然包含 1–200 的全范围；hard 样本就是其中 `iterations_max>6`（air-HARQ 判定后）或 `>20`（训练难度判定）的部分。

### 11.1 环境

| 项 | 值 |
|---|---|
| 机器 | 106（`jwang-NUC9VXQNX`，Ubuntu x86-64，8 核 / 16 线程）|
| 网络 | 本机 ↔ 106 网线直连：**198.19.0.1 ↔ 198.19.0.2**（~24 MB/s；走 192.168.0.x 只有 ~13 MB/s）|
| 仓库 | `~/work/ocudu`（`apple-silicon`，与 origin 同步）|
| 二进制 | `~/work/ocudu/build/lib/phy/upper/channel_processors/ul_chain_replay_cpu`（**本地编译**，x86-64）|
| Python | `~/work/ai_phy_train/.venv/bin/python`（numpy 2.5.4）|
| 工作目录 | `/data/data_work/` |
| 输出 | `s2_amc_tarball/`（原始采集的 tar.gz）、`tb_s2_amc/`（dump 的 tar.gz）、`datasets_full_s2_amc/`（母集 npz）|
| 资源 | `JOBS=12`、`nice 10`，留 2 核给其他任务；`/data` 余量 < 40 GiB 时暂停 |

### 11.2 每腿流程（7 步）

```
0. 选腿     按文件名（日期字母序）；已完成的跳过（断点续跑）
1. 传输     本机 /Volumes/Eaget_HD/corpus/<leg> → 106 /data/data_work/s2_amc_tarball/<leg>/
            （tar | ssh，直连；下一条腿在后台预取，与当前腿处理重叠）
2. dump     OCUDU_REPLAY_DEC_ITERATIONS=200 dump_tb.sh --jobs 12 --binary <本地编译>
            → /data/data_work/tb_s2_amc/tb_<leg>/（含 index.csv、index_self/harq_only/ko、chain_iters.csv、tb/）
3. 合并优先  prefer_harq.py --air-cap 6 --cap 200（§10）：把"自身>6 且有重传"的首传按 HARQ 合并重标
4. 建库     build_mother_set.sh（REQUIRE_ITERATIONS=1；观测级质量闸默认开）
            → /data/data_work/datasets_full_s2_amc/<leg>_<MOD>_<pop>.npz + _manifest_<leg>.csv
5. 归档     tar + pigz 原始采集 → s2_amc_tarball/<leg>.tar.gz
            tar + pigz dump → tb_s2_amc/tb_<leg>.tar.gz；两者 gzip -t 校验
6. 清理     归档验证通过后删除解压的原始采集和 dump 目录
7. 记录     ~/logs_amc_106/run.csv（leg、dump/build/archive 秒数、npz 数、rc）
```

### 11.3 脚本

| 脚本 | 位置 | 作用 |
|---|---|---|
| `run_amc_106.sh` | `ai_train/`（本机运行）| 驱动：断点续跑、预取、磁盘守卫、调用 106 侧脚本 |
| `process_leg_106.sh` | `ai_train/`（106 `/data/data_work/process_leg.sh`）| 单腿：dump → prefer_harq → build → 归档 → 校验 → 清理 |
| `fix_leg_106.sh` | `ai_train/`（106 `/data/data_work/fix_leg.sh`）| 对已归档的旧腿重做（解包 → 重标 → prefer_harq → 重建 → 重归档）|
| `dump_tb.sh` / `build_mother_set.sh` / `prefer_harq.py` / `merge_hard_samples.py` 等 | `ai_train/` | 工具 |

### 11.4 与 §3（回头挖掘）的差异

| 项 | §3 回头挖掘 | §11 直接采集 |
|---|---|---|
| 输入 | 旧的 cap-20 dump + 已归档采集 | 新采集（cap 200 dump）|
| 候选 | `index_ko` 的 decode-failed RV0 | dump 全部单元（cap 200）|
| 重放 | 只对候选（单独 + 链）| dump 时全量（cap 200，early termination）|
| 标签 | 按"谁解出的" | 先按 "谁解出的"，再按 **air-HARQ 优先**重判 |
| 产物 | hard 集（合并文件 per population）| 常规母集（每腿 npz，含 iterations 全范围）|
| 归档 | 不变 | dump/采集各一个 tar.gz，验证后删临时目录 |
