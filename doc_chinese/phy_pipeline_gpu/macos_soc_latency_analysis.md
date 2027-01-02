# macOS 的 CPU/GPU/NPU SoC 架构与 470 µs 收包等待分析（2027-01-02）

> 结论先行：**470 µs 不是 CPU/GPU/NPU 的计算时间，而是等待整槽未来样点到达。
> SoC 内没有哪个引擎能提前得到样点；能做的只有改变收包/空口边界，或让计算与收包重叠。
> 不能把 470 µs 直接当成可以靠算力优化拿掉的延迟。**

> **更正（2027-01-02）：** ANE 不是 LLR 之后的模型。GPU 和 ANE 是两条并列的候选接收
> 路径：两者都接收 CPU DFT 产生的 T-F 网格，输出 LLR，完成 CE/EQ/Demod；一条 PUSCH
> 选择其中一条。LDPC/CRC 才在 LLR 之后。

## 0. 证据

P3-A 的 A/B：

| 项 | 整槽 A0 | 固定 half-slot A1 |
|---|---:|---:|
| `ul_rx_wait` p50 | 470.6 µs | **244.8 µs** |
| `ul_pipeline` p50 | 1,344 µs | **1,337 µs** |
| `ul_pipeline` p99 | 1,629 µs | **1,623 µs** |
| `host sample assembly` | 0 copied | **684,441 / 9,582,174 copied，FAILED** |

把收包块减半，等待统计确实减半，但端到端只动约 7 µs，并且固定半槽切开了 OFDM
符号，contract 失败。这说明：**等待是样点相位/调度边界，不是算力；把块切细只能改变
“在哪等”，不能自动把上层的最后一个符号依赖提前。**

## 1. 470 µs 的来源与绝对下界

当前 30 kHz、500 µs 槽、整槽收包：

```text
receive() 开始
  └── 等本槽最后一个样点          ~470 µs（当前 ul_rx_wait）
        └── 之后才能完成 PUSCH 收尾（最后一个符号/最后 DMRS）
```

PUSCH 的 LLR 需要本槽最后一个数据符号；若使用 51 PRB 的全槽分配，最后一个样点在
t≈500 µs 才存在。任何 CPU/GPU/NPU 都不能在 t<500 µs 计算出该样点的 LLR。因此：

- **470 µs 的等待本身不可能靠 SoC 算力消除**；
- 即使把接收、CE、EQ、demap、LDPC 全部流水化，绝对下界也仍是
  `最后一个样点到达 + 最后一个符号的处理 + LDPC/CRC`；
- 目前 PUSCH 的 DMRS 通常覆盖槽内较晚符号（目标配置的最后一个 DMRS 在槽后段），
  在最后一个 DMRS 之前，完整的信道估计/均衡不能定稿；这进一步限制了可提前的算力。

### 1.1 GPU 与 ANE 是并列的两条接收路径

```text
CPU host DFT（共享）
  └── T-F resource grid
        ├── GPU fused Metal: CE → EQ → Demod → LLR
        └── ANE depth-3:     full T-F grid → network → LLR
                  └── LLR → CPU LDPC/CRC（两条路径共用）
```

关键性质：

- **CPU 前端（host DFT）是共享的**：换 GPU 或 ANE 不改变前端和 470 µs 的等待；
- **GPU 路径**：CE 需要最后 DMRS；在 `dmrs_add_pos=1` 下，最后 DMRS 在 symbol 11，
  CE 不能早于约 429 µs；之后只剩约 71 µs 的样点到达窗口可以重叠；
- **ANE 路径**：当前 depth-3 网络输入是 `[612, 14, 12]` 的全槽 T-F 平面（14 个符号），
  不是“收到最后 DMRS”就够；完整网络需要整槽网格，**必须等最后一个样点**才能开始。
  `prepare()` 的 DMRS-only 提前测量只是给 gate/慢测量用，不产生网络的 LLR；
- 因此 ANE 路径在前端之后的开始时间比 GPU 路径更晚；它不能用来缩小当前 470 µs 的
  收包等待；模型服务时间本身约 1.5 ms（c24）或更大（c64）；
- **GPU 和 ANE 是二选一的候选路径，不是同一 PUSCH 上同时使用的两个并行加速器。**

这也是 old `phy_latency` 工作流中“符号级收包 + CPU DFT”只多省数十 µs、而不是
数百 µs 的原因；P3-A 的 7 µs 与这个结论一致。

## 2. SoC 引擎各自能做什么

| 资源 | 优点 | 对 470 µs 等待的作用 | 不能做什么 |
|---|---|---|---|
| CPU P-core / E-core | 低延迟单线程、NEON/vDSP、控制面、USB/UHD 线程 | 接收线程、控制、早期符号处理；可让 CPU 与 GPU/NPU 分工 | 不能制造未来样点；macOS 不是硬实时 |
| GPU（Metal） | 高吞吐、UMA 零拷贝、适合 CE/EQ/demap 批处理 | 可处理早到符号或上一槽；GPU 当前 fused lane 设备窗口约 445 µs | 不能在最后一个样点前得到完整 LLR；command buffer 调度非硬实时 |
| ANE/NPU | 高能效、适合 depth-3 神经模型 | GPU 的并列替代接收路径：输入 CPU DFT 网格，输出 LLR；当前输入为完整 14 符号平面 | 必须等整槽网格；模型服务约 1.5ms（c24）/更大（c64）；不能提前得到样点，也不能与同一 PUSCH 的 GPU 同时并行 |
| 统一内存 UMA | CPU/GPU/ANE 共享；可零拷贝 | 消除 host-device 拷贝、减少缓存一致性成本；当前 contract 已经 0 crossing | 不改变 USB/采样时钟，不缩短样点等待 |
| USB3/UHD/B210 | 通用、已部署 | 可通过 UHD ring/frame 调 jitter/tail；不能改变采样时刻 | 不能比未来样点更早交付；PCIe/外部 FPGA 可降低 transport tail |
| macOS 调度/QoS | 线程优先级、P/E 核、电源管理 | 降低 p99、避免 E-core 迁移/调度噪声；对 p50 无实质作用 | 没有硬实时 GPU/ANE 保证；WP4 已证明 thread priority 不能解决模型吞吐 |
| 空口/SCS/调度 | 更高 SCS 或 mini-slot 可缩短槽；FDD 可改变负载结构 | 直接改变等待边界；但需要更多算力/带宽/终端支持 | FDD 改变 UL 满载率，不会消除每槽的 wait；更高 SCS 增加槽率/处理压力 |

## 3. 真正可能缩小端到端时延的方向

### A. 符号级/部分槽收包 + 上层 PUSCH 流式处理（唯一有结构潜力的方向）

必须同时做两件事，缺一不可：

1. **收包按“完整符号”而不是固定样本半槽**：需要 CP-aware 的动态 block size/phase，
   或旧的 `locate_symbols` 类接口；fixed half-slot 已证明会切符号并触发 host copy；
2. **上层 PUSCH 在符号到达时就开始 CE/EQ/demap**，不等 `end_symbol_index` 才启动；
   LDPC 仍需最后符号后的 LLR，但 CE/均衡和数据符号处理可以先做。

SoC 架构上对应的执行方式：

- **CPU P-core 收包/UHD 线程**：只做控制、时间戳和调度；
- **GPU persistent kernel 或符号 ring**：GPU 消费已到达符号，避免“一槽一个 command
  buffer + host wait”的平台窗口；
- **CPU/GPU 协作**：CE 权重/相关矩阵可在 CPU P-core 或 GPU 上并行；LDPC 仍在 CPU
  （当前 LDPC 不在 fused lane）；GPU 与 ANE 是替代路径，不是同一 PUSCH 的并发组合。
- **ANE**：与 GPU 并列的候选接收路径，直接以 CPU DFT 的 T-F 网格为输入并输出 LLR；
  它的 depth-3 网络需要完整 14 符号网格，不能像 GPU CE 那样在最后 DMRS 后开始；
  DMRS-only `prepare()` 只做慢测量，不产生网络 LLR。

收益上限受最后一个 DMRS/最后一个数据符号约束：如果最后 DMRS 在槽后段，只有在最后
DMRS 到达后才可定稿完整 CE；最后一个数据符号到达后仍需最终 LLR/LDPC。因此这条路线
可能把部分 445 µs 的 fused lane/CPU 工作藏到收包等待里，**但不能把 470 µs 全部拿掉**。
需要 P3-B（符号级收包）和 P3-C（上层提前处理）的联合设计和实测，不能通过调 GPU kernel
或增加 ANE 实现。**ANE 路径要求整槽平面，不能从这 71 µs（或 470 µs）的提前窗口中获益。**

### B. 跨槽/多 UE 的异构流水（隐藏等待，不改变单跳下界）

- CPU 收下一槽的样点，GPU 或 ANE 处理上一槽（按所选接收路径）；
- GPU 与 ANE 是二选一路径，不是同一 PUSCH 上的并发组合；
- 这提高吞吐/资源利用率，降低跨槽尾延迟；但**单个 PUSCH 从样点到 LLR 的等待下界不变**。

### C. CPU 核与 QoS：降低 tail，不降低 median

- 将 UHD receive / lower PHY control 线程放到 P-core，关闭 E-core 迁移，设置合适的
  QoS/实时意图，减少其他进程抢占；
- 当前 `ul_rx_wait` p50≈470、p99≈607，tail 约 137 µs；QoS 可能改善的是这部分和
  RF/调度尖峰；
- macOS 没有硬实时调度，GPU/ANE 也没有硬实时保证；WP4 已关闭，不能指望线程优先级
  消除 470 µs 的结构等待。

### D. 传输/电台：降低 jitter 和 transport tail

- UHD `num_recv_frames`、frame size、USB3 调度影响的是缓冲与尖峰，不是 500 µs
  槽的样点到达界线；
- PCIe/USB 专用电台、板上 FPGA 或外部加速器可降低 host transport jitter，但不能把
  最后一个 OFDM 符号的样点提前。若要让 470 µs 结构性缩小，最终还是要改收包粒度或
  空口槽长。

### E. 空口/系统参数（不是 SoC 优化，但会改变等待边界）

- 更高 SCS（60/120 kHz）缩短槽长，但槽率、GPU/CPU 每秒工作量和终端/频段约束增加；
- mini-slot/更早结束的 PUSCH 分配可缩短最后一个符号的等待，但吞吐/调度/标准支持
  需要单独评估；
- FDD 改变 UL 负载结构，**不会消除每槽的等待**，并且 2,000 PUSCH/s 会增加算力压力；
- 这些不是 macOS SoC 内部能解决的问题。

## 4. 引擎放置建议

1. **当前 fused GPU 是吞吐/offload 架构，不一定是单跳时延最优。** 历史上 CPU classic
   的 `ul_pipeline` p50 约 0.64 ms、fused GPU 约 1.3 ms；GPU 的 445 µs 平台窗口与
   command buffer/struct 成本有关。若目标只是单 UE 低时延，优先评估 CPU P-core 路径；
   GPU 用于多流/后台/offload；ANE 是另一条完整接收路径，不是后置模型。
2. **不要把 ANE 放进 500 µs 关键路径**：它需要完整 14 符号 T-F 网格，必须等整槽；
   c24 模型约 1.5 ms 服务、c64 约 6–8 ms；即使 TDD0.3 下平均可覆盖，单跳 latency
   仍高于 500 µs，而且无法提前到最后一个 DMRS。
3. **UMA/zero-copy 已经到位**，不要继续在 UMA 复制/大页/内存带宽上找 470 µs；P0/P1
   的 `host device crossings=0` 与 P1 空 kernel 证明等待不在 memory copy。
4. **GPU 的下一步不是更快 kernel**（P1 已证 445 µs 与 kernel 活无关），而是：
   - 持久化/跨符号调度，减少 command buffer/commit/wait；
   - 和 CPU receive/上层 PUSCH 的 ring/事件配合；
   - 把可提前的符号工作放到收包等待窗口里。

## 5. 预期边界

- **470 µs 是样点到达/调度边界的下界的一部分；不能靠 CPU/GPU/NPU 算力变成 0。**
- 若继续走符号级收包 + 上层流式：
  - 收包等待 measurement 可继续降低，但端到端只可能减少“最后 DMRS 前不能定稿”的
    部分和可提前的 CE/EQ/demap 工作；
  - 最后数据符号、最终 LLR、LDPC 之前的下界仍在；
  - 旧证据、P3-A 的 7 µs 都说明收益不会自动等于 470 µs。
- 若目标是把单跳 p50 压到 500 µs 以下，必须同时改空口/槽长（mini-slot、更高 SCS）
  或允许提前处理的预测/近似算法；单靠 macOS SoC 无法做到。

## 6. 建议

1. **接受 470 µs 为当前整槽 PUSCH 的结构成本**，不把它列为 CPU/GPU/NPU 性能问题；
2. 若要继续优化端到端：先做 **P3-B（符号级/CP-aware 收包，修复 host copy）+ P3-C
   （上层 PUSCH 提前处理）** 的联合设计；以 `host sample assembly=0`、contract、
   DL 时序和端到端 p50/p99 为门；不能默认启用 fixed half-slot；
3. 低风险并行项：P-core/QoS、UHD transport、CPU classic 对照；这些主要降低 tail，
   不解决结构 median；
4. GPU 与 ANE 是两条并列候选接收路径，不是 LLR 之后的前后级；两者共享 CPU DFT
   前端、都输出 LLR，后续 LDPC/CRC 才在 CPU。当前 ANE 的完整 14 符号输入使其无法
   在 470 µs 收包等待中启动网络；GPU 是唯一可能在最后 DMRS 后提前 CE 的路径。
