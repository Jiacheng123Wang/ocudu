# WP1 实现记录：Apple lower PHY 移植

- 日期：2026-12-29
- 分支：原在 `sync/main-20261229-followups`；2026-12-30 fast-forward 后当前在 `apple-silicon`
- WP1 代码提交：
  - `88c5f9823e` phy: port the Apple lower PHY fused lane and device-grid wiring
  - `eb5a1def19` phy: share one OFDM demodulator across the PUxCH slot objects
- 计划文档：[`upstream_main_merge_followup_plan_2026-12-29.md`](upstream_main_merge_followup_plan_2026-12-29.md)
- 试合并检查点：`sync/main-20261229`（`5cf9488e01`）
- `apple-silicon` 已包含本 WP 并完成 fast-forward；post-FF 的 CE host-scalar 修复（`47e5ff0b42`）
  也在 `apple-silicon` 上。

## 1. 本 WP 做了什么

WP1 采用“保留上游 lower PHY 的引用计数 buffer 所有权和 stop 模型，恢复 Apple fused lane / Metal /
device-grid 路径”的方向。实现结果如下。

### 1.1 页对齐接收缓冲区

- 标准 `baseband_gateway_buffer_dynamic` 改用 `page_aligned_allocator<ci16_t>` 内部存储，保持上游
  `baseband_gateway_buffer_ptr` / `baseband_gateway_buffer_pool` 所有权接口不变。
- lower PHY 的接收缓冲区和符号装配临时缓冲区因此都位于页对齐、页取整的分配中，Metal DFT 的
  `submit_grid_write` 可以按 `compat::describe_aligned_allocation()` 找到分配基址并使用零拷贝。
- 既有 `baseband_gateway_buffer_dynamic_aligned` 类及其测试保留。

### 1.2 PUxCH fused-lane pipeline

- `puxch_baseband_demodulator` 根据 OFDM demodulator 的 `get_pipeline_depth()` 选择执行路径：
  - `pipeline_depth > 1`（Metal DFT）：通过 `submit_symbol()` 提交各端口 transform，按 FIFO 顺序
    `finish_symbol()`；在 slot 最后一个符号后 drain 并记录 t2f probe。
  - `pipeline_depth == 1`（CPU DFT）：保留上游按端口异步任务路径。
- 一个 PUxCH processor 共用**一个** OFDM demodulator；`puxch_processor_impl` 仍保留最多 4 个并发
  slot 的 request 环和 per-slot PUxCH 对象，但 fused-lane 路径在 slot 结束时 drain 当前 pipeline，
  因此不需要为每个 slot 对象各分配一套 Metal pipeline。CPU 路径继续共享线程安全的
  `ofdm_demodulator_pool`。
- 只有跨越接收块或需要 CFO 补偿的符号才会被装配；完整位于接收块内的符号直接以 receive buffer
  的视图传递（in-place），不再为 page alignment 强制每符号复制。`ul_host_stats` 的
  `host sample assembly` 检查因此重新适用。
- PUxCH pipeline 的 in-flight 条目持有 `baseband_gateway_buffer_ptr_view` 的引用；对于延迟执行的
  Metal backend，额外通过 `retain_input()` 把样本视图交给引擎，保证 `finish_symbol()` 之后样本仍存活。

### 1.3 device-grid 和 DFT 方向

- `lower_phy_configuration::device_resource_grid` 重新贯通到
  `uplink_processor_configuration` 的 `device_grid_write` / `grid_consumed_on_device`，再到
  `puxch_processor_configuration` 和 `ofdm_demodulator_configuration`。
- `lib/ru/sdr/lower_phy/lower_phy_factory.cpp` 恢复 RX/TX 拆分：
  - RX 使用 `config.dft_processor_type`（`metal` / `gpu` 可用时走 Metal；Metal 未编入时回退 CPU）；
  - TX 始终使用 CPU DFT；
  - CPU RX 仍用 `ofdm_demodulator_pool` 包裹以支持上游并发任务；Metal RX 直接使用基础
    demodulator，由 PUxCH 共享。
- `uplink_processor_configuration` / `puxch_processor_configuration` 的 `device_grid_write` 增加
  默认值 `false`，避免测试夹具中的未初始化读取。

### 1.4 probe / statistics

- 恢复 Apple lower PHY 的 host sample 统计与其 pipeline contract 检查：
  - `[ul_host] symbols=... in_place=... cfo_round_trips=... cfo_commands=... cfo_hz=... assembled=...`
  - `cfo compensation` 检查（仅在 pipeline mode 已发布时适用；round trip 只在有 offset 时计数）；
  - `host sample assembly` 检查（in-place 与装配计数）。
- 恢复 PUxCH `ul_pipeline_probe::record_t2f_end()`：pipeline 路径在 slot drain 后记录，CPU 异步路径
  在最后一个符号完成时记录。
- 当前 lower PHY 已没有 `metrics_enabled` 配置，之前 Apple 的 baseband metrics 计数/检查没有保留；
  `baseband_cfo_processor` 的 `get_cfo_hz()` / `get_nof_scheduled_commands()` 现在被 host stats 消费。
- 原未恢复、后于 2026-12-30 补回的 probe/调试项（见 §5）：
  - Apple 自定义 lower PHY receive loop 中的 `ul_pipeline_probe` receive/timing 系列（`record_start`、
    `record_rx_wait`、`record_slot_*` 等）以及 `compat::lane_grid` 接收侧报告；它们依赖已被上游
    lower PHY 替换的自定义接收策略。
  - `td_capture` 调试捕获（`OCUDU_UL_DUMP_TD`）。
  - 接收统计与连续性：`ul_rx_stats`/`[ul_rx_timing]`/`radio sample continuity` 检查
    （2026-12-30 由 `a95fafd42d` 恢复）。

### 1.5 测试

新增/调整的测试：

- `baseband_gateway_buffer_dynamic_aligned_test`：标准 `baseband_gateway_buffer_dynamic` 存储页对齐。
- `puxch_processor_test`：
  - `LowerPhyPuxchPipelineFixture.PipelinedDemodulationNotifiesEachSymbolOnce`
  - `LowerPhyPuxchPipelineFixture.PipelinedInputIsRetainedForDeferredBackend`
- `lower_phy_uplink_processor_test`：
  - `LowerPhyUplinkProcessorFixture.ContainedSymbolsAreProcessedInPlace`
- 既有 Metal OFDM/DFT 测试和 `baseband_gateway_buffer_metal_smoke_test` 继续通过。

## 2. 验证结果

- 构建命令：`cmake --build build -j"$(sysctl -n hw.ncpu)"` / Ubuntu `cmake --build build -j"$(nproc)"`。
- 测试命令：`cmake --build build --target test`。
- macOS 最终结果：在最终代码 `eb5a1def19` 上 **100% tests passed, 0 failed out of 13745**；总耗时
  560.87 s。新增的 gtest case 运行在既有测试二进制内；buffer 页对齐测试增加了一个新的 CTest 项。
- Ubuntu 最终结果：
  - 全量测试在 `88c5f9823e` 上 **100% tests passed, 0 failed out of 13708**；总耗时 671.34 s。
  - 最终提交 `eb5a1def19` 只共享一个 OFDM demodulator（相对于 `88c5f9823e` 仅改动 PUxCH
    factory/processor 和相应测试）。同步该提交后，在 Ubuntu 上重建并重跑了
    `puxch_processor_test`（**218/218**）和 `lower_phy_uplink_processor_test`（**60/60**），均通过。

## 3. 与原计划的差异和仍未完成项

1. **Metal fused lane 以 slot 为单位串行 drain。** 为保留 Apple `ofdm_demodulator` 的单个 block
   语义，pipeline 在当前 slot 最后一个符号后 drain；CPU 路径保留上游跨 slot/按端口的并发任务。
   因此上游 `puxch` 的“多 slot 重叠”能力在 Metal fused-lane 路径上不启用，Metal 的并发发生在
   slot 内 transform 流水线。
2. **共享单个 OFDM demodulator。** 为不按 4 个并发 slot 重复分配 Metal 资源，一个 PUxCH processor
   共用一个基础 OFDM demodulator；per-slot PUxCH 对象仍存在并各自维护请求序号。
3. **未恢复 Apple 的 `acquire_symbol_buffer` 接口。** 上游 view 所有权配合 uplink processor 的
   页对齐临时缓冲池承担符号装配；Apple 原有 host contract/assembly 测试需要改写为 view 语义
   （本 WP 增加了等价测试，而不是原样恢复备份分支的测试文件）。
4. **接收侧 Apple probe / lane grid / `td_capture`。** 2026-12-30 已按上游 receive 策略补回
   （`75710a50bd`，见 §5）：接收侧 probe/timing、lane_grid feed/report、`td_capture` 和
   `pusch_decoder::configuration.slot` 配对修复。`a95fafd42d` 又恢复了 `ul_rx_stats`/
   `[ul_rx_timing]` 和 `radio sample continuity` 检查。无射频 test-mode 已验证接收等待/hop/
   lane_grid/`td_capture`/rx stats/continuity；真实 UE 的 `[ul_pipeline]`/CRC-OK 序列待复验。
   `metrics_enabled`/baseband metrics probe 和备份测试文件是否恢复仍待确认。
5. **WP3 第 4 项状态变化。** `baseband_cfo_processor` 的探针字段现在被 host stats 使用，
   清理决策可以据此重新评估；`has_cfo()` 仍是 `applies_compensation()` 的别名。

## 4. 下一步

按计划继续 WP2（radio `no_data` 语义对齐），然后 WP3、WP4。WP1b 的接收侧 probe、
lane_grid/`td_capture`、`ul_rx_stats`/continuity 已在 2026-12-30 补回并经第 13 轮真实 UE 验证
（§5）；其余 `metrics_enabled`/baseband metrics probe、残余 probe 计数差异和备份测试文件归属
仍需确认。

## 5. 2026-12-30 WP1b：接收侧 probe/lane_grid/`td_capture` 补移植

`75710a50bd` 在上游 lower PHY 结构上补回以下合并时漏掉的功能：

- lower PHY 接收路径的 `ul_pipeline_probe` 起点与时间序列：`record_start`（在 `receive()` 之前，
  包含接收等待）、`record_thread_cpu_boundary`、`record_rx_wait`、`record_slot_samples_complete`、
  `record_slot_rx_wait`；相位建立中的未对齐块不记录起点。
- `compat::lane_grid` 接收侧 frontier feed，并在 gNB 的 P0 dump 路径注册 `lane_grid_report`。
- `OCUDU_UL_DUMP_TD` 的 `td_capture`。
- `pusch_decoder::configuration.slot = pdu.slot`。该字段此前遗漏，导致 LDPC 起点全部记录为
  slot 0，`[ul_ldpc_decode]` 和 phase-segment 探针无法配对。
- `a95fafd42d` 恢复 `ul_rx_stats`/`[ul_rx_timing]` 和 `radio sample continuity` contract 检查，
  覆盖正常与 discard receive 路径；contract 检查总数由 6 增至 7。

验证：

- `lower_phy_test`、`puxch_processor_test`、`ul_pipeline_probe_test`、
  `pusch_decoder_unittest`、`pusch_processor_unittest` 共 20/20 通过；probe-on 与 probe-off
  的 gNB 构建均通过。
- 无射频 `realtime_loopback` + test-mode 10 s（`a95fafd42d`）：`[ul_rx_wait] samples=17014`、
  `[ul_rx_wait_hop] samples=5093`；`[ul_rx] blocks=17026 gaps=0`、`radio sample continuity -> OK`、
  `contract MET (4 of 7 applicable)`；`OCUDU_UL_LANE_GRID=1` 时 `[lane_grid]` 输出
  `grid armed from 17026 hop(s)`；`OCUDU_UL_DUMP_TD` 写出 `_td.txt/_td.bin`。证据在
  `doc_chinese/work_tmp/wp1b_receive_probe_restore_20261230/`。
- 该 test-mode 的 PUSCH 全部 `crc=KO`，`[ul_pipeline]` 仍会打印 `no CRC-OK samples recorded`；
  随后第 13 轮真实 UE 验证了 CRC-OK 序列：`[ul_pipeline] samples=7374`、`[ul_ldpc_decode]
  samples=7326`、phase 三段各 7,326、`[ul_rx_wait] samples=340160`、`[ul_rx_wait_hop]
  samples=4777`、`radio sample continuity` 0 gaps/340,183 blocks、`contract MET (4 of 7
  applicable)`。CPU 模式下 `[ul_dft_wait]`、`[ul_by_size] iq2llr` 和 `[ul_gpu_lane]` 的
  无样本/MISMATCH 属模式预期。`[ul_rx_wait_hop]` 4,777 条低于 pipeline 7,374 条的原因已定位：
  probe 的 slot wait registry 满 512 时按 slot key 删除最小 key，跨 SFN 回绕会丢新 wait；
  `15482136f9` 改为按插入序号淘汰并新增回归测试。`[ul_ldpc_decode]`/phase 少 48 条是 HARQ
  重传跳过 LDPC 解码（codeblock CRC 已 OK）的预期差异。证据：
  `doc_chinese/work_tmp/real_ue_20261230_cpu_probe_restore/`。

`metrics_enabled`/baseband metrics 探针属于 upstream main 已移除并迁移到 radio metric decorator
的配置，按 WP1 计划采用 main 设计，不是遗漏；备份分支 lower PHY 测试文件已由等价测试覆盖。
`[ul_rx_wait_hop]` 的 map 修复已由 fast-forward 后第 14/15 轮真实 UE 验证：`[ul_rx_wait_hop]`
分别为 9,073（= 9,072 + 1 stale）和 8,497（= 8,494 + 3 stale），与 lane/解码起点闭合；WP1b
残余计数问题已关闭。
