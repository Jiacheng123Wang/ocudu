# WP2 实现记录：radio `no_data` 语义对齐

- 日期：2026-12-29
- 分支：`sync/main-20261229-followups`
- WP2 代码提交：`5e32e421e5` phy: drop undelivered radio blocks in the lower PHY receive loop
- 计划文档：[`upstream_main_merge_followup_plan_2026-12-29.md`](upstream_main_merge_followup_plan_2026-12-29.md)

## 1. 背景

UHD 和 ZMQ 的接收流在传输没有交付数据块时会通过
`baseband_gateway_receiver::metadata.error = rx_error::no_data` 报告。上游 lower PHY 的
`lower_phy_baseband_processor::ul_process()` 没有消费这个字段，会把未交付块里残留的样本或
静音当作正常块继续送入 uplink processor；如果该块的 `ts` 为 0（停止/错误返回），还会用 0
更新 `last_rx_timestamp`，污染 TX throttle 的参考时间。

## 2. 修改

- `lib/phy/lower/lower_phy_baseband_processor.cpp`：
  - 正常接收路径在入队 uplink task 前检查 `rx_metadata.error == rx_error::no_data`；若是，直接
    丢弃该块（缓冲池引用在这里释放），不产生 uplink task。
  - 丢弃后仍继续调用接收循环（`rx_executor.defer(ul_process)`），保证停止计数器和 radio 停止
    流程不会因为一个不发数据的 radio 而卡死。
  - 首次 no_data 丢弃打印一次 error 级别日志，避免静默丢块。
  - `last_rx_timestamp` 只在 `rx_metadata.ts != 0` 时更新；缓冲池耗尽走 discard buffer 的路径也
    一样处理。timestamp 0 的停止/错误返回不再移动 TX throttle 时间线。
- UHD/ZMQ 的 `no_data` 标记保持不变，现在由 lower PHY 正确消费。ZMQ 无界等待/超时路径与 UHD
  超时/give-up 路径都走同一套 lower PHY 丢弃语义。
- Sidekiq 的接收状态机不在本次改动范围：它不是 `rx_error::no_data` 的设计来源，且其
  `skiq_receive` 的 no_data 路径是内部 poll/重试语义。

## 3. 验证

- 新增 `lower_phy_test` 用例：
  `LowerPhy/LowerPhyFixture.BasebandUplinkNoDataIsDropped`（48 组参数），验证 no_data 块不入队
  uplink task， receive 循环继续；随后正常块被处理。
- 完整 `lower_phy_test` 二进制：624/624 通过。
- macOS 全量：在最终测试修复 `f87edc3b35` 上 **100% tests passed, 0 failed out of 13745**；
  总耗时 597.66 s。首次 WP2 全量运行曾有一条与 no_data 无关的 SCTP disconnect 测试失败
  （usrsctp 异步删除 association handler）；该测试在 Apple 上改为驱动 broker 直到 handler 删除，
  连续 10 次单测和第二次全量运行均通过。
- Ubuntu 全量：在 `5e32e421e5` 上 **100% tests passed, 0 failed out of 13708**；总耗时
  675.93 s。最终提交 `f87edc3b35` 只加入了 macOS 的 SCTP disconnect 测试异步等待；同步该提交后
  在 Ubuntu 上重建并运行了 `sctp_network_gateway_test`，**57/57** 通过。

## 4. 后续

- WP2 完成。新 lower PHY 最初没有恢复 Apple 自定义 `ul_rx_stats` 的 receive-side no_data 计数；
  当时只做了一次性日志和丢弃。2026-12-30 已补回 `ul_pipeline_probe` 接收侧统计
  （`75710a50bd`），并在 `a95fafd42d` 恢复了 `ul_rx_stats`（含 `rx_no_data` 计数）、
  `[ul_rx_timing]` 和 `radio sample continuity` 检查。
