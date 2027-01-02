# fused GPU PHY（IQ → LLR）时延分析与优化计划（2027-01-02，upstream merge 后）

> 本文只做代码级分析与时延计划，不修改实现。
> 基线：`apple-silicon` 提交 `00d57127f4`；`--expert_phy.phy_pipeline gpu`；
> 20 MHz n78、30 kHz、1T1R、`ul_ratio=0.30`、`max_pusch_and_srs_concurrency=2`；
> 4 流 iperf 4.42 Mbit/s，gNB 侧 CRC-OK 39,640 跳。

## 0. 先纠正一个口径

`[mmse_time_sum] gpu_path=28.5 µs` **不是整条 fused lane 的 GPU 计算时间**。
代码里 CE 的 `gpu_path` 只覆盖 estimator 自己的阶段；fused lane 的
`[ul_gpu_lane] busy split` 把整跳命令缓冲记在 `merged_hop` 上：

- `ch_wt`：约 26.6 µs/lane，是相关矩阵那条独立命令缓冲；
- `merged_hop`：约 469 µs/lane，是 adopted 的整跳命令缓冲，包含 CE、均衡器、解映射；
- 二者合计 `busy` 约 496 µs/lane；
- `residency` 约 517 µs/lane（第一段 GPU start 到最后一段 GPU end）。

所以“GPU 只有 37 µs，所以不是 GPU 问题”这个结论是错的：**一跳的 GPU 设备窗口约 470–500 µs**，
只是它不是一个可以被 `gpu_path` 这个只覆盖 CE 的计数器单独读出来的数。

## 1. 当前时延账本（iperf 轮，约 4.42 Mbit/s）

| 量 | 当前读数 | 含义 |
|---|---:|---|
| `[ul_gpu_pipeline]` p50 / p99 | 1,266.5 / 1,550.5 µs | 从 IQ 到达（含等待）到 LLR 交给解码器 |
| `[ul_rx_wait]` p50 / p99 | 470 / 607 µs | 等本槽样点/收包；**已包含在 `ul_gpu_pipeline` 里** |
| 采样后到 LLR 的差值（p50） | 约 796 µs | `ul_gpu_pipeline − ul_rx_wait`，才是 fused lane/前端/队列处理 |
| `[ul_pipeline]` p50 / p99 | 1,315 / 1,650 µs | 再加 LDPC、CRC、FAPI 之后 |
| `ul_gpu_lane` busy mean / p99 | 495.7 / 690.1 µs | 多条命令缓冲 GPU 执行窗口之和 |
| `merged_hop` busy mean | 469.0 µs | 整跳 GPU 命令缓冲窗口 |
| `ch_wt` busy mean | 26.6 µs | 相关矩阵独立命令缓冲 |
| `cbs/lane` | 2.00（max 2） | 一跳两条 GPU 命令缓冲 |
| `max_in_flight` | 1 | 当前负载下同时未完成的 burst 最多 1 个 |
| host `entry → lane commit` p50 | 71.8 µs | host 编码/提交 |
| `defer_wait` mean / p99 | 692 / 902 µs | CE 延迟阶段结束到本批完成；**包含 GPU 等，不是额外成本** |
| `[ul_ldpc_decode]` mean / p99 | 50 / 190 µs | 默认 CPU LDPC；不在 fused lane |

**这些量不能相加。** `defer_wait` 与 `ul_gpu_lane` 是同一窗口的宿主/设备视图；
`ul_rx_wait` 又在 `ul_gpu_pipeline` 之内。可用的不重叠分解是：

```text
ul_gpu_pipeline
  ├── ul_rx_wait                  ~470 µs（整槽收包等待）
  └── 样本到 LLR                 ~796 µs
        ├── fused lane GPU busy    ~496 µs（merged_hop 469 + ch_wt 27）
        └── host/队列/前端/编码    ~300 µs（含 host 提交 72 µs 等）
ul_pipeline = ul_gpu_pipeline + LDPC/CRC/FAPI（p50 约 49 µs，p99 约 100 µs）
```

## 2. 代码路径核对

### 2.1 测量起点包含收包等待

- `include/ocudu/support/executors/ul_pipeline_probe.h:93` 明确 `record_start()` 在
  `receiver.receive()` 之前调用；`:135` 说明 `ul_time_frequency = ul_rx_wait + 前端工作`。
- `:172` 说明 `ul_gpu_pipeline` 是 IQ 到 LLR 的总窗口。因此 **fused lane 的 p50 1.27 ms
  里有约 470 µs 是整槽收包等待，不是 GPU/CE/EQ 的处理时间**。
- 当前 lower PHY 只有整槽收包：`lib/phy/lower/lower_phy_baseband_processor.cpp:473-477`
  用 `slot_sized_buffer`；`OCUDU_UL_RX_SYMBOLS` 在当前树只剩注释/历史文档，**没有可运行的
  符号级收包开关**。upstream merge 前那条 `phy_latency` 线的 P1-7 不能直接拿来用。

### 2.2 前端 DFT 是 CPU 写的，`device_grid=yes` 只是“谁读”

- `apps/units/flexible_o_du/o_du_low/du_low_phy_pipeline.h:145-158`：`gpu` 模式的默认
  `dft` 是 `"cpu"`，网格由 host 写；只有显式 `--pusch_dft_type metal` 才用 Metal DFT。
- 同文件 `:237`：`device_grid=(mode==gpu)` 决定的是**谁读网格**，不是谁写。
- 当前启动日志里的
  `OFDM demodulator: the device grid write was requested but the DFT engine does not provide it`
  就是这条路径的合法告警，不是本次 fused GPU 的异常。
- 代码注释记录了 host DFT 比 Metal DFT 快约 118 µs/hop（原因是 Metal DFT 与 lane 抢队列），
  所以“把 DFT 放上 GPU”本身不是默认优化方向；只能在当前树重新做 A/B。

### 2.3 fused 链的控制流

```text
PUSCH task
  → CE estimator（Metal，extraction/weights）
  → demodulator 的 fused_chain（QPSK/16QAM/64QAM、单层）
      → submit_fused 写入 shared_burst
      → 按 deferred_group（最大 14 个 OFDM 符号）一次提交
      → demapper->wait()/equalizer->wait()
          → shared_burst::wait_committed()
              → waitUntilCompleted（host 阻塞）
  → LDPC decoder（默认 CPU）
```

具体位置：

- `lib/phy/upper/channel_processors/pusch/pusch_demodulator_impl.cpp:439-451`：group size，
  默认 14 个符号（整槽），可用 `OCUDU_PUSCH_DEFERRED_GROUP` 缩小；
- `:594` 附近：fused 等化/解映射写入 shared burst；`:652-664`：非 fused 路线 vs fused 路线，
  fused 路线在组末调用 `demapper->wait()`/`equalizer->wait()`；
- `lib/phy/metal/ocudu_metal_burst.mm:1302-1390`：`commit()`；
  `:1393-1415`：`wait_committed()` 对 outstanding 的每个 command buffer 做
  `[cb waitUntilCompleted]`；
- `lib/phy/upper/channel_processors/metal/channel_equalizer_metal.cpp:567-583` 和
  `lib/phy/upper/channel_modulation/metal/demodulation_mapper_metal.cpp:160-166`：
  两条 wait 都只是关闭/等待 shared burst；fused 路线下由它们共同完成组同步；
- `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:5353-5392`：
  `complete_fd_td_estimation_stage()` 走 `complete_fused_burst()`；
  `:5484` 附近：`defer_wait` 是在这之后把“CE 阶段结束”到“批完成”的时间补记进去的。
  因此 `defer_wait` 不是第二个等待，而是 `merged_hop` 的宿主侧镜像。

### 2.4 为什么是两条命令缓冲

代码默认 CE 的 `ce_lane_order` 是 `merged`：

- `port_channel_estimator_metal_mmse_impl.cpp:1576-1644` 定义 `merged/event/burst/host_wait`；
  当前默认是 `merged`，设计目标是 extraction+weights+EQ+demap 一条提交；
- 但 `[ul_gpu_lane] cbs/lane=2.00` 不是这个目标没实现，而是**相关矩阵构建仍然在一条独立命令缓冲里**：
  `ocudu_metal_mmse_engine.mm:3415-3499` 的 `flush_correlations_fenced()` 自己开 cb、
  `backend_stage_signal()`、提交并登记；
- 它必须在 weights 前完成，且不能简单塞进同一 cb：
  `ocudu_metal_mmse_engine.mm:4500-4530` 明确记录“作为 prefix 放进同一条 cb 在约 28% 的运行中
  出现 A 矩阵/噪声方差错误”，因此当前使用单独的 fenced cb 是正确的；
- 相关矩阵的 `corr_stage` 包含几何、DMRS、Doppler/delay 以及 **每跳变化的 sigma2**
  （`ocudu_metal_mmse_engine.h:261-324`），不能把整个结果当成一个永久不变的静态缓存。

**结论：`cbs/lane=2` 是当前正确性结构，不应为了少一条提交直接去掉 fence。** 相关矩阵能不能
做“几何部分预计算 + 每跳只更新对角/sigma2”是另一个更高风险的优化。

### 2.5 fused kernel 的实际形状

- `lib/phy/upper/channel_processors/metal/ocudu_lane_fused.metal`：QPSK/16QAM/64QAM、
  单层的 `lane_grid_to_llr`；每个 RE 一个线程，6 个 64QAM LLR 都在寄存器内算，输出 LLR 和
  `nv`；`nv` 是默认 post-equalization SINR 需要的；
- `ocudu_equalizer_metal_engine.mm:1123`：
  `dispatchThreads(MTLSize(nof_re, n_run, 1), threadsPerThreadgroup(256,1,1))`；
  一跳一个大 dispatch 覆盖整槽，不是逐符号 dispatch；
- 不支持 256QAM/多层；那些 hop 会退回两段式。当前 iperf 日志里约 6,024 次 demapper dispatch
  （`[metal_stats] burst commits=...` 的 `demapper=6024`），对应一部分 256QAM/多层回退；fused 主路径仍是 QPSK/16QAM/64QAM 单层。

**因此，代码级检查排除了“逐符号 dispatch 太多”“kernel 只覆盖部分”这类解释；**
但 kernel 算术到底占多少，不能从 `gpu_path=28.5 µs` 或 `merged_hop=469 µs` 直接推断。

## 3. 关键判断：这条窗口有多少是“可优化算力”

### 3.1 `merged_hop` 的设备窗口不能用 `gpu_path` 解释

`gpu_path` 只覆盖 CE estimator 的阶段；`merged_hop` 是 whole-hop cb。二者不是包含关系，
不能拿 28.5 µs 说整个 GPU 只花 28.5 µs；也不能拿 469 µs 说整个 469 µs 都是某个 kernel 的算术。
正确的代码级读法是：

- `busy` 是各命令缓冲 `GPUStartTime` 到 `GPUEndTime` 的和（`ocudu_metal_lane_probe.mm:740-800`）；
- `residency` 是第一条 GPU start 到最后一条 GPU end；
- `busy split` 把 whole-hop cb 的整个设备窗口记到 `merged_hop`；
- Metal 在本机不支持逐 dispatch 的设备时间戳（旧工作流已确认），所以窗口内部只能靠
  消去法/外部工具进一步拆。

### 3.2 upstream merge 前的消去法结论（必须重新核对，不能忘）

`doc_chinese/phy_latency/gpu_phy_latency_optimization_design_and_implementation.md`
的 p84（§6.141）曾做过最关键的消去法：

- 把这条 command buffer 里的 kernel 全换成空 kernel，`start→end` **仍为 462.9 µs**
  （对照 470.0 µs，只降 1.5%）；
- 消去后 `commit→start` 从 203.2 降到 44.1 µs，但 `start→end` 完全不变；
- 结论：**一跳设备窗口里约 450–520 µs 是结构/平台成本，不是 kernel 算法成本**；
  换结构会把这条 cb 搬家，但总量大致不变（融合/拆分/关 D1 三种结构各有一条 ~450 µs 的 cb）。

这条证据是在 upstream merge 之前测的；当前代码的 lower PHY、host DFT、CE/lane 路径已有变化，
**需要在当前树重做一次短消去法**。但如果复现，它直接决定：
**不要先投入重写 fused equalizer/demapper kernel 来“砍 469 µs”。**

### 3.3 当前可解释的瓶颈分层

| 层 | 当前量级 | 代码/证据 | 优化含义 |
|---|---:|---|---|
| 整槽收包等待 | ~470 µs | `lower_phy_baseband_processor.cpp:473`；`record_start()` 在 receive 前 | **单跳最大单项；但 fused lane 改不了** |
| fused lane GPU 设备窗口 | ~496 µs | `merged_hop 469 + ch_wt 27` | 旧消去法指向平台/结构，先验证 |
| host 编码/提交 + 队列 | ~300 µs（样本后总 796 与设备 496 的差） | host entry→commit 72；`waitUntilCompleted`；`max_in_flight=1` | 并发/异步可能改善吞吐；不一定降单跳 |
| LDPC/CRC/FAPI | ~49 µs p50 | 默认 CPU LDPC；`ul_pipeline - ul_gpu_pipeline` | LDPC Metal 是单独的链条延长 |
| 整槽调度约束 | 1.67 ms 到达间隔 | 30 kHz、UL ratio 0.3 | 当前 TDD 目标下单跳已够；FDD 2 ms 不够 |

## 4. 优化计划（按优先级）

### P0：先建立当前树的干净基线（必须做）

执行手册（真实 UE 必须人工运行）：`doc_chinese/phy_pipeline_gpu/wip/p0_p1_runbook_2027-01-02.md`。
本仓库的 analysis agent 不启动连接真实 UE 的 gNB。

目的：把“当前实现/平台”与“历史结论”分开。每条腿必须：

- 关闭 capture（不要 `OCUDU_UL_DUMP`）；
- 使用 `--log.all_level warning`，避免 177 MB info 日志；
- 关闭/保持未知的 paced commit（`OCUDU_UL_PACED_COMMIT` 不设），记录实际环境；
- 同 RF/同手机/同负载；先用完整 uplink iperf（目标压力或明确标注的低负载）；
- 开 `OCUDU_METAL_GPU_TIME=1`、`OCUDU_UL_SLOT_TRACE`（诊断用；交付不默认；
  fused 模式下 phase segments 本身不记录，用 GPU time/queue occupancy 与 slot trace）；
- 记录 `[ul_gpu_lane] cbs/lane`、`max_in_flight`、`defer_wait`、`residency`、`ul_rx_wait`、
  `ul_gpu_pipeline`、FAPI/CB/RF、CRC/质量。

验收：同一配置至少两条腿读数可重复；不要用 ping 作为性能基线。

### P1：确认 fused 窗口是否仍是平台成本（测量臂，不改默认）

在当前树做 1-in-N 消去法（`OCUDU_LANE_ABLATE=1`，`EVERY=8`，分阶段/全阶段），比较
`merged_hop` 与 `merged_hop_ablated` 的 `start→end`。

判断：

- 若仍约 450–470 µs：**关闭 kernel 算力优化路线**；后续只做结构/并发/收包/链条延长；
- 若明显下降：再按 CE/extraction、EQ+demap、相关矩阵分段定位；
- 任何消去腿必须按旧协议检查覆盖率（`ablated` 样本数/命中率），不能只看空表。

### P2：跨跳并发/等待结构（吞吐和尾延迟，不是单跳 p50）

当前有 2 个 PUSCH worker，但 iperf 轮 `max_in_flight=1`：一跳服务时间小于当前到达间隔时，
第二个 worker 没有机会重叠。应在相同负载下做**测量臂**：

- `max_pusch_and_srs_concurrency` 2 → 3/4/5（在上限内）；
- 观察 `max_in_flight`、`ul_gpu_pipeline`、`residency`、`defer_wait`、FAPI、`gaps`、RF、
  吞吐；
- 观察是否出现旧 P1-8 的并发代价：worker 持有等待导致任务停顿/抖动；
- 如果只提高吞吐、单跳 p50 不变，应明确这是**容量优化而非时延优化**；
- 同一负载/同一 RF 下 A/B 当前 `OCUDU_CE_LANE_ORDER` 默认 `merged` 与
  `OCUDU_CE_LANE_ORDER=event`：event 让 CE 自己的 cb 与 host 编码 EQ/demap 重叠，
  但会增加提交/栅栏；旧工作流的 A/B 被负载混淆，必须在当前树重测并同时看 `cbs/lane`。

进一步的结构选项（需要单独设计，不在本轮直接改）：

- 把 `waitUntilCompleted` 的阻塞等待改成完成回调/续体，让 PUSCH worker 在 GPU 运行时处理
  其他 hop；这只提升 CPU 利用率和吞吐，不会自动缩短单跳设备窗口；
- 保证多跳 in-flight 时输出/输入 scratch 的池化和顺序，不能破坏 `cbs/lane`、zero-copy 和
  contract。

### P3：整槽收包等待（单跳最大的现实杠杆，但跨出 fused lane）

`ul_rx_wait` 约 470 µs，占 `ul_gpu_pipeline` 约 37%。当前 lower PHY 是整槽收包，没有可运行的
符号级策略。历史 P1-7 的结论不是“符号级一定好”：

- 旧实现让前端每符号一条 CB，反而 +676 µs、每跳 TB 塌 15×；
- 后续 block batching（`OCUDU_DFT_BATCH_SYMBOLS`）和当前 upstream lower PHY 是另一套代码；
- 因此如果要动这一项，必须按新 lower PHY 重新设计“半槽/符号级收包 + 已到样点合批”，
  并同时验证收包相位、网格旋转、池、`gaps`、整跳提交数。

这是**独立项目**，优先级高于 fused kernel 微优化，但不能在没有用户裁决前插入当前交付。

### P4：相关矩阵第二条 CB（结构优化，低预期收益、高风险）

- 当前 `cbs/lane=2` 的一条是相关矩阵；单条约 27 µs/lane，且它的独立 CB/fence 是正确性所需；
- 不能直接回到 prefix：代码记录同 cb prefix 约 28% 失败（A 矩阵/A^-1/噪声方差错误）；
- 可行的长期方向是“几何/DMRS/Doppler 部分预计算 + 每跳只加 sigma2 对角”，但需要新 kernel、
  新缓存键和非常强的数值/顺序测试；预计直接收益小于其风险；
- 若做，验收至少包括 `cbs/lane` 降为 1.00、0 失败、CRC 不降、whole-hop 窗口不抬高；
  否则不要做。

### P5：LDPC 与 fused 覆盖（链条延长/回退优化）

- 当前 `ul_pipeline` 比 `ul_gpu_pipeline` 多约 49 µs p50 / 100 µs p99，主要是 CPU LDPC 与尾部；
  LDPC→Metal 属于单独链条，不能混进 fused lane 的时延结论；
- 256QAM/多层会从 fused 路由回退到两段式；当前 iperf 里约 6,024 次 demapper 提交说明
  存在回退。若目标 MCS 经常到 256QAM，扩展 fused 覆盖是质量/吞吐问题，不是 469 µs 窗口的
  主要解释；要做也应另立 A/B。

### P6：FDD / 满带 2,000 PUSCH/s 的容量结论

当前数字不支持“FDD 每个 slot 全带 PUSCH 也能靠 2 个 arm 解决”：

- 当前 `ul_rx_wait + fused` 的 p50 约 1.27 ms；两个 worker 完全不重叠时约 1.57k hop/s；
- GPU 设备窗口约 0.47–0.50 ms/跳；单 GPU 的理论上限约 2.0–2.13k hop/s；
- FDD 30 kHz、每 slot 一条全带 PUSCH 需要 2.0k/s，余量只有约 0–6%，而且当前还有
  host 等待/队列/corr CB，**没有可交付的余量**；
- 所以 FDD 满带若要成立，必须是结构性方案（降低平台单跳设备窗口/增加设备并行/改变
  收包与调度），而不是调一个并发参数。**在 P1/P2 没有证明之前，不应宣称支持 FDD 满带。**

## 5. 验收门（先写死再改代码）

任何 fused GPU 时延改动都必须同时满足：

1. 功能/契约：`mode=gpu`、contract 7/8、0 host crossings、CE device、zero-copy、0 gaps；
2. 质量：同条件 CRC-KO/link 结果、无 RLF/异常 discard、ping/RTT 不劣化；
3. 结构：`cbs/lane` 不得以额外 CB 换时延（当前 2.00；若降到 1.00 需单独证明正确性）；
4. 时延：`ul_gpu_pipeline`/`ul_pipeline` 的 p50/p99 必须按同一负载、同一 RF、同一 UE 对照；
5. 负载：性能结论只用 warning 日志、无 capture、同条件满缓冲；ping 只作功能/少量延迟参考；
6. 可回退：保留现有环境开关；新机制默认关闭，先过 A/B。

## 6. 建议的第一批动作（按顺序）

1. **P0/P1 已完成（见 §9）**：当前树 P1 复现“445 µs 设备窗口与 kernel 活无关”，
   因此关闭 kernel 算术优化路线；
2. **P2**：并发/异步等待/多跳 in-flight 测量臂；判断吞吐与 FDD 容量，不期待单跳 p50 下降；
3. **P3**：lower PHY 整槽收包等待（约 470 µs）单独评估；当前没有可运行符号级策略；
4. 任何优化只先作为测量臂，确认后再改默认；不要忘记 old workstream 的 p84 教训。

## 7. 相关证据/文档

- 当前代码：`lib/phy/metal/ocudu_metal_burst.mm`、`ocudu_metal_lane_probe.mm`、
  `pusch_demodulator_impl.cpp`、`channel_equalizer_metal.cpp`、`demodulation_mapper_metal.cpp`、
  `ocudu_metal_mmse_engine.mm`、`ocudu_equalizer_metal_engine.mm`、`ocudu_lane_fused.metal`；
- 当前 mode/DFT：`apps/units/flexible_o_du/o_du_low/du_low_phy_pipeline.h`；
- probe 口径：`include/ocudu/support/executors/ul_pipeline_probe.h`；
- upstream merge 前的 fused lane 时延工作：
  `doc_chinese/phy_latency/gpu_phy_latency_optimization_design_and_implementation.md`
  （尤其 §6.141 p84、§6.124–6.129、§6.30–6.31；需要按当前树复核）；
- 合并后真实 UE 记录：`doc_chinese/upstream_merge/real_ue_mode_test_results_2026-12-30.md`
  （ISS-06 仍标“待分析”）。


## 8. 2027-01-02 首轮 P0/P1 结果（无效，仅作 iperf 预实验）

首轮三腿的 iperf 结果：

| 腿 | iperf receiver | 平均 MCS | 平均 SINR | 主要调制 | RF warning |
|---|---:|---:|---:|---|---:|
| P0-A clean | 15.2 Mbit/s | 16.97 | 16.71 dB | 64QAM 834 / 256QAM 50 | 7 |
| P0-B GPU time | 7.48 Mbit/s | 9.70 | 9.73 dB | 16QAM 448 / 64QAM 295 / QPSK 35 | 1 |
| P1 ablate8 | 7.31 Mbit/s | 8.32 | 8.45 dB | 16QAM 809 / 64QAM 42 / QPSK 5 | 30 |

判定：**不能用于 P0/P1 结论**。

1. **退出 probe 报告没有落盘**：三条腿的 `.stderr` 都没有
   `[ul_pipeline]`/`[ul_gpu_pipeline]`/`[ul_gpu_lane]`/`[mmse_time_sum]`/`[metal_stats] queue occupancy`
   的 shutdown 报告，`.log` 也停在 `Stopping...`/`IO-EPOLL`。原因是启动命令使用
   `2>&1 | tee`，Ctrl-C 把 `tee` 一起终止，gNB 退出阶段写 stderr 时已经无人接收。
2. **链路条件不匹配**：P0-A 的 SINR≈16–17 dB、64/256QAM；P0-B 的 SINR≈10→7.8 dB、以
   16QAM 为主；P1 平均 8.45 dB、且 RF warning 30 次。首轮 P0-A 与 P0-B 的差值不能归因于
   `OCUDU_METAL_GPU_TIME`，P0-B 与 P1 也没有同条件。
3. **P1 的消去启动信息存在**：`[metal_ablate] ABLATION ON` 已出现，说明旋钮进入了二进制；
   但因为没有 shutdown 报告，无法确认 `Q9-F5` 覆盖、`merged_hop_ablated` 样本或逐 label
   的 `exec` p50，不能判断“450us 是否与 kernel 活无关”。
4. 首轮 iperf 结果只能说明：这三次运行跨过了至少 7 dB 的链路变化；P1 的 1/8 消去在
   低 MCS 下没有造成明显吞吐崩塌（7.31 vs P0-B 7.48 Mbit/s），但这不能替代 probe 读数。

### 修正后的执行要求

- stderr **直接重定向到文件**，不要 `2>&1 | tee`；只按一次 Ctrl-C，等 gNB 完整退出；
- 每条腿退出后先确认 `.stderr` 存在 shutdown 报告，再进入下一条；
- 为了区分“probe 扰动”与“RF 变化”，建议按 **P0-A1 → P0-B → P1 → P0-A2** 顺序飞；
  如果两条 P0-A 的 SINR/MCS 差异很大，说明环境在变，本轮全部重飞；
- P0-B 与 P1 必须在同一 RF/小区负载下，且 P1 必须出现 `merged_hop_ablated`。

## 9. 2027-01-02 重飞 P0/P1（有效，结论）

首轮作废后按修正手册重飞；这次 `.stderr` 有完整退出报告，P1 的消去覆盖和
`merged_hop_ablated` 都出现。结果如下。

### 9.1 三条腿的链路/iperf

| 腿 | iperf receiver | Retr | 平均 MCS / SINR | 主要调制 | RF warning |
|---|---:|---:|---|---|---:|
| P0-A clean | 10.1 Mbit/s | 2725 | 12.01 / 11.94 dB | 16QAM 216、64QAM 653 | 1 |
| P0-B GPU time | 12.6 Mbit/s | 3148 | 14.40 / 14.21 dB | 16QAM 59、64QAM 801、256QAM 10 | 2 |
| P1 ablate8 | 10.3 Mbit/s | 6064 | 16.13 / 15.88 dB | 16QAM 2、64QAM 635、256QAM 25 | 5 |

- P0-A 与 P0-B 链路不完全同条件（SINR 约差 2.3 dB），但两腿的时延读数一致；
  这轮没有出现“GPU time probe 让 p50 变慢”的证据。
- P1 的 SINR 更高，吞吐却低于 P0-B、重传明显更多（6064 vs 3148）；这符合
  1/8 的 LLR 被故意破坏、由 HARQ/TCP 补回的行为，是测量臂的预期。
- P0-A/P0-B/P1 均为 FAPI busy 0、reserve 0、CB pool 0、RLF 0、UL discard 0。

### 9.2 设备窗口与 P1 消去结论

P1：

```text
Q9-F5 ablation coverage:
  front_end  binds=0       ablated=0
  ce         binds=274752  ablated=34344  (12.5%)
  eq         binds=137376  ablated=17172  (12.5%)
  demap      binds=8217    ablated=1029   (12.5%)
```

```text
Q9-F3 per label:
  merged_hop          n=120204  wait p50=41.7us  exec p50=445.2us  p95=605.5us
  merged_hop_ablated  n= 17172  wait p50=42.0us  exec p50=445.1us  p95=605.3us
```

`merged_hop` 与 `merged_hop_ablated` 的 exec 中位数差 **0.1 µs（0.02%）**，
p95 差 0.2 µs；wait 中位数也相同（41.7 vs 42.0 µs）；`cbs/lane` 仍为 2.00。
`front_end` 覆盖为 0 是当前 host DFT 的预期结果；`ce`/`eq`/`demap` 的覆盖均达到
1/8，且 `merged_hop_ablated` 样本量 17,172 与总量 137,376 的比例正好约 1/8。

**结论：当前树复现了 merge 前 p84 的判决。** 一跳的 `merged_hop` 设备窗口约
445 µs 与 kernel 内做不做活无关；这约 450 µs 是结构/平台成本，不是 fused
equalizer/demapper 的算力。重写 `lane_grid_to_llr` 的算术、减少 64QAM 分支或
优化除法都不可能把这 450 µs 拿掉。

### 9.3 端到端读数

| 指标 | P0-A clean | P0-B GPU time | P1 ablate8 |
|---|---:|---:|---:|
| `[ul_pipeline]` p50 / p99 | 1,335 / 1,628 µs | 1,338 / 1,614 µs | 1,339 / 1,623 µs |
| `[ul_gpu_pipeline]` p50 / p99 | 1,271.5 / 1,542 µs | 1,274.8 / 1,526.9 µs | 1,279.9 / 1,538.8 µs |
| `[ul_rx_wait]` p50 / p99 | 470.9 / 607.9 µs | 471.0 / 608.1 µs | 470.3 / 607.7 µs |
| `ul_gpu_lane` busy mean | 504.8 µs | 499.6 µs | 496.8 µs |
| `merged_hop` exec p50 | — | 446.7 µs | 445.2 µs |
| `mmse_time_sum` defer_wait mean | 688.1 µs | 685.9 µs | 687.5 µs |
| stale | 0 | 0 | 0 |
| contract | MET 7/8 | MET 7/8 | MET 7/8 |
| host device crossings | 0.00 + 0.00 | 0.00 + 0.00 | 0.00 + 0.00 |

补充：`ul_rx_wait` 约 470 µs 仍是整槽收包/样本等待；它不是 fused lane 的设备工作，
但在 `ul_gpu_pipeline` 之内。P0-A/B/P1 的 p50 总跨度都在 1.33–1.34 ms，P1 没有因为
消去 1/8 kernel 而下降；这与“设备窗口内容无关”一致。

### 9.4 决策

1. **关闭 fused kernel 算术优化路线。** P1 已证明 445 µs 窗口对 kernel 内容不敏感；
   不再投入重写 `lane_grid_to_llr`、64QAM 分支、除法/量化或派发几何的微优化。
2. **第二阶段（P2）** 才是有意义的吞吐/尾延迟杠杆：当前是 2 个 PUSCH worker、
   `cbs/lane=2`、`max_in_flight` 取决于到达率；在 TDD0.3 的目标 600 PUSCH/s 下
   当前 p50 1.27ms 有余量，但 FDD 2,000/s 的 GPU 设备窗口上限约 2.0–2.1k/s，余量不足。
   先做并发（2→3/4/5）、异步等待/多跳 in-flight 的测量臂；单跳 p50 不保证下降，
   但可判断吞吐/FDD 容量。
3. **第三阶段（P3）** 是整槽收包等待（约 470 µs）。当前 lower PHY 没有可运行的符号级
   收包开关；这是独立的 lower PHY 项目，不能因为 P1 结论就顺手改。
4. `cbs/lane=2` 仍是正确性结构；相关矩阵的独立 CB 不能直接并回同 CB（已知约 28%
   失败率）。P4 的潜在收益（约 27 µs/lane）远小于其风险，P0/P1 不改变这个优先级。
5. FDD 每个 slot 全带 51PRB PUSCH 的 2,000/s 目标，当前 fused GPU 仍没有可交付余量；
   需要 P2/P3 或结构性方案，不能靠 P0/P1 的 kernel 改动解决。

**P0/P1 完成，P1 判定成立。下一步进入 P2（并发/异步测量）和 P3（lower PHY 收包评估）；
不再在 fused kernel 的 445 µs 窗口里找优化。**


## 10. P2：并发/等待结构（进行中，2027-01-02）

P0/P1 已关闭 fused kernel 算术路线，P2 只测并发/等待结构，不再改
`lane_grid_to_llr` 或 CE/equalizer 的 kernel 内容。执行手册：
`doc_chinese/phy_pipeline_gpu/wip/p2_runbook_2027-01-02.md`。

### 10.1 P2 的关键约束：当前 TDD 单 UE 测不出并发

当前 TDD0.3、单 UE、每 UL slot 一条 PUSCH：满速约 600 PUSCH/s；一跳服务约
1.27 ms（p50），因此一个 worker 就能跟上，P0/P1 的 `max_in_flight` 全是 1。
**把 `max_pusch_and_srs_concurrency` 从 2 调到 3/4/5，在当前 TDD0.3 下不会产生
跨跳重叠，不能证明/否定并发收益。**

因此 P2 分三类：

1. **P2-A lane order A/B（当前 TDD 即可）**：
   - `OCUDU_CE_LANE_ORDER=merged`（默认） vs `event`；
   - event 可能让 CE 的 GPU 工作与 host 编码 EQ/demap 重叠，但增加提交/栅栏；
   - 旧工作流的 A/B 被负载混淆，当前树必须重测；
   - 若 p50/p99 不降而 `cbs/lane` 增加，不采用；event 是测量臂，不能直接进交付。
2. **P2-B UL-heavy 密度**：
   - 用 `wip/p2_tdd_ulheavy_4d8s5u.yml` 覆盖 TDD 为 4D+8S+5U
     （`ul_ratio=0.50`，1000 UL slots/s；测量臂，不是交付形态）；
   - 对照 concurrency=2 与 4；只有在 `max_in_flight` 出现 >1、且 B2 已饱和时，
     多 worker 才可能显示收益；
   - 2 个 worker 的理论服务率约 1.57k/s，1000/s 可能仍由 2 个 worker 覆盖；
     不能据此替代 FDD 2,000/s 的结论。
3. **P2-C 当前 TDD 并发负对照（可选）**：
   - 当前 TDD 下 concurrency 2→4，若 `max_in_flight` 仍为 1，则确认当前目标负载
     不被 worker 数限制。

### 10.2 触发条件与后续

- P2-B 若 `max_in_flight` 一直为 1 或 never >2：并发维度没有真正被触发；
  需要 FDD 30 kHz 满带（2,000/s）或多 UE 才能继续；
- 若 B2/B4 有重叠但 `ul_pipeline`/吞吐不变：瓶颈在 GPU/队列/收包等待，不在
  worker 数，不要继续加并发；
- 若重叠提高吞吐而 p50/p99 不变：P2 是容量优化，不是单跳时延优化；
- 只有在 P2-B 证明等待/队列是饱和瓶颈时，才进入 async completion 或多跳
  in-flight 的实现设计；当前不修改源码。

### 10.3 P2 启动状态

- 2027-01-02：P2 执行手册和 UL-heavy 覆盖文件已准备；
- 真实 UE 飞行待手动执行；analysis agent 不启动 gNB；
- 目前没有 P2 数据，不能提前声称并发收益或 FDD 结论。

## 11. 2027-01-02 P2 首轮结果

### 11.1 先辨认实际跑的臂

首轮的 `gnb_p2b_ulheavy` 并不是 P2-B2 的 merged/concurrency=2 控制腿：

- 它启动时 `ul_ratio=0.50`、concurrency=2；
- 但 `[ul_gpu_lane] cbs/lane=3.00`，`channel_estimator=0`（CE 不在 shared burst），
  `gpu_wait=404us`，`merged_hop` 与 `ce_weights` 分离；
- 这与 P2-A1 的 event 腿一致；P2-A1 也有 `cbs/lane=3.00`、`channel_estimator=0`、
  `gpu_wait=399us`。

所以 `gnb_p2b_ulheavy` 实际是 **UL-heavy + OCUDU_CE_LANE_ORDER=event**，不是
concurrency=2 merged 的控制；不要把它的 17.4 Mbit/s 当作 P2-B2 基准。有效的
concurrency=2 merged 腿是 `gnb_p2b2_ulheavy_c2`（21.8 Mbit/s），它有
`cbs/lane=2.00`、`channel_estimator=477358`、`gpu_wait=0`。

### 11.2 结果表

| 腿 | 模式 | UL ratio | conc | lane order | cbs/lane | max_in_flight | iperf Rx | 平均 SINR | ul_pipeline p50/p99 | ul_gpu_pipeline p50 |
|---|---|---:|---:|---|---:|---:|---:|---:|---:|---:|
| P2-A0 | TDD | 0.30 | 2 | merged | 2.00 | 1 | 15.0 Mbit/s | 16.45 dB | 1,341 / 1,634 µs | 1,279.5 µs |
| P2-A1 | TDD | 0.30 | 2 | event | 3.00 | 1 | 15.2 Mbit/s | 17.02 dB | 1,519 / 1,726 µs | 1,457.7 µs |
| P2-B（实际 event） | UL-heavy | 0.50 | 2 | event | 3.00 | 1 | 17.4 Mbit/s | 14.89 dB | 1,550 / 1,770 µs | 1,484.1 µs |
| P2-B2 | UL-heavy | 0.50 | 2 | merged | 2.00 | 1 | 21.8 Mbit/s | 17.79 dB | 1,314 / 1,595 µs | 1,248.2 µs |
| P2-B4 | UL-heavy | 0.50 | 4 | merged | 2.00 | 1 | 28.8 Mbit/s | 18.39 dB | 1,316 / 1,595 µs | 1,248.9 µs |
| P2-B5 | UL-heavy | 0.50 | 5 | merged | 2.00 | 1 | 30.6 Mbit/s | 18.65 dB | 1,316 / 1,597 µs | 1,248.0 µs |

辅助读数：

- P1 式逐 label 的 `merged_hop` p50：P2-B2 427.6 µs、P2-B4 427.0 µs、
  P2-B5 427.2 µs；`ce_weights` p50 24.9/24.4/24.3 µs；差别在噪声内；
- P2-A1 event 的 `merged_hop` p50 没有消失，但 `gpu_wait=399 µs`、`cbs/lane=3.00`，
  端到端 p50 比 merged 高约 178 µs；
- P2-B2/B4/B5 的 `max_in_flight` 全部为 **1**，`cbs/lane=2.00`；
- 所有 P2 腿 FAPI busy=0、CB pool=0；P2-A1 有 RLF=1（event 测量臂，不进入交付），
  P2-B5 `period_dropped=1`；其余无 RLF/UL discard。

### 11.3 结果解释

1. **lane order event 明确更差，拒绝。**
   event 把 CE 拆成自己的 CB，`cbs/lane` 从 2 变 3，`gpu_wait` 约 400 µs，p50/p99
   明显上升。P2-A1 的 SINR 还比控制腿高约 0.6 dB，时延仍更差；因此不是 RF 把
   event 劣势掩盖了。**merged 保持默认。**

2. **UL-heavy 密度确实提高了吞吐，但不能直接归因于并发。**
   P2-B2 → B4 → B5 的吞吐 21.8 → 28.8 → 30.6 Mbit/s，但平均 SINR 同时
   17.79 → 18.39 → 18.65 dB，MCS/256QAM 占比也上升；三次是顺序跑的，不能排除
   RF 漂移。`ul_pipeline` p50/p99 与 `merged_hop` exec 完全不变；GPU 设备窗口没有
   因并发变小。

3. **`max_in_flight` 始终为 1，P2 原本要测的“多跳 GPU in-flight”没有触发。**
   并发 2→4→5 没有让 GPU 上同时有 >1 条 lane burst；吞吐增加（如果最终确认是并发
   造成）来自 host/worker 侧或多 PUSCH 调度，不是 GPU 命令缓冲重叠。因此不能用这组
   数据证明多点 in-flight、async completion 或 FDD 2,000/s 的可行性。

4. **P2 是容量问题，不是单跳时延问题。**
   在 UL-heavy 下 p50/p99 完全不随 concurrency 变化；当前 TDD0.3 的 600 PUSCH/s
   已经被 concurrency=2 覆盖（`max_in_flight=1`）。只有 FDD/多 UE 或更高密度才可能
   需要 concurrency>2。

### 11.4 下一步

只差一条控制腿来区分“并发”与“RF 漂移”：

- 在 P2-B5 之后再跑 **P2-B2 repeat**（UL-heavy、concurrency=2、merged、同一个
  GPU_TIME 与 300 s 条件）；
- 如果 repeat 的 SINR 接近 B4/B5（约 18.4–18.7 dB）但吞吐仍约 21.8 Mbit/s：
  并发/worker 数确实是容量杠杆；4 并发对 UL-heavy 有意义，单跳时延不变；
- 如果 repeat 的吞吐回到约 28–30 Mbit/s：前面的增长是 RF 漂移，不是并发；P2 需要
  更严格的条件控制；
- 在 repeat 结果前，不修改并发默认，不实现 async completion，不宣称 FDD 2k 可行。

FDD 30 kHz 满带仍需单独的 FDD 配置；当前 UL-heavy 0.50/1000 PUSCH/s 的结论不能
外推到 FDD 2,000/s。

### 11.5 P2-B2 repeat（2027-01-02，有效但链路不匹配）

在 P2-B5 之后补跑的 c2 merged repeat：

| 项 | P2-B2（首次） | P2-B2 repeat | P2-B4 | P2-B5 |
|---|---:|---:|---:|---:|
| iperf Rx | 21.8 Mbit/s | **19.7 Mbit/s** | 28.8 Mbit/s | 30.6 Mbit/s |
| 平均 SINR | 17.79 dB | **15.06 dB** | 18.39 dB | 18.65 dB |
| `ul_pipeline` p50/p99 | 1,314 / 1,595 µs | 1,309 / 1,587 µs | 1,316 / 1,595 µs | 1,316 / 1,597 µs |
| `ul_gpu_pipeline` p50/p99 | 1,248 / 1,515 µs | 1,243 / 1,511 µs | 1,249 / 1,514 µs | 1,248 / 1,512 µs |
| `merged_hop` exec p50 | 427.6 µs | 426.5 µs | 427.0 µs | 427.2 µs |
| `ul_pipeline` samples | 226,394 | 247,760 | 278,615 | 288,007 |
| cbs/lane | 2.00 | 2.00 | 2.00 | 2.00 |
| max_in_flight | 1 | 1 | 1 | 1 |
| RF warning | 2 | 62 | 2 | 18 |
| stale | 0 | 4 | 0 | 0 |

repeat 有效：`ul_ratio=0.50`、concurrency=2、merged、`channel_estimator` 在 shared
burst、`gpu_wait` 归零、`cbs/lane=2.00`；没有 event 残留。contract MET、0 crossings、
0 FAPI/CB、RLF=0、UL discard=0。

但它没有解决“并发 vs RF”的分叉：repeat 的吞吐降到 19.7 Mbit/s，**同时平均 SINR 也从
17.79 降到 15.06 dB，RF warning 从 2 增到 62**。所以：

- 不能把 repeat 的 19.7 与 c4/c5 的 28.8/30.6 直接归因于 concurrency；
- 也不能把 repeat 与首次 c2 的 21.8 差异归因于 concurrency；
- 可以确认的是：**c2 始终没有产生多 in-flight（max_in_flight=1）**，且这些腿的单跳
  时延和 `merged_hop` exec 都稳定；repeat c2 在更低 SINR 下仍有更多 CRC-OK 跳
  （247,760 vs 首次 226,394），说明 c2 的 PDU/跳数不是固定的 worker 上限，吞吐变化
  不能简单当成并发曲线；
- `max_in_flight` 仍未观察到 >1，因此 P2 的“多跳 GPU 命令缓冲重叠”目标依然没有成立。

**下一步：在当前低 SINR 条件下补一条 P2-B4 repeat（UL-heavy、concurrency=4、
merged），与上述 c2 repeat 做同 RF 对比。** 如果 c4 repeat 仍明显高于 c2 repeat，
并发是容量杠杆；如果接近 c2 repeat，则前一轮 c4/c5 的高吞吐主要来自 RF/MCS 漂移。
在结果前不改默认、不实现 async completion。

### 11.6 P2-B4 repeat（2027-01-02，有效）与 P2 结论

在当前低 SINR 条件下补跑 c4 merged repeat：

| 项 | P2-B2 repeat | P2-B4 repeat | P2-B4（首次） |
|---|---:|---:|---:|
| iperf Rx | **19.7 Mbit/s** | **15.4 Mbit/s** | 28.8 Mbit/s |
| 平均 SINR | 15.06 dB | **17.31 dB** | 18.39 dB |
| `ul_pipeline` p50/p99 | 1,309 / 1,587 µs | 1,311 / 1,602 µs | 1,316 / 1,595 µs |
| `ul_gpu_pipeline` p50 | 1,243 µs | 1,248 µs | 1,249 µs |
| `merged_hop` exec p50 | 426.5 µs | 426.5 µs | 427.0 µs |
| `ul_pipeline` samples | 247,760 | 176,410 | 278,615 |
| cbs/lane | 2.00 | 2.00 | 2.00 |
| max_in_flight | 1 | 1 | 1 |
| RF warning | 62 | 5 | 2 |
| stale | 4 | 0 | 0 |

c4 repeat 有效：`ul_ratio=0.50`、concurrency=4、merged、`cbs/lane=2.00`、
`merged_hop` 与 `channel_estimator` 正常、`max_in_flight=1`；contract MET、0 crossings、
FAPI/CB 0、RLF 0、UL discard 0。

**关键点：c4 repeat 的链路条件比 c2 repeat 好（SINR 17.31 vs 15.06 dB、RF warning
5 vs 62），但吞吐更低（15.4 vs 19.7 Mbit/s），跳数更少（176,410 vs 247,760）。**
因此：

1. 首次 c2→c4→c5 的 21.8→28.8→30.6 Mbit/s 吞吐上升 **没有被匹配 repeat 复现**；
   前面看到的差异至少很大一部分来自 RF/流量/调度条件，不能当成并发收益。
2. concurrency=4 在当前条件下没有带来吞吐或时延收益；没有证据支持把默认并发从 2
   提高。相反，c4 repeat 在更好的链路上反而更低，需要把它作为“不要贸然提高并发”
   的反例。
3. `max_in_flight` 仍为 1，c4 repeat 也没有让多跳 GPU 命令缓冲重叠；P2 的“多跳
   in-flight”目标仍未成立。
4. 所有 P2 腿 `merged_hop` exec p50 约 426–428 µs、端到端 p50 约 1.31 ms；并发和
   lane order 都没有改变单跳时延。P2 是容量/调度试验，不是单跳时延优化。

### 11.7 P2 结束判定

- **P2-A（event）**：更差，`cbs/lane=3.00`、`gpu_wait≈400 µs`、p50 约 +178 µs；
  **拒绝，merged 保持默认**。
- **P2-B（concurrency 2→4→5）**：首次吞吐上升不可复现；c4 repeat 在更好链路上
  反而更低；`max_in_flight=1`；p50 不变；**没有证据支持提高默认并发，也没有证据
  支持 async completion / 多跳 in-flight 的实现**。
- **当前默认**：`max_pusch_and_srs_concurrency=2`、merged。保持。
- **P2-B 的额外 `gnb_p2b_ulheavy` 腿**是 event 残留，不作为控制；已作废。
- **FDD 2,000/s** 仍未测；现有结果不支持外推。
- **下一步进入 P3**：约 470 µs 的整槽收包等待（`ul_rx_wait`）是剩下的最大单跳项；
  当前 lower PHY 没有可运行符号级策略，需要独立设计/裁决。P3 不改 fused kernel。

## 12. P3-A：half-slot 收包诊断（已实施，待飞行）

- 设计：`doc_chinese/phy_pipeline_gpu/p3_receive_latency_design.md`
- 飞行手册：`doc_chinese/phy_pipeline_gpu/wip/p3_runbook_2027-01-02.md`
- 诊断开关：`OCUDU_UL_RX_HALF_SLOT=1`，默认 OFF；整槽默认不变。
- 实现：
  - `ru_sdr_config_translator.cpp` 在诊断开关打开时选择 `half_slot`；
  - `lower_phy_baseband_processor` 的 phase 对齐推广到 slot/half-slot 块，
    启动打印 `[ul_rx_policy] receive block=... (half-slot=...)`；
  - 不改变 `slot` 默认路径、fused lane、PUSCH 调度或调度器。
- 当前验证：构建通过、`lower_phy_test` 通过、macOS 全量 CTest 13,747/13,747 通过；真实 UE
  的 A-B-A 尚未执行。
- 预期边界：half-slot 可把单块 `ul_rx_wait` 降到约一半，但 PUSCH 仍在最后一个符号
  收尾；如果 `ul_pipeline`/`ul_gpu_pipeline` 不变，则 P3-A 不是端到端收益，停止，
  不默认启用。P3-B 完整符号级 / P3-C 上层提前处理只有在 P3-A 显示端到端收益后才评估。

## 13. P3-A 实测结果（2027-01-02，固定 half-slot 作废）

- 实际找到的日志：`gnb_p3a0_slot.*`（A0）、`gnb_p3a1_halfslot.*`（A1）；未找到 A0b。
- A0 与 A1 均有 `[ul_rx_policy]`，A0 block=11520（slot），A1 block=5760（half）。
- A0：`ul_rx_wait` p50 470.6µs、`ul_pipeline` p50 1344µs、stale2、host sample assembly
  0 copied、contract MET 7/8、iperf 15.1Mbit/s。
- A1：`ul_rx_wait` p50 **244.8µs**、`ul_pipeline` p50 **1337µs**、stale0、iperf
  15.7Mbit/s；但 `host sample assembly` 有 **684,441 / 9,582,174 symbols copied**，
  **contract NOT MET（1 of 7 failed）**。
- `ul_pipeline` p50 只差约 7µs，p99 只差约 6µs；**half-slot 没有把 470µs 的收包等待
  变成 470µs 的端到端收益**。
- 原因：固定的半槽样本数不等于 7 个 OFDM 符号（CP 长度分布使半槽边界切到一个符号），
  所以每槽有一个符号必须 host 拼装；7.14% 的复制比例就是该机制的直接证据。
- 判定：**P3-A 的固定 half-slot 为无效交付臂**；默认不再启用、不要追 `ul_rx_wait`
  单项。当前 470µs 是由整槽 PUSCH 收尾决定的；若继续，必须走 P3-B（真正的符号级
  收包和 buffer ownership），但相对收益已有上限：P3-A 只有约 7µs，旧工作流 CPU DFT
  的符号级只多省约二十到几十 µs，且会改动 DL/收包时序。
- 结论：P3 不继续实施 P3-B；P3-C（上层 PUSCH 提前处理）未做。把该成本记为
  “整槽调度/最后一个符号依赖”，不列为可单独移除的延迟。

## 14. SoC 架构角度（2027-01-02）

分析：[macos_soc_latency_analysis.md](macos_soc_latency_analysis.md)。

结论：470 µs 是整槽样点到达/调度边界的等待，CPU/GPU/NPU 不能提前得到未来样点。
SoC 能做的是：

- 用 P-core/QoS 降低 tail（不降低 median）；
- 用 CPU 前端与所选 GPU/ANE 接收路径的流水把可提前的工作与收包重叠；GPU 与 ANE
  是二选一，不是同一 PUSCH 上同时使用；
- 用 UMA/零拷贝消除数据搬运（但当前 470 µs 不是搬运）；
- 若要让等待结构性下降，需要 CP-aware 符号级收包 + 上层 PUSCH 流式处理，或改变
  空口槽长/mini-slot；固定 half-slot 已证伪（contract + host copy 失败）。

GPU 与 ANE 是两条并列候选接收路径，均以 CPU DFT 的 T-F 网格为输入并输出 LLR；
ANE 不是 LLR 后的模型。CPU DFT 是共享前端。GPU 的 CE 可以在最后 DMRS 后开始
（当前配置最后 DMRS 在 symbol 11，约 429 µs，之后只剩约 71 µs 收包窗口）；
ANE 的 depth-3 网络输入是完整 `[612,14,12]` 平面，必须等整槽，且模型服务本身约
1.5ms（c24）/更大。因此 ANE 当前无法从 470 µs 等待中获益；GPU 路径也只有最后 DMRS
之后的有限窗口。LDPC/CRC 才在 LLR 之后。P3 的符号级/上层联合处理未启动，需独立设计。
