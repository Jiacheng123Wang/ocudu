# P3：整槽收包等待（`ul_rx_wait`）设计与实施计划（2027-01-02）

> 目标：缩短 `ul_rx_wait`（当前约 470 µs）并验证它是否能缩短端到端 PUSCH 时延。
> 本次只实施 P3-A（half-slot 诊断测量）；不改变交付默认。

## 0. 先明确目标与上限

当前 fused GPU 的 p50 账本：

```text
ul_gpu_pipeline p50 约 1.27 ms
  ├── ul_rx_wait         约 470 µs（整槽收包等待）
  └── 样本到 LLR          约 796 µs（fused lane/GPU 约 496 µs + host/队列约 300 µs）
ul_pipeline = ul_gpu_pipeline + LDPC/CRC/FAPI（约 50 µs）
```

`ul_rx_wait` 确实是最显眼的单项，但**它不等于可以拿掉的端到端时延**：

- 当前调度/上层 PUSCH 处理在 PUSCH 分配的最后一个符号之后才收尾；51 PRB 目标通常要等整槽。
- 收包粒度变成半槽/符号后，前端可以在后半槽到达前处理前半槽，但 PUSCH 的 CE/EQ/demap/LLR
  仍可能等到最后一个符号才能开始/完成。
- upstream merge 前的 `phy_latency` 工作流已经测过类似结构：
  - `OCUDU_UL_RX_SYMBOLS=1` + GPU DFT 曾因每符号一条 CB 造成前端提交膨胀、UL 吞吐
    崩塌（p41）；
  - CPU DFT + 符号级收包（C 臂）相对 CPU DFT + 整槽（B 臂）只多省约二十到几十微秒，
    且带来约一个 slot 的 DL 时序偏移；
  - 该工作流最终选择 CPU DFT + 整槽收包作为交付。
- 因此 P3 的合理目标是：**先测量收包粒度对 `ul_rx_wait` 和端到端 `ul_pipeline` 的真实影响**，
  不能预先承诺“减 470 µs”。

## 1. 当前代码路径

- `apps/units/flexible_o_du/split_8/helpers/ru_sdr_config_translator.cpp`：UHD 多线程
  传输选择 `baseband_rx_buffer_size_policy::slot`（整槽）。
- `lib/phy/lower/lower_phy_factory.cpp`：按 policy 决定 `rx_buffer_size`；half-slot
  枚举已存在，但普通 gNB 路径没有选中它。
- `lib/phy/lower/lower_phy_baseband_processor.cpp`：
  - 当前只在 `rx_buffer_size == nof_samples_per_slot` 时做 slot 相位对齐、丢首块；
  - 整槽块交给 `lower_phy_uplink_processor`，后者按符号拆分、写 grid、通知 puxch；
  - `record_start()` 在块接收前；`ul_pipeline` 起点是块开始的样点时间；
  - `ul_rx_wait` 是每次 `receiver.receive()` 的墙钟等待。
- `lib/phy/lower/processors/uplink/uplink_processor_impl.cpp`：已有符号级抽取、
  half-slot/full-slot 通知；`puxch` 已经按符号处理，但当前 PUSCH 分配仍由
  最后一个符号触发完成。
- `lib/phy/lower/modulation/ofdm_demodulator_impl.h`：`block_batching_enabled()` 现在
  不再因非整槽收包关闭批处理；当前 UHD 路径使用 CPU DFT。

## 2. 方案分层

### P3-A：half-slot 收包诊断（本次实施）

利用已有的 `lower_phy_baseband_buffer_size_policy::half_slot`，通过一个**默认关闭的
诊断环境变量**选择 half-slot：

```text
OCUDU_UL_RX_HALF_SLOT=1
```

为什么先选 half-slot：

- 30 kHz、normal CP 下 14 个符号/槽；半槽正好 7 个符号，半槽边界是符号边界；
- 不需要像 1-symbol 收包那样动态按 CP 计算每次 receive 的长度；
- 现有 lower PHY 已有 half-slot enum 和符号处理路径，改动集中在选 policy 与
  receive phase 对齐；
- 能先回答“把 receive 块减半，`ul_rx_wait` 与端到端到底动多少”，且不破坏 1-symbol
  路径的批处理前提。

### P3-B：完整 symbol-level receive（不在本次实施）

如果 P3-A 证明块粒度对端到端有实质影响，再评估移植旧 S-7g-13 的 symbol-grained
路径。它需要：

- 给当前 upstream lower PHY 增加 `locate_symbols` 类接口；
- 在当前 lower PHY 的 buffer 所有权模型下实现“一个 slot buffer 由多个 receive view
  共享”的填充；
- 保证 CPU DFT/block batching 不被拆成每符号一条提交；
- 单独评估 DL 时序余量（旧 C 臂曾付出约一个 slot 的 DL 偏移）。

这是明显更大的工程；在 P3-A 没有显示端到端收益前不实施。

### P3-C：上层 PUSCH 提前处理（不在本次实施）

即使收包更早，PUSCH 仍需等到最后一个符号/最后一个 DMRS 才能完成 CE/EQ/demap。
要把 470 µs 真正拿掉，需要改变上层 PUSCH 的按符号处理/调度触点和 LLR 完成路径，
不属于 lower PHY receive 的 P3-A；未经独立设计不做。

## 3. P3-A 实施内容

1. `ru_sdr_config_translator.cpp` 增加 `OCUDU_UL_RX_HALF_SLOT` 诊断选择：
   - 未设置/0：保持交付 `slot`；
   - 非空/非0：选择 `half_slot`；
   - 仅用于测量，不改变默认。
2. `lower_phy_baseband_processor` 的相位对齐从“slot 块”推广到“能整除 slot 的块”：
   - 保持 slot 行为逐字不变；
   - half-slot 时丢弃相位未对齐的首块，建立半槽相位；
   - 半槽块不会切开 OFDM 符号，避免 host sample assembly；
   - 启动日志报告实际收包块大小/策略，确保腿自知。
3. 不在本阶段改动 fused lane、PUSCH 分配、调度器或默认 policy。

## 4. 验收门

P3-A 与同条件整槽基线对比：

- contract 7/8、host device crossings 0、host sample assembly 0；
- FAPI/CB/reserve 0、RF/RLF 不新增系统性问题；
- `cbs/lane` 不应被 P3-A 改变（half-slot 是 hosts receive cut，不应增加 fused lane 提交）；
- `ul_rx_wait` 的单块分布应约为整槽的一半；这本身不是收益；
- `ul_gpu_pipeline`/`ul_pipeline` p50/p99 必须看同 RF/同流量；如果只 `ul_rx_wait` 降而
  端到端不变，结论是“等待被前移到 still-整槽的 PUSCH 收尾”，不进入交付；
- DL 时序、gaps、收包连续性和池计数不变；
- 任何异常都回退 `OCUDU_UL_RX_HALF_SLOT=0`。

## 4.1 P3-A 实现状态（2027-01-02）

已实现诊断臂，默认关闭：

- `OCUDU_UL_RX_HALF_SLOT=1` 在 `ru_sdr_config_translator` 中选择 `half_slot`；
- `lower_phy_baseband_processor` 的相位对齐从 slot 推广到 slot/half-slot 块，
  不改变 slot 默认路径；
- 启动 stderr 打出 `[ul_rx_policy] receive block=... (half-slot=yes|no)`；
- macOS 构建通过、`lower_phy_test` 通过、全量 CTest 13,747/13,747 通过；
- 真实 UE 的 A-B-A 飞行尚未执行，见 `wip/p3_runbook_2027-01-02.md`。

## 4.2 P3-A 实测结果（2027-01-02，作废为交付臂）

`OCUDU_UL_RX_HALF_SLOT=1` 的 A-B-A 飞行（实际只找到 A0 和 A1；A0b 未找到）得到：

| 项 | A0 slot | A1 half-slot |
|---|---:|---:|
| iperf Rx | 15.1 Mbit/s | 15.7 Mbit/s |
| 平均 SINR | 17.42 dB | 16.96 dB |
| `ul_rx_wait` p50 / p99 | 470.6 / 607.3 µs | **244.8 / 363.0 µs** |
| `ul_rx_wait_hop` p50 | 468.2 µs | 215.5 µs |
| `[ul_pipeline]` p50 / p99 | 1,344 / 1,629 µs | 1,337 / 1,623 µs |
| `[ul_gpu_pipeline]` p50 / p99 | 1,280 / 1,542 µs | 1,272 / 1,536 µs |
| `host sample assembly` | 0 copied | **684,441 / 9,582,174 copied（FAILED）** |
| contract | MET 7/8 | **NOT MET（1 of 7 failed）** |
| stale | 2 | 0 |

结论：

- half-slot 确实把单块 `ul_rx_wait` 从约 470 µs 降到约 245 µs；
- 但端到端 `ul_pipeline` p50 只从 1,344 降到 1,337 µs（约 7 µs），p99 只从 1,629
  降到 1,623 µs；**不是 470 µs 的端到端收益**；
- 更关键的是 contract 失败：固定半槽块并不落在 OFDM 符号边界，9,582,174 个符号中有
  684,441 个被跨块切开，必须由 host 拼装；这违反了当前 gpu mode 的零拷贝契约；
- 因此 **P3-A 的固定 half-slot 不能作为交付路径**，不能仅凭 `ul_rx_wait` 下降就启用。

这次结果也验证了 P3 设计文档第 0 节的判断：PUSCH 仍等最后一个符号；收包粒度减半
只会减少前端暴露时间，不能把“等待样点”的 470 µs 直接转换成端到端收益。

## 5. 飞行顺序

1. 干净整槽基线（当前默认）；
2. `OCUDU_UL_RX_HALF_SLOT=1` 同 UE/RF/负载；
3. 若 half-slot 有端到端收益，再讨论 P3-B symbol-level；若无，P3 到此收口并把
   `ul_rx_wait` 记为“整槽调度约束，不是独立可拿掉的延迟”。

不作默认承诺；不以 `ul_rx_wait` 单项下降冒充端到端收益。
