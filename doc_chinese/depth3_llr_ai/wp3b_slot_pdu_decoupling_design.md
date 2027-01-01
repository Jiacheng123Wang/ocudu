# WP3B 设计 spike：slot 与 PDU task completion 解耦

> **状态**：更新（2027-01-01，加入 CPU 对照）。**WP3B FSM 解耦决定不做（关闭）**：CPU 模式 depth=6 已完成目标压力
> （0 FAPI/CB、stale=0），4 arm 单次延迟翻倍、总吞吐不增，证明瓶颈在单 ANE 的 AI 模型服务吞吐而非
> FSM/context。`v5_c24b12` 只是容量对照、存在容量损失，当前默认仍为 `v7v7a_c64b18`。本文保留代码
> 事实、风险和证据，供未来若出现非模型容量问题再评估。配套计划见 `npu_arm_and_tail_optimization_plan_implementation.md`。

## 1. 现象与证据

2027-01-01 同一单手机、低 SINR、上行满缓冲、612-heavy 的目标压力下：

| depth | `[ul_pipeline]` samples | stale | stale 占比 | CE p99 | FAPI busy | reserve | CB pool | UL discard |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 6  | 3,696 | 28,801 | 88.6% | 87.9 ms | 78 | 588 | 243 | 381 |
| 12 | 1,016 | 9,995 | 90.8% | 103.8 ms | 41 | 792 | 316 | 414 |
| 16 | 3,119 | 27,780 | 89.9% | 92.3 ms | 35 | 516 | 165 | 438 |

三档都出现 FAPI busy、reserve buffer、CB pool、UL discard 和 88.6–90.8% stale；depth 从 6 增加到 16
没有消除问题，也没有单调改善。RF/吞吐/RLF 条件未完全配对，但三档一致。`[ul_rx_wait]` p99 仍只有
约 0.6 ms，说明瓶颈不在无线接收路径。

**决定性 CPU 对照（2027-01-01，depth=6）**：`--expert_phy.phy_pipeline cpu`（无 AI）在同一目标压力下
FAPI/CB/HARQ 全部为 0，74,383 个 CRC-OK hops，stale=0，iperf 9.96 Mbit/s，CE p99=34.5 us，
`ul_pipeline` p99=836 us。差距与 AI 612 单次 6–8.5 ms 的服务时间一致，因此主要瓶颈是 AI 模型服务吞吐，
不是 processor/FSM。CPU 模式 p99 836 us > 500 us 仍无 stale，也说明 6 帧流水线的 slack 足以容纳该
延迟；问题在于持续到达率超过 AI 服务率。

**4 arm 对照**：将 `max_pusch_and_srs_concurrency` 从 2 提升到 4 后，FAPI/CB/HARQ 与 stale 并未改善
（stale 95.0%，reserve 1,577、CB pool 807、discard 875），612 单次前向从约 8 ms 上升到约 16 ms，
总吞吐没有提升。单 ANE 已经饱和，增加 arm 只会增加单次延迟。进一步排除“arm 数不足”作为解决方向。

## 2. 代码事实

1. `nof_ul_rg` 当前等于 `ul_pipeline_depth_frames * nof_slots_per_frame`；每个 uplink processor 拥有
   独立的一份 grid、PDU repository、PUSCH 适配器/UE 参数数组和 payload pool。
2. `uplink_processor_fsm` 只有在所有 PDU 的 `on_finish_processing_pdu()` 将 pending 计数降到 0 后才回到
   idle；`get_pdu_slot_repository()` 在非 idle 时返回空，FAPI 适配器因此报 `UL processor is busy`。
3. 异步 PDU task 以 lambda 捕获 `this`、`pdu`、`ues` 和 `grid`；PDU repository 的队列和
   `pusch_ues` 会在下一 slot 的 `get_pdu_slot_repository()` 中 clear/reset。因此，仅放开 FSM 而不
   迁移这些对象会导致悬空引用/数据竞争。
4. 每个 PDU 的完成路径覆盖 PUSCH、PUCCH、SRS、discard 和 executor 失败；资源生命周期分散在这些路径。

## 3. 解耦意味着什么

真正的“slot 与 PDU task completion 解耦”要求至少：

- 为每个仍在执行 PDU task 的 slot 保留独立的 PDU 参数、`pusch_ues`、grid、payload 和 stop token；
- PDU task 不再引用 processor 的可复用成员，而是引用一个可迁移的 slot context；
- FSM/资源池允许多个 context 并存，grid 的释放条件由“PDU 全部完成”改为 context 完成；
- FAPI/HARQ/停止路径在多 context 下保持一致。

这不是一个局部状态机修改，而是 **把当前每个 processor 内隐式的 per-slot context 显式化并池化**。
在资源数量上，它与增加 `nof_ul_rg`（也就是增加 depth）是同类操作；depth=16 已有 320 个独立
processor/context，仍出现约 90% stale。解耦能允许更多 outstanding context，但不会增加 NPU/CE 的
服务能力，若下游仍饱和，只会把队列从 FAPI 层移到内存/CE 队列，可能增加内存和延迟。

## 4. 结论与建议

**当前不建议直接实施大规模 FSM 解耦，决定不做（关闭）。** 证据不支持“processor 串行是主要瓶颈”：
- 增加 context 数量（depth 6/12/16）没有改善 FAPI/CB/HARQ 或 stale；
- CPU 模式同一 depth=6、同一 upper PHY 下 0 FAPI/CB、stale=0，直接排除了 processor/FSM/无线接收作为
  目标压力的主因；
- 目标压力下 612 模型单次前向耗时长（当前观测 mean 约 8.4 ms 级），而 AI 只有 2 个 dependency arm；
- `[ul_rx_wait]` 正常，问题在 AI/CE 服务队列。

建议的下一步（应先于 WP3B 代码）是测量并决胜：

1. 统计目标压力下每 slot 的 PUSCH 到达数、每 PUSCH 的排队/服务时间、2 个 arm 的实际繁忙率；
2. 分离“等待 FAPI 接入/processor 可用”“等待 PUSCH lane/arm”“等待 CE/模型”三段；
3. 评估减少 arm 占用时间（模型/批量/线程）或增加有效 arm 是否比扩大 context 更有效；
4. 如果测量证明存在大量“processor 因 async PDU 未完成而被拒绝、但 arm 仍空闲”的窗口，再重新
   设计 context 池；当前 WP3B 关闭，优先做模型服务容量/质量。

若后续实施，最小安全改动应限定为：
- 显式 slot context 池 + PDU 迁移；
- context 完成后才释放 grid；
- 每个 context 独立 stop token/discard 路径；
- 多 slot 并发、discard、executor 失败、停止时 in-flight 的 FSM/生命周期单测；
- FAPI busy、HARQ discard、内存回归测试。

## 5. 风险

- 大范围生命周期改动，容易引入悬空引用、grid use-after-free 和停止时 hang；
- 内存/资源占用随 context 数线性增长；
- 在服务容量不足时可能掩盖问题而不是解决问题，使 FAPI busy 下降但 HARQ/延迟变差；
- 与 WP1 共享 engine、WP2 arm 收敛以及 D1 hand-over/early measurement 的交互需要逐项验证。
