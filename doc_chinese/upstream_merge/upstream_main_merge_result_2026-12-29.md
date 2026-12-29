# 上游 main 合入 apple-silicon：试合并执行记录

- 日期：2026-12-29
- 集成分支：`sync/main-20261229`（本地分支，尚未推送）
- merge-base：`920f88c76a`
- 上游 main：`4baf426001`
- 合并前 apple-silicon：`d3ae697288`
- 合并提交：`5619da8fcd`
- 合并前备份：`backup/apple-silicon-pre-main-20261229`（指向 `d3ae697288`）
- 说明：本文记录的是实际试合并的结果；合并前的可行性分析和决策草案见
  [`upstream_main_merge_plan_2026-12-24.md`](upstream_main_merge_plan_2026-12-24.md)。

## 1. 结论

试合并已经落到独立的集成分支，`apple-silicon` 本地分支和远端都没有改动。原计划中的 74 个冲突全部解决，
macOS 全量构建和测试通过（13744 个测试，0 失败），Ubuntu 全量构建和测试通过（13707 个测试，0 失败）。

需要明确的是：**lower PHY 采用了上游新实现，没有保留 Apple 的 fused lane/page-aligned buffer 架构。**
Apple 的 lower PHY 自定义代码仍完整保存在备份分支里，后续需要单独开分支做移植（见第 5 节）。
这次合并保证的是 upper PHY、PUSCH 的 Apple 扩展、Apple 的 OFDM/DFT 实现以及 macOS 可移植性没有丢失；lower PHY
的 fused-lane 调度、设备网格顶层接通和对应的自定义测试暂时不在集成分支上。

## 2. 冲突处理与关键决策

| 领域 | 处理方式 |
|---|---|
| 构建/CMake/许可证 | 采用 main 的 CMake 与 SPDX 头迁移。清理了合并后同时存在的 lower PHY 自定义测试目标，以及 Apple/上游重复定义的配置字段。 |
| ASN.1 | 接受删除 `asn1_utils.{h,cpp}`，使用新的表驱动运行时。处理了 libc++ 上 `size_t` 与 `uint64_t` 是不同类型导致的 `pack_length`/`unpack_length` 未实例化问题。 |
| DFT/FFT | 使用统一工厂，同时支持 main 的类型（`auto`/`hwy`/`fftw`/`fftz`/`generic` 等）和 Apple 的 `cpu`/`vdsp`/`metal`；无参工厂委托到 `auto`；`auto` 在 Apple 上优先 vdsp。补上了 `run(span<ci16_t>)`。 |
| PUSCH | PUSCH 处理器迁移到 `common_parameters + ue_grant` 的新接口。保留了 Apple 的 `prepare()`、UL 捕获、depth3/helena 挂点、seam probe 和调试转储；`ul_chain_replay` 也迁移到了新接口。 |
| lower PHY | **采用上游新 lower PHY**（puxch 并发、引用计数 buffer、stop split、新的 buffer 所有权模型）。Apple 的 fused lane、page-aligned buffer、`rx_buffer_handle`、`locate_symbols`、lower PHY probe 和 fused-lane 调度挂点保留在备份分支，后续移植；Apple 的自定义 OFDM 解调器/Metal DFT 代码仍在树中，但 device-grid 顶层接通被关闭（见第 5 节第 3 项）。 |
| SCTP | 保留 macOS usrsctp 后端抽象；合入上游 EOF/ABORT 标志、关联查找/删除、SCTP 通知对齐修复；接收缓冲区提升到 64 KiB 级别，以支持上游新的大 PDU 测试。 |
| ZMQ/DIFI | ZMQ 采用上游 socket helper/连接模型，保留 Apple 的 macOS socket buffer 和 backoff；RX 侧恢复上游的无界等待语义，以通过 slow-peer 测试。DIFI 采用上游的 timestamp/try-recv/wait 模型，在 macOS 上补 select 回退和 timestamp 条件编译；TX socket buffer 增大到 1 MiB。 |
| apps/config/metrics | 采用上游 channel-based metrics；保留 Apple 的 reports/shutdown 钩子。清理了 DFT/metrics 的重复字段，禁用了空 UDP bind address 的 `create_and_bind()`，Linux capability 代码在 macOS 上为空实现。 |
| 测试 | 保留了 Apple 的 upper PHY 测试（stop-token、`ul_slot_hop_counts`）；对只在 Linux 上成立的新上游测试做了平台跳过或适配；对 macOS loopback 延迟导致的 DIFI 测试加了测试侧同步。 |

## 3. macOS 验证

- 构建命令：`cmake --build build -j"$(sysctl -n hw.ncpu)"`，退出码 0。
- 测试命令：`cmake --build build --target test`。
- 最终结果：**100% tests passed out of 13744**（0 失败）；其中 32 个测试标记为 skipped，另有 16 个测试
  Disabled（OFH non-RT integration、RLC stress、du_high benchmark 等，不属于失败）；总耗时 580.38 s。
- 因平台语义而跳过的测试（不是合并回归）：
  - SCTP 的 per-association fd / 多地址 peeled-off 相关测试：usrsctp 使用一个 association-multiplexed socket，没有 per-association fd。
  - `sockets_test` 的 `SO_BINDTODEVICE` 测试：macOS 使用 `IP_BOUND_IF`。
  - `ntn_config_update_remote_command_test` 中两个超出时钟范围的测试：macOS 的 `std::chrono::system_clock` 分辨率比纳秒粗，测试值可以被表示。
- 同时适配了两处 usrsctp/loopback 的异步时序：DIFI RX loopback 测试在发送数据报后等待其入队；新增的
  `sctp_network_server_test.when_association_handler_creation_fails_then_server_keeps_accepting_clients`
  在 macOS 上驱动 broker 直到 `SCTP_COMM_UP` 到达。
- 恢复并跑通的 Apple 测试：`UplinkProcessorFixture.stop_gives_up_on_a_grid_that_is_still_in_use`、
  `UplinkProcessorFixture.ul_slot_hop_counts_sees_a_two_hop_slot`、
  `UplinkProcessorFixture.ul_slot_hop_counts_keeps_a_one_hop_slot_at_one`。

## 4. Ubuntu 验证

- 构建命令：`cmake --build build -j"$(nproc)"`。
- 构建结果：全量构建在 `88141e99a4` 上成功（退出码 0）；在 `922c35fa10` 上的增量重建也成功。
- 测试命令：`cmake --build build --target test`。
- 测试结果：**100% tests passed, 0 tests failed out of 13707**；总耗时 682.75 s。全量测试在 `922c35fa10`
  上运行。之后 `c4c4d64e9c` 只修改了 macOS 宏保护内的 SCTP 测试驱动循环，Linux 编译结果不变；在该提交上
  单独重跑了 `sctp_network_gateway_test`，57/57 通过。

## 5. 已知后续项

这些不是本次试合并的 blocker，但在把集成分支推成正式 `apple-silicon` 之前应当明确处理：

1. **lower PHY 自定义特性移植。** 需要在备份分支和上游新 lower PHY 之间做一次专门移植：fused lane、
   page-aligned receive buffer、Apple probe/统计、Metal/device-grid 挂点，以及对应测试。
2. **radio `no_data` 语义。** Apple 的 UHD/radio stream 会通过 `baseband_gateway_receiver::metadata.error`
   报告 `no_data`；上游新 lower PHY 的代码没有消费这个字段。ZMQ 已恢复无界等待，但 UHD 路径仍需确认/对齐，
   否则丢弃的接收块可能被当作全零样本进入处理链。
3. **device-grid 配置项。** Apple 的自定义 `ofdm_demodulator` 和 `puxch_processor_configuration` 中仍保留
   `device_grid_write`/`grid_consumed_on_device` 代码，但上游新 `lower_phy_factory` 当前没有把
   `lower_phy_configuration::device_resource_grid` 传入 `uplink_processor_configuration`，因此
   `device_grid_write` 实际为 false。该路径目前是“代码还在、顶层未接通”。移植 lower PHY 时应重新接通，避免
   “配置了但没有效果”。
4. **baseband CFO 的 Apple probe 字段。** 保留了 `get_cfo_hz()`/`get_nof_scheduled_commands()` 和
   `applies_compensation()`；为了兼容上游代码加了 `has_cfo()` 别名。后续应决定是保留这些探针还是收敛到上游。
5. **Apple lower PHY 测试。** 采用上游 lower PHY 后，Apple 原来的 lower PHY 自定义测试没有进入集成分支；
   随 lower PHY 移植一起恢复。
6. **许可证头和格式。** main 的 6122 文件许可证头迁移已经合入，但 Apple 新增且未被 main 触碰的文件不一定都有
   新的 `OCUDU contributors` 头。`clang-format`/CI 风格检查也没有在本次试合并中作为独立提交执行。
7. **DFT 的 TX/RX 选择。** 上游新 `lower_phy_factory` 用一个 `dft_processor_type` 同时创建 OFDM
   modulator 和 demodulator 的 DFT factory；Apple 分支原来的 lower PHY 是 RX 用 Metal、TX 保持 CPU。采用上游
   lower PHY 后，如果配置 `metal`，TX 也会走 Metal DFT。移植 lower PHY 时需要确认这是否符合预期，或恢复
   TX-only CPU 的选择。
8. **性能回归。** 本次跑的是构建和 CTest，没有做与合并前 apple-silicon 的吞吐/时延/功耗对比；lower PHY 的
   性能评估要等移植完成后进行。

## 6. 当前分支状态与提交序列

- 本地集成分支：`sync/main-20261229`。
- `apple-silicon` 本地分支仍在 `d3ae697288`；`origin/apple-silicon` 没有变化。
- 本次验证没有推送任何远端分支。确认上述结果和后续项后，再决定是否把集成分支推送并合入 `apple-silicon`。

提交序列：

| 提交 | 内容 |
|---|---|
| `5619da8fcd` | 合并 main，解决 74 个冲突 |
| `d0cfba6574` | macOS 与 new lower/upper PHY API 适配 |
| `88141e99a4` | 新上游测试的 macOS 适配，并恢复 Apple upper-PHY 测试 |
| `922c35fa10` | DIFI RX loopback 测试同步 |
| `c4c4d64e9c` | SCTP association-handler 测试适配 usrsctp 异步通知 |
| 本文档提交 | 仅文档，不改变代码 |

macOS 最终全量测试在 `c4c4d64e9c` 上运行；Ubuntu 全量测试在 `922c35fa10` 上运行，`c4c4d64e9c` 的
Linux 编译结果相同，并在该提交上单独重跑了 SCTP gateway 测试。
