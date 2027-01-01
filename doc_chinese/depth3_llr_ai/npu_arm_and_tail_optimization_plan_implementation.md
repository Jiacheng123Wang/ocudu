# NPU arm 开销与尾部/调度优化实施方案与实施记录（2027-01-01）

> **状态**：实施记录（2027-01-01）：当前默认模型仍为 `v7v7a_c64b18_e120`；`v5_c24b12_e120` 仅作容量对照，存在容量/质量损失，不替换默认。最终交付默认：WP1 `OCUDU_DEPTH3_SHARED_ENGINE`=ON（`=0`/false/off/no 回退 per-arm）、WP2 UCI/regular 共享 receiver dependencies（4→2 arm）、WP3A `expert_phy.ul_pipeline_depth_frames`=6。WP3A 6/12/16 帧均未消除 c64 的 FAPI/CB/HARQ/stale；CPU depth=6 与 4 arm 对照证明瓶颈是单 ANE 的 AI 服务吞吐。WP3B 不做，WP4/WP5 关闭；Ubuntu CPU-only 全量构建/CTest 已通过（13,741/13,741、3 skipped）。当前待办：模型容量/LLR 蒸馏与同条件 CRC-KO/质量验收、UCI fallback 真实压力。
> **决策者**：用户。
> **决策记录（2027-01-01）**：模型对照的 `v5_c24b12` 不改变默认模型；当前仍固定 `v7v7a_c64b18`，小模型存在容量损失。WP1 `OCUDU_DEPTH3_SHARED_ENGINE` 最终默认设为 ON：结构性减少 engine/worker 实例，现有实链未观察到负收益，真实商用手机下无法做严格同条件 A/B；以 `=0` 可回退。WP3B 决定不做；WP4/WP5 本阶段关闭。理由见 §11.27：CPU/4-arm 实测已把主因定位在 AI 服务吞吐，WP4 的线程调度和 WP5 的 <0.2ms 微优化既不能补足 c64 的 3 倍服务缺口，也不能替代模型容量/质量工作。

> **范围**：只做上一轮分析中的 **第 4 项（arm 自身开销）** 与 **第 5 项（尾部/调度）**；模型大小、模型宽度、SE/训练和模型资产变更延后。
> **硬约束**：本期不改变模型权重、模型结构、输入平面契约、LLR 计算逻辑或精度目标；不改变 UHD/收包策略；不改用户工作区中的 `configs/pinned_mcs27.yml`。
> **术语**：**arm** = depth3 receiver（每个 concurrent dependency 一个）；**engine** = `coreml_nn_engine`（一个主图或桶模型及其 worker）；**bucket** = 同一网络按宽度导出的子图；1 ANE = 当前 M4 Pro 的一个神经引擎。
> **关联文档**：
> - `npu_live_deployment_memo.md`（追加式实链记录）
> - `ceb36_e120d_npu_live_deployment_plan.md`（模型部署背景）
> - `depth3_llr_ai_design_and_implementation.md`（设计与探针）
> - `gate_measurement_runbook.md`（飞行与测量口径）
> - `doc_chinese/ocudu_env_knobs_inventory_and_leg_whitelist.md`（新增/修改旋钮的登记规则）

---

## 0.0 最终交付摘要（2027-01-01）

> 本节是最终交付口径；§11 的历史飞行记录中出现的“默认 OFF/待匹配后再决定”都是当时状态，以本节为准。
> 这些历史记录保留原貌，便于追溯为什么默认值最终改为 ON。

### WP1：深度-3 共享 engine

- **最终默认**：`OCUDU_DEPTH3_SHARED_ENGINE` 默认 **ON**；未设置或空值启用；显式 `=0`、`false`、`off`、`no`
  回退 per-arm；具体解析见 `depth3_shared_engine_enabled()`。
- **结构收益**：当前 WP2 后为 2 个 receiver arm；默认 ON 加载 8 个 model engine（shared cache），显式关闭
  则加载 16 个。旧版 4 arm 时为 32 个。模型 engine、worker 和 keepalive 实例随之减少。
- **证据边界**：B2/B3 的 ON 方向尾部读数有利，但分配混合与 RF 条件不一致；B4/B5 没有清晰的 ON 优势；B1
  因负载跃迁（QPSK/51PRB）不能作为性能 A/B。真实商用手机无法严格控制同模型、同 RF/衰减、同 UE 流量、
  同调度负载和同 host load，因此最终决定以“结构性收益 + 未观察到负收益”为依据，**不宣称 p99/吞吐/CRC
  指标已获严格收益证明**。
- **风险与回退**：共享 engine 的调用锁会串行化同一 engine 的预测；如出现性能回归，设置
  `OCUDU_DEPTH3_SHARED_ENGINE=0` 回退到 per-arm。CPU 模式不加载该 engine。
- 相关实现和测试见 `lib/phy/upper/channel_processors/pusch/pusch_depth3_engine_cache.*`、
  `ocudu_coreml_nn_engine.mm` 和 `PuschProcessorFactoryTest.SharedEngineDefaultsOnAndCanBeDisabled`。

### WP2：UCI/regular receiver dependency 收敛

- **最终交付**：UCI-only PUSCH factory 无条件共享 regular factory 的 receiver dependency pool；regular 与
  UCI 的 factory 对象仍为 2 个，但 receiver arm 从 4 降到 2。UCI factory 仍使用 empty PUSCH decoder，
  不再创建第二套 estimator/demodulator/demux/UCI decoder/depth3 receiver。
- **默认数值**：WP2 + WP1 默认 ON 时为 2 arm、8 engine；`OCUDU_DEPTH3_SHARED_ENGINE=0` 时为 2 arm、16 engine。
  旧版 4 arm 为 32 engine（shared OFF）。
- **影响范围**：该共享路径**不只在 AI 模式启用**，CPU-only 模式也会共享依赖池；因此 WP2 改变了旧默认的
  CPU 依赖池数量（4→2）。UCI fallback 不再拥有额外的第 3/4 个 receiver arm，拥塞时会与 regular 共享
  同一池。
- **验证状态**：macOS 与 Ubuntu CPU-only 全量构建/CTest 均通过；真实 UCI overload/fallback 场景尚未触发，
  仍是残余风险。启动日志会打印 `UCI-only factory shares 2 dependency arm(s) with the regular PUSCH factory`。
- **默认保持**：不提供额外开关；若需旧双池实现，必须显式回退代码或增加新的配置项，不能只靠现有环境变量。

### WP3A：UL processor depth 可配置

- **最终交付**：`expert_phy.ul_pipeline_depth_frames`，默认 **6 帧**，范围 1..32；CLI、YAML writer、
  validator、translator 和启动 `[ul_pipeline_cfg]` 日志均已接入。有效
  `nof_ul_rg = frames × nof_slots_per_frame`；默认值与旧版 `6 × nof_slots_per_frame` 完全一致。
- **测试结论**：目标压力下 6/12/16 帧均出现 FAPI/CB/HARQ 与约 88.6–90.8% stale；增加 depth 未消除问题，
  因此该字段保留为显式实验配置，**默认继续为 6，不作为性能调优默认**，也不作为 durable fix。
- **默认行为差异**：除新增配置/启动日志外，默认 `nof_ul_rg` 不变；无需设置该参数即可保持旧版行为。

### 本轮关闭项与后续

- WP3B（slot/PDU completion 解耦）：**不做**；CPU depth=6 与 4 arm 对照已把瓶颈定位到单 ANE 的 AI 服务吞吐。
- WP4（线程优先级）与 WP5（<0.2ms micro-opt）：**本阶段关闭**；不能解决 c64 目标压力下的模型容量缺口。
- 后续待办：模型容量/LLR 蒸馏与同条件最终 CRC-KO/质量验收、UCI overload 真实压力、以及模型默认选择。
- 当前默认模型仍为 `v7v7a_c64b18_e120`；`v5_c24b12_e120` 只作容量对照，未通过最终质量验收，不替换默认。

### 代码与验证

- 代码提交：`595dba177a`（默认 shared engine ON、默认/opt-out 单测、最终交付文档和 env inventory）；
  相关历史提交：`4fcdfb7840`（WP1/WP2/WP3A 代码）、`2231072c5a`（Ubuntu 验证记录）。
- 默认 ON 变更后：macOS 全量构建通过，CTest **13,747/13,747** 通过；
  Ubuntu CPU-only 全量构建通过，CTest **13,741/13,741** 通过、3 个既有 skipped、0 failed。
- 新增 `PuschProcessorFactoryTest.SharedEngineDefaultsOnAndCanBeDisabled` 验证未设置/空值为 ON，
  `=0`/false 为 OFF。

---

## 0. 摘要

2027-01-01 的 NPU 实链分析给出了两个结论：

1. **第 4 项（arm CPU/glue 开销）已经没有多少可优化空间。**
   `[depth3-timing]` 的 p50 为 `plane=31µs`、`deliver=55µs`、`forward−predict≈29µs`、`estimate=0`、`report=0`。除 NPU 前向以外的 arm 开销约为 **0.1ms**，不是当前 2.4ms 模型时延的来源。
2. **第 5 项（尾部/调度）是当前真正的问题，但要拆成三类，不能混在一起治：**
   - `p90/p99` 中的一部分是**模型宽度混合**（108–612 子载波桶的 per-width mean 从 1.075ms 到 6.757ms），属于模型选择/宽度，不在本期；
   - 更大的尾部是**上层 PHY 排队**：`ul_channel_estimation` p99 23.9ms、max 127.5ms，`ul_pipeline` stale 4,466/46,924，CE/Forward 之外的长等待；
   - 该次飞行不是干净基准：同时出现 `FAPI UL processor is busy` 34 次、`failed to reserve buffer` 192 次、`exhausted CB pool` 70 次、`HARQ/CRC/UCI discard` 217 次、RF real-time failure 21 次，集中发生在 04:50:08（单分钟 546 条 warning）。

代码层面最值得优先处理的两个结构性问题：

- **模型实例重复**：日志开头有 4 次 `base_w612` 桶探测失败（每个 receiver 一次），按当前代码的“每个 arm 绑定主图 + 7 个桶”估算，约有 **4 个 arm、32 个 CoreML engine/worker**；机器只有一个 ANE，且每个 engine 每 2 秒做 keepalive。
- **UL processor 串行化**：代码中 `ul_pipeline_depth = 6 帧`（30 kHz 下约 60ms），FAPI/FSM 仍把新 slot 排在前一 slot 的 PDU task 之后；当前实测 CE 最大等待 127.5ms，说明 60ms 的 slack 已被突破。相关注释已指出，真正的修复是解耦 slot 与 PDU completion，而不是继续加缓冲。

因此本方案的实施顺序为：

```
WP0 基线与审计
  → WP1 共享 AI 模型引擎（减少重复实例/线程/keepalive）
  → WP2 arm 数量与 factory/pool 重复项收敛
  → WP3 UL 调度：先做可配置 depth 对照，再评估 FSM 解耦
  → WP4 线程优先级/主机调度验证
  → WP5 arm 微优化（可选，预期收益很小）
```

**不要**先从 `plane/deliver` 的微优化入手；**不要**把 `SLOW STATE`、`slow samples` 按当前阈值当成调度故障；**不要**在此期改变模型大小。

---

## 1. 背景与基线

### 1.1 测量对象

- 运行模式：`phy_pipeline=npu`，PURE（`OCUDU_DEPTH3_FALLBACK=none`），经典 CE 不运行。
- 本次模型：`v7v7a_c64b18_e120swa`（c64 通道、18 block 候选；不是仓库默认 c32/b36）。模型冻结，不在本期替换。
- 测量 commit：`c9c50e17c8`（当前 HEAD `40916d7f2b`；从 `c9c50` 到 HEAD 的 PHY 运行时代码没有变化，新增提交集中在训练工具/文档/榜单；实施前仍需重新编译当前 HEAD 并确认）。
- 分支：`apple-silicon`。
- 本次条件：`OCUDU_DEPTH3_TIMING=1`，日志级别 warning；仍有大量 FAPI/HARQ/RF warning，因此**只能用于发现机制，不能直接作为最终验收基线**。

### 1.2 关键读数（2027-01-01 飞行）

| 项目 | 读数 |
|---|---:|
| `[depth3-timing]` `plane` p50 / p99 / max | 31 / 43 / 68 µs |
| `[depth3-timing]` `forward` p50 / p90 / p99 / max | 2416 / 6532 / 7470 / 9696 µs |
| `[depth3-timing]` `predict` p50 / p90 / p99 / max | 2387 / 6504 / 7457 / 9667 µs |
| `[depth3-timing]` `deliver` p50 / p90 / p99 / max | 55 / 99 / 125 / 164 µs |
| `[depth3-timing]` `estimate` / `report` p50 | 0 / 0 |
| `[ul_pipeline]` p50 / p95 / p99（不含 stale） | 3044 / 6215 / 7504 µs |
| `[ul_pipeline]` stale | 4466（总 CRC-OK 46,924，约 9.5%） |
| `stale` mean / max | 17,401 / 135,439 µs |
| `[ul_channel_estimation]` p50 / p99 / max | 6.6 / 23,941 / 127,492 µs |
| `[ul_equalization_demod]` p50 / p99 / max | 2458 / 9788 / 94,071 µs |
| `[ul_rx_wait]` block p50 | 469 µs |
| `FAPI UL processor is busy` | 34 |
| `failed to reserve buffer` | 192 |
| `exhausted CB pool` | 70 |
| `Discarding UL HARQ/CRC/UCI` | 217 |
| RF real-time failure | 21 |
| 04:50:08 单分钟 warning | 546 |

模型宽度 per-width mean predict（本次实际飞行）：

| 桶宽（子载波） | mean predict |
|---:|---:|
| 108 | 1075 µs |
| 180 | 1930 µs |
| 252 | 2793 µs |
| 324 | 2971 µs |
| 396 | 3151 µs |
| 468 | 3950 µs |
| 540 | 5790 µs |
| 612 | 6757 µs |

窗口 mix 为 `612/108/180/252/324/396/468/540` 的混合；例如首个窗口 `612x83, 108x40, 180x30, 252x126, 324x40, 396x103, 468x54, 540x36`。所以该窗口的 p90 会同时受宽桶占比影响，**不是单纯的 p50/p99 调度指标**。

### 1.3 实例数量线索

日志开头有 4 次：

```
AI depth-3: model bundle not found at .../buckets/base_w612.mlmodelc
```

`base_w612` 不存在是设计行为（612 是主图，不在 buckets 目录），本身不是故障；但该探测在当前代码中**每个 depth3 receiver/arm 执行一次**。因此有 4 个 receiver/arm 的强证据：

- 每个 receiver 绑定主图 + 7 个桶（本次窗口 mix 也使用到了 108–612 全部宽度）；
- 约 4 × 8 = **32 个 CoreML engine**；
- 每个 engine 都启动 worker，并每 2 秒做 keepalive（`ocudu_coreml_nn_engine.mm`）；
- 机器只有 **1 个 ANE**。

这既是内存/线程开销，也是与隔离模型测试的 per-width 时延出现差异的一个怀疑对象。仓库里 A31/v8-c64b18 的隔离全带探针为 5,004µs；当前 v7v7a-c64b18 需要在同一台机器复测，但本次实链 612 平均为 6.757ms，差异值得先排除 arm/engine 数量与 ANE 竞争。必须先确认 arm/engine 数量，再做 A/B，不能直接断言是唯一原因。

### 1.4 过程/实例来源（代码路径）

| 现象 | 代码位置 |
|---|---|
| 每个 concurrent dependencies 创建独立 receiver，进而独立加载主图/桶 | `lib/phy/upper/channel_processors/pusch/processor_factories.cpp` |
| PUSCH processor pool 的并发与包装层 | `lib/phy/upper/channel_processors/pusch/pusch_processor_pool.h` |
| CoreML worker 的同步提交/等待 | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_coreml_nn_engine.mm`（`predict_depth3`、worker） |
| 每 engine 每 2 秒 keepalive | 同上，`KEEPALIVE_PERIOD` |
| keepalive 输入缓冲目前按 12 通道分配 | 同上；当前 c64 metadata 是 16 通道（modcond） |
| 每个 UL processor 必须等前一个 slot 的 PDU task 完成才可复用 | `lib/phy/upper/uplink_processor_fsm.h`、`lib/phy/upper/uplink_processor_impl.cpp` |
| UL processor slack 固定 6 帧，且注释已指出 durable fix | `apps/units/flexible_o_du/o_du_low/du_low_config_translator.cpp` |
| FAPI busy 在仓库层抛 warning | `lib/fapi_adaptor/phy/p7/fapi_to_phy_fastpath_translator.cpp` |
| `estimate()` 在 PURE 下不运行；`prepare`/`report` 的边界 | `lib/phy/upper/channel_processors/pusch/pusch_depth3_receiver_impl.cpp` |
| plane 内计算 LS，而不是 `[ul_channel_estimation]` | `lib/phy/upper/channel_processors/pusch/pusch_depth3_input_plane.cpp` |

---

## 2. 目标、非目标与不变量

### 2.1 目标

1. **第 4 项收口**：量化确认 arm 除 NPU 前向外的开销，并验证共享引擎/减少 thread 后是否有任何可用的 CPU/glue 收益。
2. **第 5 项先分类、再处理**：
   - 降低重复的 AI engine/worker/keepalive 资源；
   - 消除/减少上层 PHY 的 UL 队列积压、FAPI busy、HARQ/CB pool exhaustion；
   - 将“模型宽度效应”和“调度尾”分开测量；
   - 在固定模型（当前 c64）下，给出可以复现的 A/B 与不回归证据。
3. **为后续模型选择提供干净基线**：本期不改模型，但必须留下今后比较模型 latency/accuracy 时可直接使用的基线。
4. **保持实链可用性**：不引入 RLF、HARQ 放弃、吞吐回退或正确性问题。

### 2.2 非目标

- 不更换/训练/剪枝/量化模型；不调整模型宽度、SE、block 数、bucket 宽度策略。
- 不推广早期 CE、DMRS 后启动、UHD 更小接收块；这些不能降低当前 whole-slot 输入契约下的 model forward。
- 不优化 LDPC/FAPI 的微秒级时间；当前它们不是主项。
- 不把 `[ul_channel_estimation]` 当作 LS 计算时间；LS 已在 AI arm 的 `plane` 中。
- 不在本期增加新硬件/双 ANE/15 kHz 小区配置。
- 不修改用户工作区的 `configs/pinned_mcs27.yml`；需要新参数时仅新增测试配置或命令行/临时分支覆盖。

### 2.3 不变量

- 模型输入/输出、LLR 计算、调度决策和物理层数值结果保持不变。
- 共享引擎后，相同输入的输出应与旧逐 arm 路径**完全一致**（或明确记录允许的数值误差；默认按完全一致设计）。
- 新路径必须可选、可回退；默认行为在验收前不变。
- 每个 WP 完成后，macOS 与 Ubuntu 均需全量构建和测试；CoreML 相关测试只在 macOS 执行，Ubuntu 至少保证编译与非 CoreML 测试通过。
- 不新增无许可证文件；`reuse lint` 的已知 26 个 doc 资产例外不扩大。
- 真实 UE 的 gNB 飞行由用户执行；实施者只做代码、单元/离线测试和结果分析，不能运行真实 UE 链路。

---

## 3. 工作包总览

| WP | 目标 | 主要改动面 | 预计 | 依赖 |
|---|---|---|---|---|
| **WP0** | 固定当前模型/负载；采集干净基线；确认 arm、engine、concurrency；建立测量脚本/日志格式 | 测量与审计（可选少量只读诊断） | 0.5–1 天 | 无 |
| **WP1** | 共享 AI 模型引擎，减少 32→8 engine/worker/keepalive；使引擎并发调用安全 | `coreml_nn_engine`、receiver、PUSCH factory | 3–5 天 | WP0 |
| **WP2** | 审计并收敛 PUSCH factory/pool 造成的额外 arm；保证 arm 数匹配有效 PUSCH 并发 | `processor_factories.cpp`、`pusch_processor_pool.h` | 1–2 天 | WP0；可与 WP1 并行开发，合并前分别测量 |
| **WP3A** | UL processor depth 可配置/可对照；验证 FAPI busy、CB pool、HARQ 是否缓解 | `du_low_config`、translator、FAPI/PHY 测试 | 1–2 天 + 飞行 | WP1/WP2（避免混因） |
| **WP3B** | 评估/实施 slot 与 PDU task completion 的解耦（durable fix） | `uplink_processor_fsm`、UL processor repository、资源池 | **不做（2027-01-01）**：CPU depth=6 对照 0 FAPI/CB、stale=0；c64 瓶颈在单 ANE 的 AI 服务吞吐，不是 FSM/context 串行 | WP3A 结果 |
| **WP4** | 线程优先级/主机调度归因；确认 127ms CE 中多少是 OS 抢占比、多少是 UL 队列 | 线程探针、macOS QoS/priority、测量脚本 | **本阶段不做**：当前默认 c64 的服务缺口在 AI/ANE；线程优先级不能增加 ANE 吞吐。只有未来模型指标显示无法由模型解释的 jitter 时才重启 | WP0；可与 WP3A 并行 |
| **WP5** | arm 微优化：裁剪 plane、预分配 ML 包装对象等 | AI receiver / input plane / engine | **本阶段不做**：预期 <0.2ms，c64 612 约 6–8ms，且 4 arm 无吞吐扩展；微优化不能补容量缺口。若未来选定需压缩时延的模型再重评 | WP1–WP4 |

**建议合并顺序**：`WP0 → WP1 → WP2 → WP3A`；WP3B 不做，WP4/WP5 本阶段关闭。后续进入模型容量/质量与最终验收，WP4/WP5 仅在出现新的、无法由模型解释的调度或时延证据时重开。
**硬门**：在 WP1/WP2 的独立测量完成前，不把 WP3A 的 depth 改动作为默认值；在 WP3A 的 A/B 结果出来前，不把 `ul_pipeline_depth` 加大的效果宣称为 p50 改善。

---

## 4. 详细工作包

### WP0：基线、审计与可重复测量

**目的**：先证明我们测的是同一个问题，而不是被负载、model mix、INFO 日志或系统事件污染。

任务：

1. 以当前 HEAD 重新编译 `gnb`；确认自 `c9c50e17c8` 以后 PHY runtime 无变化，并记录实际 commit。若编译后有 PHY 代码差异，先做最小回归。
2. 固定测试模型为当前 c64 候选（`v7v7a_c64b18_e120swa`），不换模型；固定配置/流量/UE 数量；不修改 `configs/pinned_mcs27.yml`，复制到临时测试配置。
3. 用一次 `info` 级别启动日志（只在启动阶段、或独立短飞行）记录：
   - `[ul_lane_exec] PUSCH/SRS concurrency` 的解析值；
   - 启动时 AI model/bucket 加载条数；
   - 4 个 `base_w612` 探测失败对应的 receiver 数量；
   - `max_pusch_and_srs_concurrency` 与 PUSCH processor pool 的实际关系。
4. 跑基线：
   - **单 UE、主机空闲、sudo、warning、2 分钟预热**；
   - **与 2027-01-01 相同的多 UE/宽分配/负载**（定义并在说明中记录）；
   - 每条至少 5 分钟；保存 stdout/stderr、timing、`ul_pipeline`、`[depth3-timing]`、FAPI/HARQ warnings。
   - 检查是否开启 `OCUDU_UL_DUMP`、是否有训练/编译进程；禁止同时进行。
5. 分析脚本/模板：把 `[depth3-timing]` 的 `window mix`、per-width mean、`forward/plane/deliver/predict` 分位和 `ul_pipeline stale`、FAPI/HARQ/CB 事件关联起来；固定输出表格。
6. 检查 04:50:08 这类事件是否可复现：
   - 是稳定负载触发，还是主机/多 UE burst；
   - 与 `FAPI UL processor is busy`、`failed to reserve buffer`、`exhausted CB pool` 的时间顺序；
   - 与 `ul_channel_estimation` max 的对应关系。
7. 诊断卫生项（可单独小提交，不改行为）：
   - 修正 `keepalive_in3` 的输入通道分配：当前 modcond 模型需要 16 通道，代码仍按 12 通道分配，存在越界读；
   - 复核 `SLOW STATE` 的 600µs 绝对阈值：对 c64 宽桶必然触发，不能作为模型落错设备的证据；改为至少按宽度/模型类别解释，或明确标记为 informational；
   - 确认 `slow samples` 打印阈值对 c64 的误导性，记录在测量说明中。

退出条件：

- 有两条可复现、可比较的干净基线（单 UE + 目标多 UE/负载）；
- 已确认 arm/engine 数量、resolved concurrency、UL pipeline 当前 6 帧的实际行为；
- 04:50 类事件的触发条件/时间关联有结论（负载、host、FAPI 队列或待查）；
- 不产生任何产品路径的行为变化。

**交付**：基线报告（追加到部署 memo 或单独 `work_tmp` 报告）+ 测量命令/日志路径。

---

### WP1：共享 AI 模型引擎（降低重复 engine/worker/keepalive）

**问题**：当前每个 concurrent dependency 创建一个 depth3 receiver，每个 receiver 各自绑定主图 + 桶；本次约 4 个 arm、32 个 engine。只有一个 ANE，重复实例增加内存、线程、keepalive 和调度竞争；隔离测试与实链 per-width 有差异。

**设计目标**：

```
per-arm state: input_plane, LS scratch, output buffers, prepare state
                     \
                 shared depth3 engine set
             (per Qm / per bucket width, one worker each)
                     → CoreML → single ANE
```

具体要求：

1. **共享粒度**：
   - 在 PUSCH factory/upper PHY 内创建一个模型引擎缓存（建议按 cell/模型集合；当前为单 cell）。
   - 每个主图/桶/调制只加载一次；所有 arm/processor 引用同一组 engine。
   - 每个 arm 仍保留自己的 `input_plane`、`llr_head`、`channel_head`、`noise_head`、`prepare_plane` 等 scratch；**不共享 caller 缓冲**。
2. **并发安全**：
   - 当前 `predict_depth3` 的 worker 只有一个 job slot；多个调用者同时调用会相互覆盖，不能直接共享。
   - **首选实现**：engine 内部提供调用串行化/单 worker 队列；每个调用带自己的输入/输出指针，调用者等待自己的 completion。
   - 先实现最小安全版本（每个 engine 的公共调用串行化），再加并发队列测试；不得把多个 caller 的输出写进同一组指针。
   - 保留 `predict_depth4` 的行为，若本期不涉及，至少不要破坏编译/接口。
3. **生命周期**：
   - 共享 engine 对象由 factory/upper PHY 持有，生命周期覆盖所有 receiver；
   - receiver 改为持非拥有引用或 `shared_ptr`；不能出现 receiver 析构后 model 还在 worker 使用的悬空引用。
4. **keepalive**：
   - 共享后 engine 数量下降；keepalive 仍由每个 engine 的 worker 执行，但需要中央化/可观察计数。
   - 不允许 keepalive 抢占正在等待的 live job 造成不可解释的优先级反转；至少统计 keepalive 次数和宽度。
5. **A/B 开关**：
   - 先以环境开关/构建选项启用共享路径（建议临时 `OCUDU_DEPTH3_SHARED_ENGINE=1`，名称需在 env inventory 登记），默认走旧路径，直到 WP0 基线和 A/B 通过。
   - 开关只能影响模型实例共享，不改变模型输入/输出/dtype。
6. **启动可观测性**：
   - 启动日志明确打印：arm 数、模型加载数、每个宽度 engine 数、PUSCH/SRS concurrency。
   - 以 4 次 `base_w612` 作为回归线索：应看到共享后 engine 数量下降，而不是仍为 32。

**预计收益**：

- CoreML engine/worker 数由约 32 降为约 8（当前 4 arm × 8 model 的理想收敛）；
- 减少内存/线程/keepalive 竞争；可能降低 per-width `predict`/尾部，尤其 612 宽度；
- 不改变模型算力需求，**不保证** p50 大幅下降；如果 ANE 本身是瓶颈，收益可能主要是尾部/资源稳定。

**测试**：

- 新增/扩展 CoreML engine 的并发调用测试：
  - 多线程同时提交不同输入、不同输出缓冲区；
  - 每个调用结果与串行基准一致；
  - 无丢失 job、无覆盖、无死锁；
  - 超时/停止行为正确。
- 工厂/模型池测试：N 个 receiver 共享后实际模型加载次数/engine 数正确；单 cell 一份；arm 生命周期结束不提前销毁。
- 现有 `depth3_engine_check`、`coreml_latency_probe`、`ul_chain_replay`（如适用）保持通过。
- 全量 macOS/Ubuntu 构建测试。
- 真实 UE A/B 由用户执行：与 WP0 同一模型、配置、流量；打开/关闭共享引擎；记录 per-width predict、arm overhead、FAPI/HARQ、stale、CRC-KO。

**退出条件**：

- 无 job 丢失/输出错配；相同输入输出一致；
- 模型加载/engine 数量符合目标；
- 没有 p50/per-width predict 回归；如果仍有差异，记录为 ANE/模型本身；
- 共享路径在目标负载下没有引入新的 FAPI/HARQ/CB pool 事件。

---

### WP2：arm/模型实例的重复收敛

**问题**：日志中 4 个 receiver 与当前 `max_pusch_and_srs_concurrency` 的配置（用户配置中为 2）可能不一致，需确认是否为：

- PUSCH processor pool 的多个 processor；
- 每个 processor 内 `max_nof_concurrent_threads` 个 dependency；
- 两者叠加。

**任务**：

1. 从 `processor_factories.cpp`、`pusch_processor_pool.h`、`upper_phy_factories.cpp` 还原实际 arm 数：
   `nof_regular_processors × max_nof_concurrent_threads`（按代码实际配置）。
2. 先写一个统计/启动摘要；不改行为。
3. 确定有效并发路径：
   - 若 pool 已经提供了 N 个可并行 processor，则单个 processor 内多余的 dependency 应合并/减少；
   - 若多个 dependency 是为同一 processor 内的子任务并发（需要代码证据），保留；
   - 所有调整必须用真实 A/B 验证吞吐/延迟/CRC 不退化。
4. 与 WP1 的共享模型配合：
   - 即使模型共享，额外的 arm 仍会增加 plane/scratch 和任务上下文；
   - 目标 arm 数 = 有效 PUSCH 并发数（或明确必要的比例），不是简单地“越少越好”。
5. 增加测试或启动校验，防止以后再次出现“配置 2 并发却加载 4 套 arm/模型”的静默漂移。

**退出条件**：实际 arm 数和 resolved concurrency 有明确、可复现的对应关系；无吞吐/延迟回归；模型加载计数与预期一致。

---

### WP3A：UL processor depth 可配置与阶段对照

**问题**：`du_low_config_translator.cpp` 中 `ul_pipeline_depth = 6 * nof_slots_per_frame`；代码注释已说明：

- processor 只有在前一 slot 的 PDU task 完成后才接下一 slot；
- 6 帧是 D1 时延问题的临时 slack；
- durable fix 是停止把一个 processor 的 slot 串行在上一 slot 的 PDU task 后。

本次 30 kHz 下 6 帧约 60ms，CE 最大等待 127.5ms；FAPI 报 `UL processor is busy`，随后 HARQ timeout/CB pool。

**任务**：

1. 将 `ul_pipeline_depth` 做成明确的 expert 配置字段（建议以帧或 slot 数为单位，默认保持 6 帧；名称/位置按现有 `du_low` 配置约定评审）。
2. 增加配置解析、YAML writer/CLI if needed、单元测试；默认行为不变。
3. 做受控 A/B：
   - 相同模型、UE 数、PRB 分布、负载；
   - 6 vs 12 vs 16 帧（另可按需 8）；每条 5 分钟；
   - 观察 FAPI busy 次数、failed reserve、CB pool、HARQ/CRC/UCI discard、`ul_pipeline` stale、CE p99、吞吐/CRC-KO。
4. 若 depth 增加后 FAPI busy 下降但 p99/吞吐变差，明确记录为“以延迟换缓冲”；不得默认开启。
5. 若 6→16 帧仍无法消除 FAPI busy，说明根因不在缓冲深度，进入 WP3B/模型边界分析。
6. 同时核对 `pusch_processor_pool` 的 queue full 日志；本次没有看到它，说明主要是 UL repository/processor 层而不是 PUSCH pool；后续保持这个区分。

**退出条件**：有明确数据表明某个 depth 在目标负载下是否改善 FAPI/HARQ 指标；默认值未变；有回退配置。

---

### WP3B：slot 与 PDU task completion 的解耦（结构性修复）

**问题**：给 `ul_pipeline_depth` 加缓冲只能延后失败，不解决“一个 processor 要等前一 slot 的 PDU 全部完成”的结构。代码注释已经把 durable fix 指向解耦。

**任务**：

1. 与 WP3A 并行做设计 spike（不先大改）：
   - 明确 processor、slot repository、grid、HARQ buffer 的生命周期；
   - 找出当前 FSM 中必须等待 PDU completion 的状态点；
   - 评估“接收下一 slot 时允许前一 slot PDU 任务仍在运行”的最小安全改动；
   - 评估对 FAPI/HARQ/资源池/内存的影响。
2. 如设计可行，拆为独立 WP 实施；至少需要：
   - 新的状态/资源释放契约；
   - 多 slot 并发场景的 FSM 单测；
   - FAPI busy/UL processor busy 回归测试；
   - 内存/资源使用评估。
3. 如果设计评估显示改动风险/规模不符合本期范围，记录为后续专项，不在未验证前改默认行为。

初版设计评审已写入 `wp3b_slot_pdu_decoupling_design.md`：基于 6/12/16 帧目标压力均约 90% stale 的结果，暂不建议直接做大规模 FSM 解耦，先补 arm 占用/排队测量。

**退出条件**：有一份可审阅的“改动设计/风险/资源”结论；要么实施并验证，要么记录为“不做/后续专项”的评审结论。

---

### WP4：线程优先级与主机调度归因（本阶段不做，2027-01-01）

> 关闭理由：当前默认 c64 的 612 推理约 6–8ms，2 arm 服务不足；CPU depth=6 与 4 arm 对照已定位主因在 AI/ANE，不在 OS 抢占；线程优先级无法增加服务率。若未来选定模型后出现无法由服务率解释的 jitter，再按需重开，原 1–2 天归因工作不再阻塞本阶段。

**问题**：本次 CE p99 23.9ms/max127.5ms，而 `predict` max 9.7ms；可能存在：

- UL processor/queue 等待（WP3）；
- PUSCH/AI worker 线程被 OS 抢占；
- 4–32 个 engine worker/keepalive 的调度噪声；
- 主机上其他训练/编译/诊断进程。

**任务**：

1. 用现有 macOS 线程优先级/调度设施，记录每个关键线程的 CPU、QoS、`ivcsw`、被抢占窗口（至少：PUSCH executor、upper PHY UL worker、CoreML worker）。
2. 先做**无代码 A/B**：
   - 空闲主机 vs 同负载；
   - `sudo`/实时调度 enabled vs disabled；
   - 单 UE vs 多 UE；
   - 同一目标压力下 `--expert_phy.phy_pipeline cpu`（classic receiver，无 AI）对照；
   - 关闭/开启非关键后台进程；
   - 必要时关闭/减少 keepalive 做对照（仅测试）。
3. 如果线程优先级是主要变量，才考虑：
   - 提高 CoreML worker/PUSCH executor 的 QoS/实时优先级；
   - 减少 worker 数量/共享 engine（WP1）；
   - 避免 host QoS 把关键线程降频。
4. 不在无证据情况下默认改变系统调度优先级；所有改动有 A/B 回退。

**退出条件**：能把 127ms 级别的 CE 等待分解为“队列/FSM”与“OS 抢占/主机”两部分；至少给出一组可复现的 clean host 数据。

---

### WP5：第 4 项 arm 微优化（可选；本阶段不做，2027-01-01）

> 关闭理由：预期改善 <0.2ms，而 c64 612 约 6–8ms，4 arm 甚至使单次延迟翻倍而总吞吐不增；微优化不能补足模型容量缺口。小模型只是容量对照、存在质量损失，不能用“换小模型”证明 WP5 不需要；WP5 关闭的原因是它无法解决既定 c64 模型的瓶颈。若后续选定不同的模型并需要压缩时延，再重评。

**前置**：WP1–WP4 完成后；且 WP0 的 `plane/deliver` 数据仍显示有收益；否则不做。

候选：

- `plane`：对窄桶只组装所需窗口和 LS，而不是每次写完整 612 子载波平面；
- `coreml_nn_engine`：减少每次调用的 `MLMultiArray`/feature provider 创建，按 engine 预分配或复用；
- `deliver`：LLR 量化/解扰/投递的循环优化；
- 任何优化都必须保持 LLR 数值/契约不变。

**门**：单次调用 p50/p99 上可测量改善，且大于噪声；不得以牺牲正确性或可维护性换几微秒。**当前预期 <0.2ms，不应优先于 WP1–WP3。**

---

## 5. 测试矩阵

### 5.1 单元/离线测试

- 共享 engine 并发调用：多线程、不同长度/宽度、不同输入/输出，比较串行基准；无 job 覆盖、无死锁、停止行为。
- 模型加载/arm 数量：factory/pool 构造后 engine 数为预期；共享路径只加载一套。
- keepalive buffer 16 通道：Engine 对 modcond 模型的 keepalive 不再越界；无 ASAN 时至少在长度检查/测试中断言。
- UL processor depth/config：解析、默认值、YAML/CLI、FSM/repository 深度单测。
- FAPI/UL 队列测试：当 processor/repository 满时的行为、无资源泄漏。
- 现有 `depth3_engine_check`、`coreml_latency_probe`（macOS）、`ul_chain_replay`、PUSCH/upper PHY 单测。
- 所有新增行为必须有单测/回归；不再产生“无可观测日志的可选代码”。

### 5.2 构建与全量测试

每个 WP 完成后：

- macOS：全量构建 + 全量 CTest（CoreML 相关目标必须实际运行）；记录注册/执行/跳过数量。
- Ubuntu：全量构建 + 全量 CTest；CoreML 专有测试不能执行的部分以编译/跳过说明，不得用“未运行”替代。
- `reuse lint`：新增文件/改动不得扩大已知未许可清单；已知 26 个 doc 资产边界不扩大。
- 与 WP0 基线相同的测试目标；保存失败清单与回退点。

### 5.3 实链 A/B（用户执行）

强制口径：

- `sudo`；`--log.all_level warning`；`OCUDU_DEPTH3_TIMING=1`；
- 固定同一模型（当前 c64）、同一配置、同一 UE 数/流量；
- 启动后至少 2 分钟预热；至少 5 分钟连续流量；
- 不并发训练/编译/重负载；记录系统负载；
- 至少两组：单 UE（延迟对照）与 2027-01-01 同等级多 UE/宽分配负载（压力对照）。

每条腿记录：

- `[depth3-timing]`：window mix、per-width mean predict、`plane/forward/deliver/predict/estimate/report` 分位；
- `[ul_pipeline]` p50/p95/p99、`stale` 数/均值/max；
- `[ul_channel_estimation]` p99/max，并标注它不是 LS；
- FAPI `UL processor is busy`、`failed to reserve buffer`、`exhausted CB pool`、HARQ/CRC/UCI discard、RF real-time failure；
- 最终 CRC-OK/CRC-KO、吞吐、RLF/HARQ abandonment、ping/控制面；
- 启动/停止时间、模型加载/arm/engine 数量、resolved PUSCH concurrency、主机的 CPU/内存/温度/负载。

**最终验收以最终 CRC-KO（以及链路稳定性）为准，不用 AI coverage 计数代替。**

---

## 6. 建议的验收门（WP0 后冻结）

以下为**建议值**；WP0 采集干净基线后，用户确认一次，之后不再临时改口。

| 门 | 内容 | 建议通过标准 |
|---|---|---|
| **G0 正确性** | 共享/队列/arm 收敛不改变计算结果 | 相同输入下 LLR/CRC 与旧路径一致；并发测试无输出覆盖/丢失；无新崩溃 |
| **G1 资源** | 模型实例和线程收敛 | engine 从约 32 降到约 8（按实际 arm 数）；启动日志可证明；arm 数匹配有效 concurrency |
| **G2 第 4 项不回归** | arm CPU/glue | `plane+deliver+forward−predict` 的 p50/p99 不差于基线；可记录微增益 |
| **G3 第 5 项调度** | 队列/尾部 | 在目标干净负载下：FAPI UL busy=0、failed reserve=0、CB pool=0、HARQ timeout=0；stale 比例和 CE p99 显著下降（相对 2027-01-01 压力基线）；无新的 RLF |
| **G4 模型宽度边界** | p50/p90 的模型部分 | 不改模型时，与宽度 mix 相关的 p50/p90 不承诺下降；如 FAPI busy 仍存在，明确标注为模型服务时间不足，转入模型决策，不伪造代码收益 |
| **G5 工程** | 构建/测试/许可 | macOS + Ubuntu 全量构建测试通过；无新增失败；无新增无许可证文件 |
| **G6 实链** | 用户飞行 | 最终 CRC-KO 不劣于同模型基线；无新增 RLF/HARQ abandonment；无线样点连续性/实时报警不恶化 |

---

## 7. 风险与回退

| 风险 | 影响 | 缓解/回退 |
|---|---|---|
| 共享 engine 后同一 bucket 调用串行化 | 并发场景延迟可能变差；与旧路径不同 | 先做 per-engine 调用锁/队列与并发基准；保留旧路径开关；A/B 不通过则回退 |
| 当前 engine 不是为多调用者设计 | job 覆盖/输出错配/死锁 | 并发单测；输入输出指针不共享；使用任务/条件变量超时；代码 review |
| 4 个 arm 实际是必要并发 | 盲目减少会降低吞吐 | WP0/WP2 先还原 resolved concurrency；只移除有证据的重复；保留旧配置 |
| 增大 `ul_pipeline_depth` | 内存上升、p99/CE 等待加深；掩盖根因 | 默认不改；只在专用实验配置验证；记录内存与延迟；不能当 durable fix |
| FAPI/HARQ/CB pool 来自模型服务时间而非代码 | 代码修复无法达到零错误 | G4 明确模型边界；必要时记录为模型决策的前提；不夸大 WP 效果 |
| 主机/训练/其他进程导致 127ms 尾 | 归因错误 | WP0/WP4 强制 clean host；多次复现；记录负载；必要时在专用空闲机飞行 |
| 实链压力覆盖多 UE/多 PUSCH 时 probe 语义 | 统计尾可能混入配对/多 PUSCH 影响 | 保存原始 slot 级/UE 级日志；使用 `[ul_slot_trace]`/PDSCH/PUSCH 计数校验；把模型宽混和调度尾分开 |
| 模型被提前更换 | A/B 不可比 | 本期固定模型；模型变更留到本方案结束后另开 |
| 新文件许可/清单遗漏 | CI/REUSE 退步 | 新增 `.md` 受 REUSE.toml 覆盖；不新增未许可二进制/资产；运行 gate |

回退策略：

- 共享 engine：保留旧路径开关，默认关闭；一旦 G0/G2/G3 任一失败，回退并记录。
- arm 收敛：保留原工厂/pool 配置；以配置/编译开关回退。
- `ul_pipeline_depth`：保留 6 帧默认；任何增大仅作为显式实验配置。
- 线程优先级：默认不变；A/B 失败即回退。
- 全部回退路径必须经过同样的单元测试/全量测试。

---

## 8. 里程碑与产出

| 里程碑 | 完成标志 | 主要产出 |
|---|---|---|
| **M0** | WP0 完成 | 干净基线报告、arm/engine/concurrency 审计、host/事件归因 |
| **M1** | WP1 完成 | 共享 engine 实现 + 并发测试 + 旧/新 A/B 报告 |
| **M2** | WP2 完成 | arm/factory/pool 收敛 + arm 计数回归测试 |
| **M3** | WP3A 完成 | depth 配置与对照数据；明确是否需要 WP3B |
| **M4** | WP3B 决策（完成） | **不做**：CPU depth=6/4-arm 证据将瓶颈归到 AI 服务吞吐；记录于设计评审与 §11.27 |
| **M5** | WP4 关闭 | 本阶段不做；不再作为 blocker，未来仅在模型服务已满足后的 jitter 场景按需重开 |
| **M6** | WP5 关闭 | 本阶段不做；<0.2ms 对 c64 6–8ms 服务缺口无决定作用 |
| **M7** | 总结 | 更新 `npu_live_deployment_memo.md`（追加式）、关闭计划、给出模型后续建议 |

工期为粗略估计，不含用户飞行排队与等待；每个 WP 的实际持续时间以测试/实链结果为准。

---

## 9. 需要用户/实施前确认的事项

> 2027-01-01：用户已批准按计划执行。模型固定、执行顺序和代码范围按本计划执行；干净基线的具体负载和实验主机条件仍待用户飞行时提供。WP0/WP1 实施记录见 §11。

1. **确认当前固定模型**：本期固定 `v7v7a_c64b18_e120swa`，不在 WP0–WP4 中替换；`v5_c24b12_e120swa` 仅作容量对照，存在容量/质量损失，不能据此改默认；模型选择留待后续。
2. **确认基线负载**：单 UE 延迟对照 + 2027-01-01 同等级多 UE/宽分配压力；是否采用 3 RNTI 的重载场景？是否还有别的目标负载？
3. **确认 arm 计数**：4 次 `base_w612` 探测对应的 4 个 receiver 是否就是用户预期的并发数？请提供启动时的 `[ul_lane_exec]`/模型加载日志，或允许在 WP0 用 info 启动确认。
4. **确认执行优先级**：按 `WP0→WP1→WP2→WP3→WP4→WP5` 推进，还是希望先做 UL depth/FSM？
5. **确认主机条件**：实链测量时是否有训练/编译并行；能否在 A/B 期间保持主机空闲、使用 sudo 和 warning 日志？
6. **确认配置变更边界**：WP3A 的 `ul_pipeline_depth` 可配置项默认保持 6 帧、仅在测试配置开启；是否允许新增该配置字段？
7. **确认代码工作范围**：WP1 的共享 engine 会触及 CoreML 并发接口和 PUSCH factory；是否先做设计评审再落地？

---

## 10. 附：本次分析对应的关键代码/日志索引

- 当前飞行日志：本地 `/tmp/gnb.log`，以及用户 terminal 的 `[depth3-timing]` 输出；建议在 WP0 复制到持久测试日志目录。
- 4 次 `base_w612` 探测失败：日志开头第 4–7 行；这是每个 `receiver` 的 bucket 探测一次，非功能错误。
- `[depth3-timing]` 分段定义：`lib/phy/upper/channel_processors/pusch/pusch_depth3_receiver_impl.cpp`。
- CoreML 前向/worker/keepalive：`lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_coreml_nn_engine.mm`。
- depth3 receiver 的模型绑定/桶加载：`lib/phy/upper/channel_processors/pusch/pusch_depth3_receiver_impl.cpp`。
- 每 dependency 创建 receiver：`lib/phy/upper/channel_processors/pusch/processor_factories.cpp`。
- PUSCH processor pool：`lib/phy/upper/channel_processors/pusch/pusch_processor_pool.h`。
- UL processor FSM/复用限制：`lib/phy/upper/uplink_processor_fsm.h`、`lib/phy/upper/uplink_processor_impl.cpp`。
- UL pipeline depth 与 durable-fix 注释：`apps/units/flexible_o_du/o_du_low/du_low_config_translator.cpp`。
- FAPI busy：`lib/fapi_adaptor/phy/p7/fapi_to_phy_fastpath_translator.cpp`。
- AI 输入平面的 LS / 组装：`lib/phy/upper/channel_processors/pusch/pusch_depth3_input_plane.cpp`。
- `[ul_channel_estimation]` / `[ul_equalization_demod]` 边界：`lib/phy/upper/channel_processors/pusch/pusch_processor_impl.cpp`。

---

## 11. 实施记录（2027-01-01）

### 11.1 WP0 代码审计

- `upper_phy_factories.cpp` 为 regular 和 UCI-only 各建一个 PUSCH factory；每个 factory 按
  `max_nof_concurrent_threads` 建 dependency arm。当前代码中 4 次 `base_w612` 与“2 个 factory × 2 个 arm”的结构一致，
  实际 arm 数由新的启动日志确认。
- 新日志：
  `[pusch_receiver] AI depth-3: N dependency arm(s) built; shared engine cache ON/OFF (M engine model(s) loaded)`。
  binding notes 仍按 factory 打印一次。
- 2027-01-01 用户 B0 基线（shared OFF）已采集：启动日志确认 regular/UCI 两个 factory 各 2 个 dependency arm，合计 4 arm；
  `shared engine cache OFF`，warning log 中 4 次 `base_w612` 探测失败。仍非完全干净的无线电基线，见 §11.5。

### 11.2 WP1 实现

- 新增 `pusch_depth3_engine_cache`。`OCUDU_DEPTH3_SHARED_ENGINE=1` 时，upper PHY factory 建一个 cache 并传给
  regular 与 UCI PUSCH factory；主模型、bucket、可选的 fast/narrow 路径都按路径共享一次加载结果。per-arm 的
  plane/LLR/noise/channel scratch 不变。
- `coreml_nn_engine` 的三个公开预测入口（depth-1、depth-3、depth-4）用调用锁串行化；共享 engine 的多个 arm
  不会覆盖同一个 worker job 槽。

- keepalive 输入缓冲按模型声明的输入通道数分配；当前 c64 modcond 模型为 16 通道，旧代码的 12 通道分配
  会在每 2 秒 keepalive 时越界读。
- 新增 `depth3_engine_concurrency_check`：校验 cache 命中同一 engine，并在多线程调用后与串行基线逐字节比较
  depth-3 输出；已加入 CTest（默认 shipped bundle 存在时）。
- 最终默认 ON（`=0`/false/off/no 回退）；不改变模型权重、结构、宽度、输入平面、LLR 计算或 UHD/收包策略；`configs/pinned_mcs27.yml`
  未改动。
- 若只绑定主图及 7 个 bucket，共享后每个 upper PHY 的模型 engine 数应从约 32（2 factory × 2 arm × 8）降到
  8；arm 数仍是 4。实际值以启动日志和用户 A/B 为准。

### 11.3 验证结果

- macOS：全量构建 `cmake --build build`（`ENABLE_DEPTH3_AI=ON`、`ENABLE_METAL_CHEST=ON`）通过；无 AI/Metal
  代理配置 `cmake --build build_default`（两项 OFF）全量通过。两者的 `gnb` 目标均通过。
- 定向 CTest：13/13 通过（含新 concurrency check；CUDA 无关的 depth-3、executor mapper 和 depth3 测量测试）。
  单独 c64 模型运行：2 线程 × 4、4 线程 × 8 均与串行基线一致；shipped default bundle 的 CTest 亦通过。
- 全量 macOS CTest（重新构建全部目标后，`ctest -j8`）：13,763 注册、16 DISABLED、13,747 执行；
  **13,747/13,747 通过**。此前缺失 `127.0.0.2` alias 的 26 个网络测试在本机补齐 loopback alias 后也全部通过；
  含新的 shared engine check 与 WP2 factory 测试。
- Ubuntu（jwang@192.168.31.211:~/work/ocudu，16 核、CPU-only）：`ENABLE_DEPTH3_AI=OFF`、`ENABLE_METAL_CHEST=OFF`；全量构建通过；`ctest -j16` 13,741/13,741 通过，3 个既有测试 skipped，0 failed（121.27s）。详见 §11.28。

### 11.4 待用户执行/下一步

1. WP1 最终默认已设为 ON（见 §0.0）：以结构性收益和未观察到负收益为依据；B2/B3 不是严格同条件配对，不能
   宣称性能已获证明；若出现回归，显式 `OCUDU_DEPTH3_SHARED_ENGINE=0` 回退 per-arm。
2. WP2 的 shared OFF（B4）和 shared ON（B5）均已确认 2 arm；shared ON 为 8 engine、`base_w612` 1 次，OFF 为
   16 engine、`base_w612` 2 次。两轮均无依赖失败/FAPI/CB/HARQ。唯一残余是 UCI overload/fallback 场景尚未触发。
3. 使用 sudo、warning、`OCUDU_DEPTH3_TIMING=1`、2 分钟 warmup、5 分钟腿、无训练/编译并行；保存完整
   stdout/stderr 与 `/tmp/gnb.log`。最终结论仍用 CRC-KO/link 稳定性，不用 AI coverage counters。
4. macOS 全量构建/CTest 13,747/13,747 通过；Ubuntu CPU-only 全量构建/CTest 13,741/13,741 通过（3 skipped，0 failed）。Ubuntu 无 NPU/GPU/Metal，CPU 模式无回归。
5. WP3A 完成且为负：6/12/16 帧目标压力均出现 FAPI/CB/HARQ、88.6–90.8% stale；depth 增加未消除。
   默认保持 6 帧；WP3B 设计后决定不做；WP4/WP5 本阶段关闭（见 §11.27）。当前优先模型容量/质量与最终验收。


### 11.5 B0 实链基线（2027-01-01，shared OFF）

- 命令：`sudo OCUDU_DEPTH3_TIMING=1 ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml --expert_phy.phy_pipeline npu
  --expert_phy.pusch_receiver_model .../v7v7a_c64b18_e120swa.mlmodelc --log.all_level warning`。
- 启动日志：regular/UCI 两个 factory 各 `2 dependency arm(s)`，合计 4 arm；shared cache OFF；4 次 `base_w612` error。
- `/tmp/gnb.log`（已留存 `/tmp/gnb_b0_shared_off_20270101.log`，08:38:56–08:48:37 UTC）：0 次 FAPI busy、0 次 reserve buffer、0 次 CB pool exhausted、0 次 UL discard；91 次 RF real-time
  （59 underflow、32 late），1 次 lower PHY downlink late。无线电告警仍贯穿各分钟，B0 只能作配对基线，不能称“干净腿”。
- 关闭汇总：`[ul_pipeline]` n=46,542，p50=3,058us、p95=5,698us、p99=7,285us；stale=1,715（3.7%），
  mean=10,820us、max=52,709us。`[ul_channel_estimation]` p99=218us、max=46,572us；
  `[ul_equalization_demod]` p99=8,840us、max=13,798us；`[ul_rx_wait]` p50=468us、p99=607us、max=7,826us。
- `[depth3-timing]` 是每个 arm 的私有计数：本次至少出现两条不连续序列（主序列到 48,500，另有 1,500 的稀疏序列），
  不能把两条拼成同一条 p50/p99 曲线。主序列的稳态窗口 p50 约 2.3–3.5ms、p99 约 7–9ms；1,500 序列的 per-width
  均值偏高，可能来自稀疏/冷状态 arm，需在 A/B 中单独确认。
- 结论：B0 比上一轮仍带 FAPI/HARQ/CB pool warning 的飞行干净得多，且没有 FAPI 排队；但 RF underflow/late
  仍多，A/B 必须在相同负载、主机和告警速率下比较，最终仍用 CRC-KO/link 稳定性和完整尾部分布判定。

### 11.6 B1 共享 engine 试飞（2027-01-01，shared ON；结构通过，性能对照无效）

- 启动日志确认：两个 factory 各 `2 dependency arm(s)`，均 `shared engine cache ON (8 engine model(s) loaded)`；
  1 次 `base_w612` 错误。4 arm → 8 engine 的结构目标达到（B0 为 32 engine）。
- `/tmp/gnb_b1_shared_on_20270101.log` 的 warning 统计与 B0 完全不同的量级：FAPI UL processor busy 494、
  failed to reserve buffer 2,217、CB pool exhausted 480、UL HARQ/CRC/UCI discard 1,397，RF real-time 仅 20。
  `/tmp/gnb_b1_shared_on_20270101.out` 只到 17:06:32，而 gNB 到 17:08:52 才停止，关闭汇总
  (`[ul_pipeline]`/CE/`ul_rx_wait` 等) 没有捕获；本轮无法给最终尾部分布。
- 启动后前约 4 分钟仍是 64QAM/256QAM；17:00:19 起 scheduler 开始给出 QPSK、51 PRB，warning storm 也在
  17:00:19 开始（首条 FAPI busy 为 slot 728.7）。B0 的窗口以 252 为主，B1 后期窗口以 612 为主
  （例如 55500 forward 时 window mix 612x379/512，B0 正常窗口 252x310/512）。所以 B0 与 B1 不是同一
  负载/信道条件的 A/B：FAPI/CB/HARQ 风暴至少与这次 QPSK/51 PRB 负载跃迁同时发生，不能归因给共享 engine。
- B1 的 612-heavy 窗口出现明显的 `forward − predict` 差（如 forward p50≈9.6ms、predict p50≈4.9ms），
  提示共享 engine 的调用锁会出现跨 arm 的排队等待；但 B0 中第二个稀疏 arm 的 per-width 均值本来就偏高，
  且当前轨迹无同条件 shared OFF 对照，不能判定这是共享 engine 引入的净回归。
- 结论：G1（engine 数）通过；G2/G3 未验证；本轮不是有效 A/B。**当时决定维持 `OCUDU_DEPTH3_SHARED_ENGINE` 默认 OFF**，
  需要在同一 612-heavy/QPSK、同 UE 数、同主机负载下补一条 shared OFF 对照，并完整捕获关闭汇总后再判定；
  最终交付已按 §0.0 改为默认 ON。

### 11.7 B2 shared ON 干净腿（2027-01-01，256QAM/252-heavy；A/B 对照）

- 启动日志：两个 factory 各 `2 dependency arm(s)`、`shared engine cache ON (8 engine model(s) loaded)`；
  1 次 `base_w612` error。结构目标再次确认。
- `/tmp/gnb_b2_shared_on_clean_20270101.log`：0 FAPI busy、0 reserve buffer、0 CB pool exhausted、0 UL discard；
  RF real-time 31（26 underflow、5 late），lower PHY late 2；运行约 9m28s。
- 关闭汇总与 B0（shared OFF）对照：

| 项目 | B0 OFF | B2 ON |
|---|---:|---:|
| FAPI/CB/HARQ warning | 0 | 0 |
| RF real-time | 91 | 31 |
| `[ul_pipeline]` p50 / p95 / p99 | 3,058 / 5,698 / 7,285 µs | 3,038 / 4,272 / 5,755 µs |
| `[ul_pipeline]` stale | 1,715（3.7%） | 396（0.8%） |
| `[ul_pipeline]` stale max | 52,709 µs | 17,324 µs |
| `[ul_channel_estimation]` p99 / max | 218 / 46,572 µs | 23.7 / 6,845 µs |
| `[ul_equalization_demod]` p99 / max | 8,840 / 13,798 µs | 6,515 / 11,012 µs |
| `[ul_by_size]` CRC-OK hops | 48,257 | 50,404 |
| engine 数 | 32 | 8 |

- B2 的 per-width predict 均值与 B0 接近（252：2910→2813us，612：6446→6360us，540：5578→5570us；
  其余宽度互有 ±10% 波动），没有出现 B1 那种 612-heavy 下的 `forward − predict` 大量等待。
- 归因限制：B2 的分配混合同样以 252 为主（45,500 forward 时约 80%，B0 约 52%），且 RF warning 更少、`load1` 尾部更低
  （7.84 vs 10.42）。因此 p99/CE/EQ 的下降不能全部记在共享 engine 上；其中一部分来自更轻的无线电/主机尾和
  更窄的分配。B1 的 FAPI 风暴则明确与 17:00:19 的 QPSK/51 PRB 负载跃迁同时发生，B2 证明共享 engine 本身
  在 256QAM 干净腿下可以稳定运行。
- 结论：G1 通过；G2/G3 在 256QAM/252-heavy 下无回归且读数有利，但 B0/B2 的流量混合与 RF warning 速率仍不完全
  匹配。再补一条相同窗口混合、相同 RF 状态的 OFF/ON 配对腿，并拿到最终 CRC-KO/link 指标后，才决定是否改变
  `OCUDU_DEPTH3_SHARED_ENGINE` 的默认值（当时仍默认 OFF；最终见 §0.0）。

### 11.8 B3 shared OFF 匹配腿（2027-01-01，256QAM/252-heavy；A/B 对照）

- 启动未设置 `OCUDU_DEPTH3_SHARED_ENGINE`；`/tmp/gnb_b3_shared_off_clean_20270101.log` 有 4 次
  `base_w612` error，与 4 个 per-arm engine 一致。0 FAPI busy、0 reserve buffer、0 CB pool exhausted、
  0 UL discard；RF real-time 7（全部 underflow），lower PHY late 1；运行约 9m45s。
- B2/B3 对照（均为 256QAM、252-heavy、无 FAPI/CB/HARQ）：

| 项目 | B2 ON | B3 OFF |
|---|---:|---:|
| engine 数 | 8 | 32 |
| `[ul_pipeline]` p50 / p95 / p99 | 3,038 / 4,272 / 5,755 µs | 3,026 / 5,296 / 7,266 µs |
| stale | 396（0.8%） | 1,299（2.7%） |
| stale max | 17,324 µs | 45,709 µs |
| `[ul_channel_estimation]` p99 / max | 23.7 / 6,845 µs | 47.8 / 42,240 µs |
| `[ul_equalization_demod]` p99 / max | 6,515 / 11,012 µs | 8,530 / 14,762 µs |
| `[ul_rx_wait]` p99 | 618.4 µs | 619.3 µs |
| CRC-OK hops | 50,404 | 50,183 |

- B3 的 RF warning（7）反而少于 B2（31），`load1` 尾部也更低（6.01 vs 7.84），但它仍有 CE 单点 42.2ms
  离群、更宽的分配混合（45,500 forward 时 252 约 63%，B2 约 80%）以及更多 324/396/468 grant；因此不能把
  p99/CE 的 B2 优势全部归因于 shared engine。B2 的多数 per-width predict 均值略低，但两腿互有变化。
- 结论：这轮排除了“B2 的干净读数只是因为 shared engine 减少 RF warning”这一简单解释；共享 engine 在
  当前 256QAM/252-heavy 条件下没有显示回归，结构 G1 通过，A/B 方向有利，但仍不是同一分配混合的严格配对。
  当时建议保持 `OCUDU_DEPTH3_SHARED_ENGINE` 默认 OFF；最终交付按 §0.0 改为 ON（结构性收益、未观察到
  负收益；真实手机条件下无法严格配对），并以 `=0` 保留回退。

### 11.9 WP2：UCI/regular factory 共享 receiver dependencies（2027-01-01）

- 审计修正：实际 arm 数不是 `nof_regular_processors × max_nof_concurrent_threads`。`pusch_processor_pool_factory`
  创建 16 个 regular wrapper processor（`pusch_decoder_executor` 非零时），它们共享 regular factory 的同一
  `concurrent_dependencies` 池；该池容量是 `max_nof_concurrent_threads`（本次 2）。UCI-only factory 另建一份
  同样的依赖池，所以之前启动日志里是 2 个 factory × 2 arm = 4 arm。
- 变更：新增
  `create_pusch_processor_factories_sw(config, uci_decoder_factory)`，两个 factory 共享 regular factory 的
  receiver dependency pool；UCI factory 只换成 empty PUSCH decoder，不再创建第二套 estimator / demodulator /
  demux / UCI decoder / depth3 receiver。upper PHY 改用该入口。
- 目标结果：receiver arm 4 → 2（两个有效 PUSCH 并发），factory 对象仍为 2 个（UCI 需要不同的 decoder 契约）。
  `OCUDU_DEPTH3_SHARED_ENGINE=1` 时模型 engine 仍为 8 个；共享关闭时模型 engine 从 32 降到 16
  （2 arm × 8）。启动日志预期：
  - regular：`2 dependency arm(s) built; shared engine cache ON/OFF ...`；
  - UCI：`UCI-only factory shares 2 dependency arm(s) with the regular PUSCH factory; no additional AI receivers loaded`；
  - `base_w612`：shared ON 1 次、shared OFF 2 次（之前为 1/4）。
- 测试：`PuschProcessorFactoryTest.UciFactorySharesReceiverDependencies` 以 spy factory 验证
  `max_nof_concurrent_threads=3` 时 estimator / demodulator / demux / UCI decoder 各只创建 3 份，而不是 6 份。
  `pusch_processor_unittest` 通过；全量 macOS 构建通过，`ctest -j8` 13,747/13,747 通过。
- 风险：UCI fallback 现在与 regular 共享同一 2-arm 池，不能再提供额外的第 3/4 个 AI arm；这正是 WP2 的收敛目标，
  但需用户飞行确认 UCI/HARQ 和吞吐无回归。若需要在 UCI 拥塞时保留额外容量，应显式回退到旧的双池实现。

### 11.10 WP2 OFF 实链确认（2027-01-01）

- 启动日志：regular `2 dependency arm(s) built; shared engine cache OFF`；regular 两臂的 PURE/绑定日志正常；
  UCI `shares 2 dependency arm(s) ... no additional AI receivers loaded`；`base_w612` 2 次（2 arm × 1）。
  原 4 arm 的第二个 UCI 组消失。
- `/tmp/gnb_b4_wp2_shared_off_20270101.log`：0 FAPI busy、0 reserve buffer、0 CB pool exhausted、0 UL discard、
  0 `Failed to retrieve PUSCH processor dependencies`、0 `PUSCH processing queue is full`；RF real-time 16
  （11 underflow、5 late），lower PHY late 0。运行约 8m20s。
- 关闭汇总：`[ul_pipeline]` n=38,144，p50=3,045us、p95=5,792us、p99=7,274us；stale=1,407（3.7%），
  max=54,119us；CE p99=33us、max=46,948us；EQ p99=8,066us；CRC-OK 39,551。
- 与 B3（旧代码 4 arm OFF）相比：B3 的 252 占比约 63%，本次约 33%，本次分配更宽，但 p99（7,274 vs 7,266us）
  基本持平；CE/EQ p99 较好，RF warning 更多、run 更短。这是“无回归”的正面信号，但仍不是同流量混合的配对，
  不能把收益单独归因给 WP2。
- 本轮没有出现 `Processing UCI`/UCI fallback 记录，因此“UCI 与 regular 共享同一 2-arm 池”这一 WP2 变更还没有
  被真实 UCI fallback 压力覆盖。下一步需要 shared ON（确认 2 arm + 8 engine + 1 次 base error），并在有 UCI
  overload 的场景下确认 UCI/HARQ 不退化。

### 11.11 WP2 shared ON 实链确认（2027-01-01）

- 启动日志：regular `2 dependency arm(s) built; shared engine cache ON (8 engine model(s) loaded)`；UCI
  `shares 2 dependency arm(s) ... no additional AI receivers loaded`；`base_w612` 1 次。结构确认：
  4→2 arm、shared ON 下 8 engine。
- `/tmp/gnb_b5_wp2_shared_on_20270101.log`：0 FAPI busy、0 reserve buffer、0 CB pool exhausted、0 UL discard、
  0 dependency-retrieve failure、0 PUSCH queue full；RF real-time 20（10 underflow、10 late），lower PHY late 0。
  运行约 9m04s。
- 关闭汇总：`[ul_pipeline]` n=43,415，p50=3,073us、p95=5,805us、p99=7,264us；stale=2,222（5.1%），
  max=28,819us；CE p99=24us、max=21,265us；EQ p99=8,547us；CRC-OK 45,637；`load1` tail=3.84。
- 与 WP2 OFF（B4）对比：B4/B5 均为 2 arm；B5 的 324 占比更高、252 占比更低（B4 252 约 33%，B5 约 22%），
  分配更宽，但 p99 基本持平（7,264 vs 7,274us）；B5 CE p99 更低于 B4，EQ p99 高于 B4，stale 比例更高。
  没有发现 FAPI/CB/HARQ 或依赖池失败；因此 WP2 的结构目标与 shared ON 的 8 engine 目标均已完成验证。
- 仍未触发 `Processing UCI`/UCI fallback；共享 2-arm 池在 UCI overload 下的行为仍是残余风险。

### 11.12 WP3A：UL pipeline depth 可配置（2027-01-01）

- 新增 expert_phy 字段 `ul_pipeline_depth_frames`，默认 **6 frames**（30 kHz 下 120 slots = 60 ms），范围
  1..32；CLI 为 `--expert_phy.ul_pipeline_depth_frames`，YAML writer 输出该字段，validator 拒绝 0 和 >32。
-  translator 不再硬编码 `6 * nof_slots_per_frame`，而是
  `ul_pipeline_depth_frames * nof_slots_per_frame == upper_phy_cell.nof_ul_rg`；启动时输出
  `[ul_pipeline_cfg] cell N: depth D slots (F frame(s) x S slots/frame)`（warning 级也能看到），便于 A/B 核对生效值。
- 测试 `ul_pipeline_depth_frames_default_and_override` 验证默认 6、12/16 可选、0/33 被拒绝；
  `du_low_phy_pipeline_test` 通过。默认值仍为 6，不改变现有配置行为。全量 macOS 构建通过，
  `ctest -j8` 13,747/13,747 通过。
- 待用户 A/B：同一 UE/负载下分别用 6、12、16 frames（CLI 覆盖，不改 `configs/pinned_mcs27.yml`），
  记录 FAPI busy、CB pool、HARQ/CRC/UCI discard、`[ul_pipeline]` stale、CE p99、CRC-KO/link 稳定性；
  加深 depth 只是缓冲，不替代 WP3B 的槽位/PDU 解耦。

### 11.13 WP3A 6 帧基线（2027-01-01，shared OFF）

- 启动确认：`[ul_pipeline_cfg] cell 0: depth 120 slots (6 frame(s) x 20 slots/frame)`；regular 2 arm、
  shared engine OFF、`base_w612` 2 次；UCI shares 2 arms。
- `/tmp/gnb_b6_wp3a_depth6_20270101.log`：0 FAPI busy、0 reserve buffer、0 CB pool exhausted、0 UL discard、
  0 dependency/queue failure；RF real-time 22（12 underflow、10 late），lower PHY late 0。运行约 9m22s。
- 关闭汇总：`[ul_pipeline]` n=45,845，p50=3,034us、p95=5,090us、p99=7,119us；stale=810（1.8%），
  max=28,581us；CE p99=23.4us、max=18,482us；EQ p99=7,566us；CRC-OK 46,655；`load1` tail=3.47。
- 本腿是 256QAM、252 约 54% 的稳态负载，**没有触发 FAPI busy/CB pool/HARQ discard**；因此它验证了
  6 帧配置和低负载尾部分布，但没有给 WP3A 的“加深 depth 是否能缓解 FAPI busy”提供目标压力条件。
  12/16 帧若仍在同样 256QAM 负载下运行，只能看内存/稳态开销，不能验证 FAPI 缓解；需要在 B1 一类
  QPSK/51 PRB、612-heavy 的目标压力下重做 6/12/16 对照。

### 11.14 目标压力场景的复现配方（2027-01-01；单手机更正）

> 2027-01-01 用户澄清：B1 的 40 个 RNTI 是**同一部手机**多次 RLF/重新接入时被分配的多个 RNTI，
> **不是多 UE**。此前本节“3/5 个 UE”的推断作废；下面以单手机复现 B1 目标压力为准。

B1 的目标压力指纹（`/tmp/gnb_b1_shared_on_20270101.log/.out`）：

- 17:00:19 起 QPSK/51 PRB 进入调度；`[sched-mcs]` 中 QPSK/51PRB 样本 54 个，MCS 0–4，SINR
  约 −22.4…+4.9 dB；FAPI busy 从同一秒开始。
- 612-heavy：17:05:56 的 window mix 为 612x379/512；随后 FAPI busy 494、reserve buffer 2,217、
  CB pool 480、UL discard 1,397。
- 单手机低 SINR 下出现 40 个 RNTI、UE index 到 41、22 次 RLF（RLC max ReTxs、MAC CRC/HARQ/CSI 失败）：
  这是重连 churn 的指纹，不是多 UE 同时在线。该腿不是干净的 A/B 对照，但仍定义了目标行为。

复现步骤（用户执行，agent 不运行真实 UE）：

1. 用同一 n78/20 MHz/30 kHz 配置启动 gNB；WP3A 对比时保持 shared engine 设置一致，并固定
   `--expert_phy.ul_pipeline_depth_frames` 为 6/12/16 之一。
2. 接入**一部**手机，确认 UE context 与 PDU 会话建立；手机上运行 `iperf3 -s`。
3. 先在较好信号下从核心网侧起上行满缓冲流量：
   `iperf3 -c <UE_IP> -R -t 300 -P 4`（`-R` 是手机发、gNB 收）。runbook 记录 8 Mbit/s 时中位授权已到
   51 PRB；目标是持续 backlog，不是一次 ping。`run_iperf_ladder.sh <UE_IP> 8M 0` 也可用于定速率阶梯。
4. 通过移动手机或增加射频衰减把 SINR 降到 QPSK 区间，直到 `[sched-mcs]` 出现 MCS 0–4、QPSK、51 PRB。
   B1 的 QPSK51 样本 SINR 约 −22…+5 dB；建议从约 0…+5 dB 开始，逐步增加衰减，避免一开始就彻底失联。
5. B1 的 RLF/重连是伴随现象：低 SINR 下手机可能反复掉线并分配新 RNTI（本次观察到 40 个）。如果目标是
   **复现 B1 的行为**，让重连自然发生并记录 `RLF detected`/RNTI 变化；如果目标是**可控的 WP3A A/B**，优先
   停在“仍保持连接但调度 QPSK/51 PRB”的临界点，避免把 RLF churn 当成 depth 效果。两种模式要分开记录。
6. 手机重连后 IP 可能变化，主机侧 iperf 需要重新连到新地址；用 UPF 日志的最近 IPv4 会话或
   `run_iperf_ladder.sh` 的探测逻辑找回地址并重启流量。为了让 6/12/16 可比较，A/B 期间应使用同一衰减、
   同一流量脚本，并记录每次重连。
7. 目标达标判据：`mod=QPSK` 且 `prbs=51`；`[depth3-timing] window mix` 中 612 占主导（B1 约 70%+）；
   warning log 出现 `FAPI UL processor is busy`，并出现 reserve buffer / CB pool / HARQ discard。
   若 QPSK/51 已出现但无 FAPI busy，可略降 SINR 或让重连 churn 发生；仍没有则记录“未复现”。
8. 目标状态下跑 6/12/16 帧：2 分钟 warmup 后至少 5 分钟，warning + `OCUDU_DEPTH3_TIMING=1`，保存完整
   stdout/stderr 和 `/tmp/gnb.log`。比较 FAPI/CB/HARQ、`[ul_pipeline]` stale、CE p99、内存和 CRC-KO/link；
   不要只保留 `[depth3-timing]` 片段。

单手机场景下，**不需要也不能靠多 UE 数量**放大压力；变量是 SINR/衰减、上行 backlog 和是否允许自然重连。
若 B1 的 FAPI 风暴只在重连 churn 下出现，应把它记录为“低 SINR/RLF 压力”而不是稳定的多 UE 服务压力。

### 11.15 WP3A 12 帧目标压力腿（2027-01-01，单手机；shared OFF）

- 启动确认 `[ul_pipeline_cfg] cell 0: depth 240 slots (12 frame(s) x 20 slots/frame)`；regular 2 arm、
  shared OFF、`base_w612` 2 次；UCI shares 2 arms。
- 本次是单手机 + `iperf3 -c 10.45.0.18 -R -t 300 -P 4` 的满缓冲上行；iperf 记录 1.14 Mbit/s、
  30.2 MB / 221.3 s。调度出现 QPSK/51 PRB（MCS 0，SINR −18.9/−26.8 dB）以及 256QAM/51 PRB；
  `[depth3-timing]` window mix 612 约 70%+，因此目标压力（单手机低 SINR/满缓冲/宽分配）已复现。
- `/tmp/gnb_b7_wp3a_depth12_stress_20270101.log`：FAPI busy 41、reserve buffer 792、CB pool 316、
  UL HARQ/CRC/UCI discard 414；RF real-time 49；RLF 6；7 个不同 RNTI。运行约 5m53s。
- 关闭汇总：`[ul_pipeline]` samples=1,016，p50=4,984us、p95=7,572us、p99=7,904us；stale=9,995，
  mean=39,679us，max=137,903us；stale 占比约 **90.8%**（9,995/(1,016+9,995)，与 11,011 个 CRC-OK hops 对齐）。
  CE mean=28,051us、p99=103,834us、max=129,319us；EQ p99=9,804us；`[ul_rx_wait]` 仍正常（p99=603us）。
  说明瓶颈在上层 UL/CE 队列，而不是 NPU 前向或无线接收等待。
- 12 帧仍出现 FAPI busy/CB/HARQ 和大规模 stale；depth 从 6 加倍到 12 没有消除目标问题。但本腿的负载
  （QPSK/51PRB、612-heavy、低 SINR）与 B6 的 6 帧基线不同，仍缺同条件的 6/16 帧配对，不能只凭 12 帧下结论。
  下一步至少补同条件 depth=6 和 depth=16；若 16 帧仍有 FAPI busy/CB/HARQ，按计划进入 WP3B。

### 11.16 WP3A 6 帧目标压力腿（2027-01-01，单手机；shared OFF）

- 启动确认 `[ul_pipeline_cfg] cell 0: depth 120 slots (6 frame(s) x 20 slots/frame)`；regular 2 arm、
  shared OFF、`base_w612` 2 次。
- 单手机 `iperf3 -c 10.45.0.18 -R -t 300 -P 4`：88.9 MB / 236.7 s = 3.15 Mbit/s；`[depth3-timing]`
  window mix 612 约 60–70%，612-heavy 目标压力成立。可见 `[sched-mcs]` 片段为 64QAM/256QAM 51 PRB，
  没有在这段摘录中确认 QPSK/51；B7 的 QPSK/51 条件并未被完全复刻。
- `/tmp/gnb_b8_wp3a_depth6_stress_20270101.log`：FAPI busy 78、reserve buffer 588、CB pool 243、
  UL discard 381；RF real-time 9；RLF 2；3 个不同 RNTI。运行约 5m18s。
- 关闭汇总：`[ul_pipeline]` samples=3,696，stale=28,801，**stale 占比 88.6%**
  （28,801/(3,696+28,801)=32,497 个 CRC-OK hops）；CE mean=22,748us、p99=87,941us、max=134,526us；
  EQ p99=9,770us；`[ul_rx_wait]` p99=605us。说明 6 帧在目标压力下同样出现严重上层排队。
- 与 12 帧（B7）对比：B8 的 stale 比例略低（88.6% vs 90.8%）、CE p99 更低（87.9 vs 103.8 ms）、
  iperf 吞吐更高（3.15 vs 1.14 Mbit/s），但 RF warning 更少（9 vs 49）、RLF 更少（2 vs 6），且 FAPI busy
  反而更多（78 vs 41）。负载/RF 条件未配对，不能把差异归因于 depth；只能确认 6 帧和 12 帧都没有消除
  FAPI/CB/HARQ 与 >88% stale，12 帧没有带来可见改善。

### 11.17 WP3A 16 帧目标压力腿（2027-01-01，单手机；shared OFF）与 WP3A 结论

- 启动确认 `[ul_pipeline_cfg] cell 0: depth 320 slots (16 frame(s) x 20 slots/frame)`；regular 2 arm、
  shared OFF、`base_w612` 2 次。
- 单手机 `iperf3 -c 10.45.0.18 -R -t 300 -P 4`：64.2 MB / 251.3 s = 2.14 Mbit/s；612-heavy，可见
  64QAM/256QAM 51 PRB。
- `/tmp/gnb_b9_wp3a_depth16_stress_20270101.log`：FAPI busy 35、reserve buffer 516、CB pool 165、
  UL discard 438；RF real-time 27；RLF 5；9 个不同 RNTI；运行约 6m44s。
- 关闭汇总：`[ul_pipeline]` samples=3,119，stale=27,780，**stale 占比 89.9%**（27,780/(3,119+27,780)
  =30,899 个 CRC-OK hops）；CE mean=24,937us、p99=92,296us、max=132,771us；EQ p99=9,805us；
  `[ul_rx_wait]` p99=605us。
- WP3A 结论：6/12/16 帧在目标压力下都出现 FAPI busy/CB/HARQ 和 88.6–90.8% stale；加深 depth
  **没有消除**目标问题，也没有形成单调改善。B8/B7/B9 的 RF/吞吐/RLF 条件未完全配对，但三档结果一致，
  足以否证“继续加缓冲即可解决”。默认保持 **6 帧**，不把 depth 当作 durable fix；下一步进入 WP3B 设计。

### 11.18 队列容量判断与 CPU 对照（2027-01-01）

- 30 kHz 下 slot=500 us，2000 slot/s；TDD UL ratio=0.30 时约 600 个 UL slot/s。若每个 UL slot 都有一条
  51 PRB（612）PUSCH，则到达约 600 PUSCH/s。当前 2 个 dependency arm，单次 612 `predict` 在压力下约
  6–8.5 ms，对应服务能力约 235–333 PUSCH/s；**到达 > 服务**，排队会增长。depth 6/12/16 只是把
  in-flight 缓冲从 120/240/320 个 context 加深，不能增加服务能力，最终仍会 FAPI busy / stale。
- 因此“模型单次 > 500 us”本身不等于错误：500 us 是 slot 周期，流水线允许跨 slot；关键变量是
  **每个 arm 的服务率和 PUSCH 到达率的比较**，以及多个 PUSCH/slot 或 burst。按当前 B8/B7/B9 的吞吐推算，
  实际完成率约 76–102 PUSCH/s，远低于 600/s 的满 UL 理论到达，说明目标流量里还有调度/丢包/重连 churn；
  需要同时测 arm 占用率与每段等待，不能只凭完成率判断容量。
- **CPU 模式对照**：同一单手机、衰减、612-heavy 满缓冲，固定 depth=6，运行
  `--expert_phy.phy_pipeline cpu`、不传 AI model、显式 `--pusch_receiver_backend classic`（或保留 auto），
  采集 FAPI/CB/HARQ、`ul_pipeline` stale、CE p99、吞吐/CRC-KO。判定：
  - CPU 模式也严重 stale/FAPI busy：瓶颈在 UL processor/FSM/线程调度，WP3B/WP4 继续；
  - CPU 模式明显改善、AI 模式仍失败：优先查模型服务能力/arm 并发（模型延迟、批量、arm 占用），
    单纯解耦 FSM 不会解决；
  - CPU 模式吞吐/时延更差：要区分 CPU 链路自身慢与 AI 容量问题，不能直接得出 AI 更优的结论。
  同一轮最好在相同 RF/衰减下紧邻跑一条 AI depth=6 对照，避免 B7/B8 的 RF 差异。

### 11.19 CPU mode 对照（2027-01-01，depth=6）

- 命令：`--expert_phy.phy_pipeline cpu --expert_phy.pusch_receiver_backend classic`，depth=6，不加载 AI
  model，shared engine 无关；启动无 `[pusch_receiver] AI depth-3`，`[phy_pipeline]` 为 cpu。
- `/tmp/gnb_b10_cpu_depth6_stress_20270101.log`：FAPI busy 0、reserve 0、CB pool 0、UL discard 0；
  RF real-time 3（underflow）；RLF 1。iperf 235 MB / 198.1 s = 9.96 Mbit/s。运行约 4m28s。
- 关闭汇总：`[ul_pipeline]` samples=74,383，p50=641us、p99=836us，**stale=0**；
  CE p99=34.5us；EQ p99=67.9us；CRC-OK 74,383；`load1` 3.19。
- 关键对照：同一 depth=6、同一 upper PHY/2 个 PUSCH worker，CPU 模式无任何 FAPI/CB/HARQ，处理
  74,383 hops；AI 模式 depth=6/12/16 均为 88.6–90.8% stale、FAPI/CB/HARQ，AI 模式吞吐约
  1.1–3.2 Mbit/s。说明 **瓶颈不是 UL FSM/processor depth、不是无线接收、不是一般的主机调度，
  而是 depth3 模型的服务吞吐**。
- 结论：WP3B（slot/PDU completion 解耦）对目标压力不能解决服务率问题，**决定不做（关闭）**；优先做
  模型容量/质量与负载控制。CPU 模式 p99 836us 超过 500us slot 但 stale=0，说明 6 帧流水线 slack 足以容纳
  这种延迟；问题在于 AI 单次 6–8.5ms 导致的持续吞吐不足，而不是单次超过 500us 本身。

### 11.20 下一步：模型/arm 容量实验

1. 先测 AI 目标压力下 2 个 dependency arm 的实际占用率/排队，确认是否已达到服务上限。
2. 用显式 `--expert_execution.threads.upper_phy.max_pusch_and_srs_concurrency 4` 做 4 arm 对照
   （depth=6、shared engine OFF、同一手机/衰减/iperf）；启动应显示 4 arm、`base_w612` 4 次。
   - 4 arm 改善：评估 3/4/5 arm 的吞吐、内存、ANE 占用与稳定性，并同步 WP2 的 arm/engine 计数；
   - 4 arm 不改善：说明 ANE/模型服务成为上限，需转向模型延迟/批处理或调度限流。
3. 若纯 AI 路线必须保持，考虑在过载时限制 PUSCH 到达/调度（避免每个 UL slot 都给定全带），或
   评估受控的降级路径；不应再用扩大 depth 掩盖容量不足。

### 11.21 4 arm AI 容量实验（2027-01-01，depth=6；shared OFF）

- 启动确认：`PUSCH/SRS concurrency = 4`，`4 dependency arm(s) built`，UCI 共享 4 arm，`base_w612` 4 次。
- `/tmp/gnb_b11_ai_4arm_stress_20270101.log`：FAPI busy 9、reserve buffer 1,577、CB pool 807、
  UL discard 875；RF 12（underflow）；RLF 1；3 个 RNTI；运行约 5m33s。
- iperf 126 MB / 270.2 s = 3.90 Mbit/s（B8 2 arm 为 3.15 Mbit/s，未形成容量提升）。
- 关闭汇总：`[ul_pipeline]` samples=2,527、stale=48,182（**95.0%**）；CE p99=92,921us；
  EQ p99=21,512us；`[ul_depth3]` 612 的 forward/predict p50 从 2 arm 的约 8.2–8.4 ms 上升到约
  **16.1 ms**（4 arm 下每次推理约 2 倍耗时）。
- 结论：4 个 arm 没有提高总服务率；4/16ms ≈ 2/8ms，单 ANE 已经饱和。增加 arm 只会让单次推理
  延迟翻倍、reserve/CB/HARQ discard 和 stale 更差。**默认保持 2 arm，不再扩大 arm 数。**
  瓶颈是单 ANE 上 depth3 模型的服务吞吐，不是 UL FSM/depth，也不是 arm 数不足；下一步只能从模型
  延迟/批处理、调度到达率/负载控制或产品级降级策略解决。

### 11.22 小模型 v5_c24b12_e120swa 对照（2027-01-01，2 arm，depth=6）

> **对照用途**：本节的 v5_c24b12 只是容量对照，不是默认或最终模型；小模型有容量/质量损失，当前默认仍为 `v7v7a_c64b18_e120swa`。它证明容量瓶颈在模型服务侧，但不改变最终模型选择。

- 启动：2 dependency arm、shared OFF、`base_w612` 2 次、UCI 共享 2 arm；bundle 为
  `/Users/jiachengwang/ai_depth3/recurrent/v5_c24b12_e120swa/bundle/v5_c24b12_e120swa.mlmodelc`。
- `/tmp/gnb_b12_small_v5_depth6_stress_20270101.log`：0 FAPI busy、0 reserve、0 CB pool、0 UL discard；
  RF real-time 19（14 underflow、5 late）；RLF 5；5 个 RNTI。iperf 121 MB / 63.7 s = 15.9 Mbit/s；
  运行约 8m54s，但 iperf 只持续 63.7 s（需补 5 分钟稳定腿）。
- 关闭汇总：`[ul_pipeline]` samples=107,653、**stale=0**、p99=3,788us；CE p99=723us；EQ p99=2,655us。
  612 平均 predict 约 1.45–1.59ms（2 arm 下服务能力约 1,300+ PUSCH/s），远高于 30 kHz/UL 0.3 的
  ~600 PUSCH/s 全带到达上限。
- 与 c64b18（v7v7a）目标压力相比：c64 2 arm 612 约 8.2–8.6ms、stale 88.6%；4 arm 时单次约 16.1ms；
  c24b12 单次约 1.45ms、stale 0、0 FAPI/CB/HARQ。**作为对照，小模型的容量瓶颈消失，depth/FSM/额外 arm 都不解决 c64 的服务缺口。**
- 质量背景：leaderboard 的 v5-c24b12 e120 为 11,972,928（+3.52%），v7v7a-c64b18 e120 为
  12,040,592（+4.11%），差约 67.7k bit（约 0.56%）；参数量 94,569 vs 985,625（约 1/10）。两者还同时
  换了语料（v5 vs v7v7a），不能把差异单独归因于容量。当前 iperf 腿也没有 QPSK/51PRB 片段，且时间短，
  不能把 15.9 Mbit/s 直接当成与 c64 同条件质量结论。
- 下一步：停止 depth/FSM/arm 方向，做**同条件质量 A/B**（相同 UE、衰减、iperf、至少 5 分钟；覆盖低 SINR
  QPSK/51 与 612-heavy），比较最终 CRC-KO/link、吞吐、MCS、RLF；若小模型质量可接受，评估 v7v7a-c24b12
  或中间容量模型（如 c32b36 约 2.98ms 级）的时延/质量折中。不要因单次无 FAPI 就把默认模型从小模型替代
  c64，仍需最终 CRC-KO/稳定性验收。

### 11.23 小模型 v5_c24b12_e120swa 5 分钟稳定腿（2027-01-01，2 arm，depth=6）

> **对照用途**：该 5 分钟腿只验证“容量对照模型可稳定运行”，不改变当前 c64 默认模型，也不代表小模型的质量验收通过。

- `/tmp/gnb_b13_small_v5_depth6_5min_20270101.log`：FAPI busy 0、reserve 0、CB pool 0、UL discard 0；
  RF 13（8 underflow、5 late）；RLF 1；1 个 RNTI；运行约 6m06s。
- iperf 5 分钟（4 流）：sender 13.5 Mbit/s、receiver 13.3 Mbit/s，sender Retr=3,253；接收约 476 MB。
- 关闭汇总：`[ul_pipeline]` samples=146,239、**stale=1**（约 0.0007%，max_stale=9.17ms）、p99=3,744us；
  CE p99=662us；EQ p99=2,527us；CRC-OK 146,240；`load1` 3.38。
  612 predict 平均约 1.45–1.63ms；2 arm 下服务率足以覆盖 30 kHz/UL 0.3 的满带 600 PUSCH/s。
- 结论：小模型对照在 5 分钟稳定腿上保持 0 FAPI/CB/HARQ、near-zero stale、13.3 Mbit/s，说明容量
  瓶颈在模型服务侧；但它是容量对照，存在容量/质量损失，不是默认替换。c64 的 depth/arm/FSM 路线不再
  是有效修复；小模型质量仍需看最终 CRC-KO 与同条件 c64/classic 对照，本次 TCP Retr=3,253（约 1% 量级）
  应纳入最终链路稳定性判断，不能只看吞吐和 FAPI。

### 11.24 小模型能否蒸馏大模型的 LLR 质量（2027-01-01 分析）

**结论：技术上可行，但不建议用“对教师 LLR 做 MSE 回归”替代真值 BCE；应作为辅助的软标签蒸馏，并且先排除语料差异。**

- 输入/输出契约相同：c64b18（985,625 参数）和 c24b12（94,569 参数）都输出同一 contract 的
  4 个 Qm 的 LLR 头；教师可离线对同一输入平面推理，运行时无额外开销。
- 现有训练目标 `ai_train/depth3_loss.py` 明确采用真值编码比特的 BCE，并注明 reference-LLR regression
  只适合 warmup/消融，因为“教师 LLR 的回归会把教师上限蒸馏给学生”。文献回顾也把 MSE-on-LLR 归为
  少数派（LLRNet 式），主流是逐比特 BCE。
- 当前质量差约 67.7k bit（11,972,928 vs 12,040,592，约 0.56%），但两个模型同时换了语料
  （v5 vs v7v7a）。第一步应先做**同语料对照**：训练 v7v7a-c24b12（或 v5-c64b18），否则无法判断差距
  来自容量还是语料。若同语料 c24b12 已接近 c64b18，蒸馏收益上限很小。
- 若同语料对照后仍有容量差，建议分阶段：
  1. 保留真值 BCE 为主损失；教师 c64b18 的 LLR 作为辅助软目标。
  2. 软目标用 **概率空间 BCE/KL**，不要直接 MSE 原始 LLR：教师/学生 LLR 尺度、温度、量化点不同；
     可对教师 LLR 做温度缩放和校准后在 sigmoid/概率空间匹配。
  3. 只对教师决策正确的 bit 蒸馏，或按教师置信度/真值一致性加权；教师错误处继续用真值 BCE，
     避免把教师上限和错误一起学进去。
  4. 覆盖全部 Qm/桶，重点加低 SNR、QPSK、桶 180/612；教师推理缓存或分小批在线生成。
  5. 评估必须用最终交付 bit/CRC-KO/LDPC，而不是 LLR MSE；同时记录低 SINR 与目标负载。
- 预期：容量只有教师约 1/10，蒸馏可能收回一部分 0.56% 差距，但不能保证达到教师，也不会超过教师；
  若差距主要是语料，换 v7v7a 比蒸馏更直接。
- 备选：c32b36（v5 约 2.98ms、12,020,120）等中间容量，质量高于 c24b12，但时延接近 2 arm 满带
  容量边缘；需与 c24b12 的时延余量一起权衡。

### 11.25 蒸馏增益的上限、pilot 与更大教师（2027-01-01）

- 同语料可确认容量差：v5-c32b36 e40 = 12,020,120，v5-c24b12 e120 = 11,972,928，差 47,192 bit
  （约 0.39pp），这是 c24→c32 教师在同一语料上的可用增益上限。v7v7a-c64b18 e120 = 12,040,592，
  比 v5-c24b12 高 67,664 bit（约 0.56pp），但这里混入了语料差异；c64-v7v7a 比 c32b36-v5 高
  20,472 bit（约 0.17pp）。
- 当前最大教师 c64b18 相对 c32b36 的净优势只有约 0.17pp；c64b18-v8 vs c64b12-v8 仅 7,920 bit
  （0.07pp），质量前沿已经趋平。**先不要直接训练更大的教师**：先做同语料 c32b36→c24b12 的蒸馏 pilot，
  否则无法区分“蒸馏有效”与“换更大教师带来的语料/训练收益”。
- **Pilot（最小实验）**：
  1. 教师：v5-c32b36 e40（496k 参数级）；学生：v5-c24b12 e120（94,569 参数）；同语料、同输入契约。
  2. 保留真值编码比特 BCE；教师 LLR 只作辅助软目标（概率空间 BCE/KL，温度缩放，教师错误位过滤/降权）。
  3. 扫描 λ/温度，至少 2 个种子；比较同语料 held-out 最终交付 bit/CRC-KO，而不是只看 LLR MSE。
  4. 以 47,192 bit 为理论上限；基准种子噪声约 0.04pp（约 4.8k bit），需要至少超过约 2×种子噪声且
     最终 CRC/link 不退化，才算“确定的增益”。
- 判读：
  - 若 pilot 能收回接近上限（例如增益远大于噪声，且 CRC-KO 变好），再考虑 c64b18 教师；若 c64 教师
    确实更高，再评估更大教师（c64b36/集成）是否值得；
  - 若 pilot 增益接近零或只在 LLR MSE 上好看、最终 CRC 不变，则小模型容量是硬上限，训练更大教师
    没有意义，应改用中间容量模型或调度/负载策略。
- 更大教师可以作为“教师”，不受 1.45ms 推理预算限制；但学生仍是 94k 参数，教师容量继续增加未必能
  被学生吸收。还要先确认教师本身的质量前沿：目前 c64b18 仅比 c32b36-v5 高约 0.17pp，远小于
  c24→c32 的 0.39pp，ROI 需要 pilot 支撑。

### 11.26 容量受限学生：蒸馏与直接训练的区别（2027-01-01 分析）

- 两者都只能落在同一个 94k 参数的学生假设空间内；蒸馏不增加容量，只改变训练目标/优化路径。
- 直接训练的 BCE 目标是最小化真值编码比特的交叉熵，理论目标是真实条件后验；教师蒸馏的软目标
  目标是教师模型的条件后验。若教师因更大容量/更多语料更接近真实后验，蒸馏可把这种函数先验传给学生；
  若教师有偏差，学生也可能学教师偏差。
- 本项目的标签是真实（加扰）编码比特，不是噪声标注，所以蒸馏的主要收益不是“清洗标签”，而是：
  1. 教师 LLR 提供逐 bit 的置信度，而不只是硬符号，可改善学生 LLR 校准和 LDPC 的软信息；
  2. 软目标通常更平滑，可能改善有限数据下的泛化和优化；
  3. 教师若在更广/不同的语料 v7v7a 上训练，蒸馏可以间接传递那些数据上的知识（学生未见过的样本）。
- 容量受限的直接影响：学生无法完整表达教师的 LLR 函数；KD 只能让学生在其容量内逼近教师，不能突破
  容量上限。当前同语料 c32b36 教师 v5 为 12,020,120，学生 c24 为 11,972,928，最大可回收约
  47,192 bit（0.39pp）；若教师水平更低或更高，学生实际能吸收多少仍需实验。
- 同语料下“直接训练 vs 蒸馏”应作为唯一变量：
  - A：学生直接 BCE；
  - B：学生 BCE + 教师软目标（真值 BCE 保留）；
  - C：教师；
  - 另加 D：同一学生在教师语料上直接训练，分开“更多语料”和“蒸馏”贡献。
  至少 2 个种子；以最终交付 bit/CRC-KO 判定，至少超过约 2×种子噪声（约 0.08pp）才算确定收益。
- 预期：如果 94k 容量已接近饱和，直接训练本身已能拟合大部分；蒸馏可能带来小幅但真实的 LLR 校准/
  泛化收益（方向可能 0.05–0.2pp），也可能因教师偏差/容量错配而无益。只有 pilot 实测才能确认，
  不应把“更大教师”或“更多训练”当作未经证实的替代方案。

### 11.27 WP3B 不做后 WP4/WP5 的关闭决定（2027-01-01）

**模型边界**：本节的结论不以“采用小模型”为前提。`v5_c24b12_e120swa` 只是容量对照，存在容量/质量损失；
当前默认/工作模型仍是 `v7v7a_c64b18_e120swa`。小模型对照只证明“容量杠杆在模型服务侧”，不表示它可替代
当前模型，也不作为关闭 WP4/WP5 的理由。

- **WP3B 不做**：c64 的 88.6–90.8% stale 由 612 模型在 2 个 arm 上约 6–8.5ms 的服务时间导致；CPU classic
  depth=6 对照为 0 FAPI/CB、stale=0，4 arm 反而单次延迟约 2 倍、总吞吐不增。说明根因是单 ANE 的 AI
  服务吞吐，不是 `uplink_processor_fsm` 串行/context，不需要 FSM 解耦。
- **WP4（线程优先级/主机调度）本阶段不做**：原“127ms CE 等待有多少是 OS 抢占”的问题已经由 CPU depth=6
  对照、c64 目标压力、4 arm 对照回答为“主要是 AI 服务排队”。线程优先级不能增加单 ANE 的吞吐，也不能
  把 c64 的 612 推理从 6–8ms 降到目标负载所需的服务率；继续 1–2 天做线程探针/QoS 归因不会解除 c64 的
  FAPI/STALE 瓶颈。若未来模型容量问题解决后仍存在无法由模型服务率解释的 jitter，可再按需做短对照，
  但不是本阶段的 blocker。
- **WP5（plane/deliver/ML 包装微优化）本阶段不做**：预期收益 <0.2ms，而 c64 612 推理约 6–8ms，且 4 arm
  已经证明单 ANE 服务上限不随 arm 增加。微优化无法补足约 3 倍的服务缺口；在默认 c64 不变、容量/质量
  问题未解决前，投入 WP5 不会改变 FAPI/CB/HARQ/stale 结论。若未来选定需要进一步压缩时延的模型（例如
  中间容量或蒸馏后的学生）再重评。
- **当前真正阻塞验收的工作**：c64 的模型容量/质量路线（LLR 蒸馏、同语料/同条件 CRC-KO 验收）、负载/
  调度策略评估、UCI fallback 真实压力，以及默认模型/默认配置的最终决定。Ubuntu CPU-only 全量构建/测试
  已通过；这些优先级高于 WP4/WP5。

**结论**：WP3B 不做；WP4、WP5 本阶段关闭。这个决定不是因为换用小模型，而是因为 CPU/4-arm 证据已把
主因定位在 AI 服务吞吐，而 WP4/WP5 无法解决该瓶颈。未来只有出现新的、无法由模型解释的调度/尾延迟
证据时，才重新开启 WP4/WP5。

### 11.28 Ubuntu CPU-only 全量验证（2027-01-01）

- 主机：`jwang@192.168.31.211`，`~/work/ocudu`；16 核，测试前有 25Gi 可用内存。
- 代码：分支 `apple-silicon` 的 WP1/WP2/WP3A 提交 `4fcdfb7840`，随后默认 shared engine ON 和最终交付
  更新的提交 `595dba177a`；Ubuntu 均通过 git fast-forward 同步，工作树 clean。未改
  `configs/pinned_mcs27.yml`，不传模型/训练资产。
- 配置：`ENABLE_DEPTH3_AI=OFF`、`ENABLE_METAL_CHEST=OFF`，Release；这是 Ubuntu 的 CPU-only 配置，
  不注册 Metal/NPU 专有测试。
- 全量构建：`cmake --build build -j16` 通过，退出码 0；`gnb`、`odu`、`odu_low` 以及所有测试目标
  均构建成功。
- 全量 CTest：`ctest --test-dir build --output-on-failure -j16`，13,741/13,741 注册测试通过，
  0 failed，3 个既有测试 skipped，总耗时 123.60s（默认 ON 变更后的复跑）。
  - 代表性目标：`pusch_processor_unittest`（含新增 `UciFactorySharesReceiverDependencies` 与
    `SharedEngineDefaultsOnAndCanBeDisabled`）与 `du_low_phy_pipeline_test`（含 WP3A 新配置测试）均通过。
  - skipped：`prach_format/...long_preamble_symbol_zero_is_written_to_first_symbol/1` 与两个
    `ul_stall_watchdog_test` 条目；均不是新增测试，也不是失败。
  - CPU-only 测试数比 macOS 少 6 个（macOS 配置启用 Metal/NPU 目标）；不是测试失败或遗漏 CPU 覆盖。
- 日志：远端 `/tmp/ocudu_build_shared_default.log`、`/tmp/ocudu_ctest_shared_default.log`；默认 ON
  变更前的记录保留在 `/tmp/ocudu_build_cpu.log`、`/tmp/ocudu_ctest_cpu.log`。
- 结论：在当前 CPU-only 配置下，WP1/WP2/WP3A 及配置字段没有引入构建或 CPU 功能回归；Ubuntu 侧
  无 NPU/GPU/Metal 测试可执行，但 CPU 模式全量测试覆盖已通过。
