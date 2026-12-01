# NPU 实链部署工作流 memo（**追加式**：每次会话追加一节）

> **用途**：记录「把一个 depth3 模型变成**实链可部署产物**（`ai_assets/` 里的 bundle ＋ 桶 ＋ 默认/可选）并**在空中验证**」
> 这条线上**实测出来的事实、做过的决定、踩过的坑**，让下一个人（或下一次会话）不必重新推导。
> **怎么用**：**只追加，不改写历史**。每条结论后面必须跟证据（命令 / 数字 / 文件行号 / commit）。
> 新结论与旧结论冲突时，在新条目里写「修正 §X」，旧条目保留。
> **每次会话结束前追加一节**（模板见 §0.2）。
>
> **相关文档**：
> - `ceb36_e120d_npu_live_deployment_plan.md` —— 这条线的**方案与逐腿记录**（§0 三道门、§6 D0–D7、§11–§22 实测）；
> - ★ `bucket_export_runbook.md` —— **从训练产物到分桶模型**的操作步骤（G1–G8 判据）；
> - `ai_assets/*/README.md` —— 每个已入库产物的模型卡（声明、证据、限制）；
> - `corpus_to_training_to_measurement_db_manual.md` §2.2 —— 采集开关（`OCUDU_UL_DUMP*`）；
> - `gate_measurement_runbook.md` —— 尺子/全腿的口径；`../llr_ai_detection/model_register.md` —— 代际与默认。
>
> 本文**不重复**上面几份的内容，只写"这条线上什么是真的、为什么这么定、下次别再踩"。

---

## 0. 使用约定

### 0.1 已知的几条硬事实（改之前先看这里）

| 事实 | 证据 |
|---|---|
| `--expert_phy.phy_pipeline npu` ＝ **其余 PHY 在 CPU ＋ depth3 接收机在 ANE**，并**隐含** `pusch_receiver_backend=ai`；它还会把 fallback 设成 **PURE**（`OCUDU_DEPTH3_FALLBACK=none`，除非显式覆盖） | `du_low_phy_pipeline.cpp`；11-28 的腿日志 `[phy_pipeline] lane_fused=no …` |
| ★ **gnb 必须以 sudo 运行**：不带 sudo 时小区能起、射频一个 gap 都没有，但 **NG Setup 超时**（SCTP 需要 root） | 11-28 三次对照；`ss -ln --sctp` 只能在 5GC 上看到 38412 |
| ★ **要测量的腿必须 `--log.all_level warning`**：INFO 级日志分别写过 **13.9 MB/3 min**（11-28）和 **22 MB/2.5 min**（12-01），两条腿都伴随大量 RF underflow | 11-28 那条 84% KO 的腿；12-01 的 13 624 次 underflow |
| ★ **启动后前 ~2 分钟不代表稳态**：12-01 的 13 624 次 RF underflow 里，13 609 次落在前两分钟；**首条比 UE 接入还早 9 秒** ⇒ 与 AI 前向无关，是首次使用代价（4 条臂 × 8 张图的 specialization） | `/tmp/gnb.log` 12-01 14:32:05 起；按分钟统计 9 086 / 4 538 / 15 |
| **`buckets/base_w612` 不存在是设计**：612 就是主产物本身；探测不到它会打 `[E] model bundle not found … base_w612.mlmodelc`（info 级别下）或汇总成 `(1 path(s) did not load)`（warning 级别），**功能无影响** | `pusch_depth3_receiver_impl.cpp:1088-1121`（探测循环）＋ 回落到主图 |
| ★ **桶的精度取决于有没有 SE**：全卷积无 SE ⇒ 桶**精确**（w108 LLR 差 **0.004 LSB RMS**）；带 SE ⇒ 近似（b36 **0.218**、18 块 SE **0.440**） | `bucket_equiv.py`，真实平面，2026-11-29 |
| ★ **默认模型是 CMake 的 cache 变量**：改 `set()` 不会影响已存在的 build 目录，必须 `cmake -U OCUDU_DEPTH3_DEFAULT_MODEL -S . -B build` | `apps/units/flexible_o_du/o_du_low/CMakeLists.txt`；11-29 实测 |
| **`OCUDU_UL_DUMP` 是"存在即开"**（空值/`0` 都算开），值是**文件名前缀**不是目录；帧号每 1024 帧（30 kHz ⇒ 10.24 s）回绕 ⇒ 长腿会出现 `_2/_3` 后缀与 `[ul_capture] name collision` 提示 | `pusch/ul_capture.cpp:337,102-108,300-334`；手册 §2.2 |

### 0.2 新条目的写法（照抄这个骨架）

```
## N. YYYY-MM-DD HH:MM 标题（一句话说清做了什么/发现了什么）

### 背景

### 做了什么 / 实测

### 结论（可直接引用）

### 遗留 / 待办

### 涉及文件
```

---

## 1. 2026-12-01 22:50 把排行榜 #1 与 #4 两份模型做成可部署 bundle，并在空中跑通

### 1.1 背景

方案见 `ceb36_e120d_npu_live_deployment_plan.md`：把尺子 **#1**（`CeB36_e120d`，36 块 ＋ SE，496 345 参数，
尺子 11 983 424 / +3.61%）部署到 **Apple ANE**（`phy_pipeline=npu`）。这条线的三件事是**同时**要成立的：
① 模型能算（Core ML/ANE）、② 时延能进 30 kHz 的预算、③ 空中真的能通（attach ＋ 持续流量）。
本次会话把 ①②③ 全部走完，并顺带把 #4（`Ce120d`，18 块无 SE，243 337 参数，尺子 11 940 720 / +3.24%）
作为**第二模型**入库（用参数选，不改默认）。

### 1.2 做了什么 / 实测

**(a) 分桶导出器：两个静默错误**

| 症状 | 数据 | 处置 |
|---|---|---|
| 导出**静默丢层**（退出码 0，桶能加载、跑得快） | 36 块 SE 模型出桶时丢了 **36 个 `dproj*_1x1` ＋ 72 个 `se*_fc*`**，`weight.bin` **1 009 232 → 753 088 B** | `trunk_flags_from_source()` 从**源模型自身**反推 18 个结构量；丢层白名单；path→shape 签名校验 |
| 权重**按位置**拷贝 | 同形状张量错位（只在两图构建顺序恰好一致时才对） | 改为**按名字**拷贝 |
| `--measure` 静默不测 | `REPO` 层级少一级（5 级 vs 6 级），`PROBE` 路径永远不存在 | 修层级；日志必须出现 `bucket arch from source: …` |

**验证**：修好后重导，612 的 `weights/weight.bin` 与出厂 bundle **逐字节相同**（b36 `f6d8f10c…`），
`max|Δ|=0`；b18 重导后与 203 部署版逐字节相同（`74855bfc…`）。
**踩到的第二个坑**：桶的 `depth3_snr_range` 曾与主图不一致（`-0.18,34.70` vs `1.28,34.77`）⇒ 8 张图统一重导。

**(b) 空中验证（2026-11-28，n78 / 20 MHz / 30 kHz / 51 PRB / 1 ANE）**

| 腿 | 配置 | 结果 |
|---|---|---|
| 17:20 | CeB36 ＋ `log.all_level info` | 118 337 次 RF underflow、**84% PUSCH KO**、15 次释放 ⇒ 当作**仪器假象**（13.9 MB/3 min 日志 ＋ 主机负载） |
| 17:31 | **E4 对照**（旧默认） | RADIO/ATTACH/DATA 全过、**243/243 hop**、EQ p50 408 µs |
| 17:52 | CeB36 ＋ `warning` | 只有 106 次 underflow、**205/205 hop**、EQ p50 647 µs、管线 1 221 µs |
| ★ **18:00** | CeB36 ＋ `warning`，**5 分钟** | **21.8 MB / 32 874 个 CRC-OK TB（≈581 kbit/s）、0 RLF、0 HARQ 放弃**；EQ-demod p50 **831 µs**、管线 p50 **1 428 µs**；桶分布 **94.2% ≤180**（108×9 498 / 180×21 456 / 252×1 640 / 324×234 / 396×29 / 468×20 / 540×2 / 612×121） |

★ **关键判据修正**：17:20 那条腿里，PUSCH OK 与 KO 的 hop 时延是 **3 371 vs 3 316 µs**（KO 更快）⇒
**"慢"不是判据**；c128 的 EQ p50 5 385 µs 也能带数据 ⇒ **不要用"时延大"推断"链路坏"**。
真正的判据是 **RF underflow 速率、HARQ 放弃、PUSCH OK 率、UL 字节增长**（`flight_verdict.py` 的 RADIO/ATTACH/DATA 三行）。

**(c) 入库（2026-11-29）**

| 产物 | 内容 | 提交 |
|---|---|---|
| `ai_assets/depth3_ceb36_e120d_1128/` | ★ **默认模型**（612 ＋ 7 桶，496 345 参数，两头、无 `sinr_cal`） | `af373fbc1b` |
| `ai_assets/depth3_ce120d_1128/` | ★ **第二模型**（18 块无 SE，612 ＋ 7 桶） | `b402970659` |
| `ai_assets/depth3_e4_real_1023/` | 旧默认，保留为**回滚** | — |
| 删除 | `depth3_modcond_ft` / `_c32h` / `_r7` / `depth3_e1_2heads_1022` / `depth3_e17_1102` / `depth3_w2cond_1102` | `af373fbc1b` |
| 契约测试 | ★ 原来**一直在 skip**（路径指向 `depth3/depth3_modcond_c32h/…`，少了 `ai_assets/`，且那两个 bundle 十月就不是默认）⇒ 重写为钉住**三份产物**、7 个桶、sidecar、"两头 ⇒ 必须无标定" | `af373fbc1b`、`b402970659` |

★ **一次自我更正**：先入库的是 **#15** `CeBd120swa`（18 块**带 SE**，+2.16%），用户指出后撤回、换成 **#4** `Ce120d`
（18 块**无 SE**，+3.24%）。两者只差 SE，但尺子差 1.08 pp，且**无 SE 的桶是精确的** ⇒ 取舍很实在。

**(d) 2026-12-01 22:32 第二模型上实链（用户自跑，本节检查）**

| 项 | 读数 |
|---|---|
| 绑定 | `.../depth3_ce120d_1128/Ce120d.mlmodelc`、`cpu_ne`、scales `S_llr=20 A_n=4 B_n=-1` |
| 接入 | 14:32:14 `F1 UE context created`，`c-rnti 0x4601→0x4602`，PDU session 1 条 |
| 数据面 | 5GC `ogstun` 3 秒内 **RX +12 722 B / +238 包**（UPF 在转发） |
| 稳态 | **0.8% PUSCH KO**（3 003 OK / 25 KO，最后一分钟）、SINR p50 15.8 dB、`t` p50 **637 µs** |
| 启动期 | 13 624 次 RF underflow，**13 609 次在前两分钟**；首条比 UE 接入早 9 s |
| 负载 | `log.all_level info`（配置里写死）⇒ 22 MB/2.5 min；主机 load **26.45**（另一会话的 `dump_tb.sh` 读 T7） |

### 1.3 结论（可直接引用）

1. ★ **#1（b36）确实可部署**：612 单次 2.9–3.3 ms 是**唯一**需要规避的宽度；靠桶把 94% 的接收压到 108/180，
   空中 5 分钟 **0 RLF、0 HARQ 放弃、32 874 个 TB**。默认已切到它（`OCUDU_DEPTH3_DEFAULT_MODEL`）。
2. ★ **#4（b18）更便宜、而且桶不改变函数**：108/180 是 **195/240 µs**（默认 393/519），全带 **1 164 vs 2 974 µs**；
   w108 的桶差 **0.004 LSB RMS**（SE 臂是 0.218/0.440）。12-01 实链已证明它能接入、能带 ping。
3. ★ **分桶不是"复制一份窄模型"**：`trunk_flags_from_source()` 从源模型反推结构、按名字拷权重、丢层白名单
   ——这条闸必须存在，否则**桶可能是另一个网络**（11-28 之前就是这样）。
4. ★ **"慢"不能推断"坏"**：判据是 underflow 速率 / HARQ 放弃 / PUSCH OK 率 / UL 字节；同一条腿里 KO 的 hop 反而更快。
5. ★ **INFO 日志能把好腿变成坏腿**：13.9 MB/3 min ⇒ 84% KO；22 MB/2.5 min ⇒ 23% KO（且启动期更糟）。**`warning` 是部署默认**。
6. ★ **启动后前两分钟不要计入任何数字**（首次 specialization 的 underflow 风暴）；编排应内置预热窗口。
7. ★ **`buckets/base_w612` 不该存在**：612 是主图；探测它的失败是**预期**（日志里那条 `[E]`/`(1 path(s) did not load)` 是噪音，不是故障）。
8. ★ **默认模型是 cache 变量**：换默认后必须 `cmake -U`，否则二进制里还是旧路径（`strings gnb | grep` 可验）。

### 1.4 遗留 / 待办

| 项 | 说明 |
|---|---|
| ★ **b18 还没有一条 `warning` 级的干净腿** | 12-01 那条是 INFO ＋ 主机负载 26，数字不能做对比；要一条 5 分钟 `--log.all_level warning` ＋ `OCUDU_DEPTH3_TIMING=1` 的腿（可看到桶分布与分位数） |
| ★ **部署 orchestration 需求**（用户已明确"以后会有"）| ① 起飞前闸门：load / 竞争进程 / `OCUDU_UL_DUMP`；② 固定 `--log.all_level warning`（INFO 仅调试）；③ 启动预热窗口（前 2 分钟不计）；④ 判据用 `flight_verdict.py` 三行（RADIO/ATTACH/DATA）＋ 桶分布；⑤ 事后留档（日志、`[depth3-timing]`、桶直方图） |
| 两条日志噪音（未改代码）| `[E] model bundle not found … base_w612.mlmodelc`（应为 info 或跳过）、`ignoring unknown scale '# …'`（`read_scales()` 不跳过 `#` 注释） |
| `CeBd120swa`（#15，带 SE）| 已从仓库撤回，只在历史里（`git log --diff-filter=D -- '*ai_assets*'`）；若以后要"窄带更差但别处互补"的臂，可重新评估 |
| 尺子的分辨率 | #1 与 #2/#3/#4 差 0.18–0.37 pp、p 值不显著；**全腿**上 b36 +6.33%、b18 +5.80% ⇒ 小改进要全腿判，尺子只做粗筛 |

### 1.5 涉及文件

| 类型 | 文件 |
|---|---|
| 方案/记录 | `ceb36_e120d_npu_live_deployment_plan.md`（§11 分桶等价、§19–§20 实链、§21 入库与默认、§22 第二模型） |
| ★ 操作手册 | `bucket_export_runbook.md`（G1–G8） |
| 产物 | `lib/phy/upper/ai_signal_processors/depth3/ai_assets/{depth3_ceb36_e120d_1128,depth3_ce120d_1128,depth3_e4_real_1023}/` |
| 默认 | `apps/units/flexible_o_du/o_du_low/CMakeLists.txt`、`du_low_phy_pipeline.h` |
| 工具 | `ai_train/make_bucket_bundle.sh`、`ai_train/train_depth3.py`（`trunk_flags_from_source`/`export_buckets`）、`metal/test/depth3_engine_check.cpp`、`work_tmp/analysis/bucket_equiv.py`、`work_tmp/analysis/flight_verdict.py`、`work_tmp/training/fly_attach_verify.sh` |
| 文档 | `ai_assets/*/README.md`、`depth3/README.md`、`models_above_cpu_delivery.md`、`../llr_ai_detection/model_register.md` §2.13、`phy_pipeline_defaults_inventory.md`、`corpus_to_training_to_measurement_db_manual.md` §2.2 |
| 提交 | `0ffd9aed10`（分桶修复＋工具）、`af373fbc1b`（默认＋清理＋测试）、`58d6678a32`（四腿补记）、`0be8ecd0e8`→`b402970659`（第二模型，先错后正）、`5e7b90be13`（采集开关文档）、`87dad2cbb4`（runbook） |
