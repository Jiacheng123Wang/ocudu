# 上游 main 试合并后的后续项：分支与执行计划

- 日期：2026-12-29
- 当前工作分支：`apple-silicon`（2026-12-30 已完成 fast-forward；post-FF 修复也在该分支）
- 试合并检查点：`sync/main-20261229`，当前指向 `5cf9488e01`
- 合并前备份：`backup/apple-silicon-pre-main-20261229`（`d3ae697288`）
- `sync/main-20261229-followups`：停在 fast-forward 前的 `69461a8881`；post-FF 修复只在 `apple-silicon`
- 最近更新：2026-12-30 晚
- 当前进度：**fast-forward 已完成，工作区在 `apple-silicon`。WP1b 残余 probe 已由 fast-forward 后第 14/15 轮真实 UE 验证闭合；CE host-scalar 已在 `47e5ff0b42` 修复，无射频 gpu test-mode 和第 15 轮真实 UE 均确认 `host device data crossings = 0`、contract MET；`47e5ff0b42` 后 macOS/Ubuntu 全量测试通过。Gate B 可清理的许可证/REUSE 项已由 `b384b2dac8` 完成；剩余只有 26 个按维护者决定不补许可证的 doc_chinese 资产。CRC-KO/延迟是性能项，按用户要求持续优化，不作为功能 pending。**
- WP1 实现记录：[`upstream_main_merge_wp1_report_2026-12-29.md`](upstream_main_merge_wp1_report_2026-12-29.md)
- WP2 实现记录：[`upstream_main_merge_wp2_report_2026-12-29.md`](upstream_main_merge_wp2_report_2026-12-29.md)
- WP4 验收记录：[`upstream_main_merge_wp4_report_2026-12-30.md`](upstream_main_merge_wp4_report_2026-12-30.md)
- 合并总结 Summary（memo）：[`upstream_main_merge_summary_2026-12-30.md`](upstream_main_merge_summary_2026-12-30.md)
- 手动运行手册：[`gnb_phy_pipeline_modes_runbook_2026-12-30.md`](gnb_phy_pipeline_modes_runbook_2026-12-30.md)
- 真实 UE 测试结果记录：[`real_ue_mode_test_results_2026-12-30.md`](real_ue_mode_test_results_2026-12-30.md)
- WP3 清理记录：[`upstream_main_merge_wp3_report_2026-12-30.md`](upstream_main_merge_wp3_report_2026-12-30.md)
- 本次移入本文档所在目录的文档：
  - [`upstream_main_merge_plan_2026-12-24.md`](upstream_main_merge_plan_2026-12-24.md)
  - [`upstream_main_merge_result_2026-12-29.md`](upstream_main_merge_result_2026-12-29.md)

## 0. fast-forward 执行与 post-FF 状态（2026-12-30）

**已执行**：在 macOS 与 Ubuntu 全量测试通过后，`apple-silicon` 已 fast-forward 到 follow-up 的
`69461a8881`，随后切换回 `apple-silicon`。`origin/apple-silicon` 当时更新到 `69461a8881`。
未 force-push。`sync/main-20261229-followups` 停在 `69461a8881`；post-FF 的新修复只提交在
`apple-silicon` 上。

**post-FF 已完成**：

- **WP1b 残余 probe**：`[ul_rx_wait_hop]` 仍受 `slot wait registry` 跨 SFN 回绕淘汰影响的问题由
  `15482136f9` 修复并加入回归测试。fast-forward 后第 14 轮真实 UE（`69461a8881`）：
  `[ul_rx_wait_hop] samples=9073` = `[ul_gpu_pipeline] samples=9072 + stale=1`，
  `[ul_gpu_lane] lanes=9105`；第 15 轮（`47e5ff0b42`）：`[ul_rx_wait_hop] samples=8497` =
  `[ul_gpu_pipeline] samples=8494 + stale=3`，`[ul_gpu_lane] lanes=8604`。计数闭合，该 pending
  关闭。
- **CE host-scalar crossings**：`47e5ff0b42` 给 CE factory 增加 host-consumer 需求开关；fused
  lane 设为 false，AI arm/CPU-equalizer 路径保持 true，`OCUDU_CE_HOST_SCALARS` 保留显式 A/B
  覆盖。无射频 gpu test-mode 和第 15 轮真实 UE 均显示 `host device data crossings: 0 reads,
  0 writes`、`contract MET (7 of 8 checks applicable)`；`cpu_gpu` CE-Metal/CPU-equalizer 路径仍
  保留 3.00 reads/hop，`OCUDU_CE_HOST_SCALARS=1` 也恢复 3.00 reads/hop。第 15 轮 ping 丢包
  0.0274%、平均 RTT 57.150 ms，PUSCH 8,283/8,604 CRC-OK。该 pending 关闭。
- **全量测试**：`47e5ff0b42` 后 macOS 注册 13,762 项、16 项 DISABLED，实际执行 13,746 项全部
  通过（609.74 s）；Ubuntu 13,708/13,708 通过（676.57 s）。证据在
  `doc_chinese/work_tmp/full_tests_20261230_ce_host_scalar_fix/`。
- **真实 UE 验证（post-FF）**：第 14/15 轮 gpu 原始日志、ping 与 shutdown 摘要已收录在
  [`real_ue_mode_test_results_2026-12-30.md`](real_ue_mode_test_results_2026-12-30.md) §2.14；
  日志目录分别为 `doc_chinese/work_tmp/real_ue_20261230_gpu_post_ff/` 和
  `doc_chinese/work_tmp/real_ue_20261230_gpu_ce_fixed/`。
- **DIFI loopback test 稳定性（post-FF, test-only）**：后续完整 macOS 测试中
  `radio_difi_rx_stream_loopback_test` 的 `RxReassembly.StraddlingPacketTailIsCarriedOver` 因 raw UDP
  fragment 缺少 loopback 投递等待而在 CPU 负载下失败；测试修复 `6e7f8d5133` 之后，macOS 完整 CTest
  13,746/13,746 通过（545.86 s），Ubuntu 同一 target 27/27 通过。证据在
  `doc_chinese/work_tmp/full_tests_20261230_difi_loopback_fix/`；不影响产品代码。

**当前 post-FF 工作项（用户 2026-12-30 决定）**：

- **性能（持续优化）**：CRC-KO 率与 GPU/CE/PUSCH 延迟作为性能项持续优化；用户明确不以 CRC-OK
  作为 fast-forward 前置，当前无确定性 CRC 解码缺陷结论。第 15 轮 gpu 基线为 `[ul_pipeline]`
  median 1331 us / p99 1609 us、`[ul_rx_wait]` mean 493 us、`mmse_time_sum defer_wait` 750.8 us，
  作为后续 A/B 的起点。
- **AI reception 统计（已按用户口径关闭）**：`npu` 默认 PURE（`OCUDU_DEPTH3_FALLBACK=none`），策略性
  拒收也默认关闭（`OCUDU_DEPTH3_DOMAIN_GATE=none`、`OCUDU_DEPTH3_MIN_PRB=1`、
  `depth3_startup_grace_s=0`）。正常 reception 一律由 AI 计算；剩余只有缺模型、输入平面无法组装、
  Core ML forward 失败等物理失败，PURE 下这些会直接体现为 CRC-KO。性能验收使用最终 CRC-KO
  （及 ping/延迟），不要求 AI 覆盖率/拒绝率统计；现有内存 counters 仅作为可选诊断，不再作为
  pending。
- **Gate B**：可清理项已关闭（`b384b2dac8`）；REUSE lint 只剩 25 个第三方参考 PDF + 1 个 WIP
  `burn` 仍按决定不补许可证。若要 REUSE 完全绿，需要另行决定移除这些资产、逐个确认第三方许可
  或补充许可元数据；无需再往 `sync/main-20261229-followups` 回溯。

**结论**：功能/契约/全量测试 gates 均通过；CE host-scalar 与 WP1b 两个 post-FF pending 已关闭。
剩余只有上述非阻断观察/清理项。当前工作分支保持 `apple-silicon`。

## 1. 分支模型

| 分支 | 作用 | 是否推送 |
|---|---|---|
| `apple-silicon` | 当前工作分支；已 fast-forward，并含 post-FF 的 CE host-scalar 修复 | 已包含 `69461a8881`；post-FF 修复与文档更新后按需推送 |
| `sync/main-20261229` | 试合并检查点，包含 merge commit、适配提交和本工作目录文档 | 可选：作为远端备份单独推送 |
| `sync/main-20261229-followups` | fast-forward 前的工作分支；停在 `69461a8881` | 可选：阶段性备份 |
| `backup/apple-silicon-pre-main-20261229` | 合并前回退点 | 保留 |

如果某个工作包需要并行开发或单独评审，可以从 `sync/main-20261229-followups` 再切短生命周期分支，
完成后用 merge commit 合并回 follow-up 分支，最后让 `apple-silicon` fast-forward 到 follow-up 分支。
默认不强制拆分支：8 项按工作包提交即可。

最终回切命令（等所有 gate 通过后执行）：

```bash
git switch apple-silicon
git merge --ff-only sync/main-20261229-followups
# 在 apple-silicon 上再做一次完整构建/测试
git push origin apple-silicon
```

不要使用 force-push。`sync/main-20261229` 和 backup 分支可以保留到确认远端 `apple-silicon` 正常后再清理。

## 2. 8 个后续项与工作包

8 项来自结果文档第 5 节，按依赖关系合并为四个工作包。

### 执行进度（2026-12-30）

| 工作包 | 状态 | 记录 |
|---|---|---|
| WP1 | 核心完成；WP1b 接收侧 probe/lane_grid/td_capture/continuity 已补并经第 13 轮真实 UE 验证，slot wait map bug 已修 | 提交 `88c5f9823e`、`eb5a1def19`、`75710a50bd`、`a95fafd42d`、`15482136f9`；[WP1 报告](upstream_main_merge_wp1_report_2026-12-29.md) |
| WP2 | 完成 | 提交 `5e32e421e5`、测试修复 `f87edc3b35`；[WP2 报告](upstream_main_merge_wp2_report_2026-12-29.md) |
| WP4 | **完成（post-FF 修复已验收）** | WP4 的 11 轮功能测试+第12/13轮复验完成；fast-forward 后第14/15轮 gpu 真实 UE 验证 WP1b 与 CE host-scalar；`47e5ff0b42` 后 macOS/Ubuntu 全量测试通过；CRC/KO 与延迟观测留作 post-FF 关注项 |
| WP3 | 完成（按维护者决定） | 文本许可证 `7a30376f1a`、格式 `976703ba00`；93 个 lib 生成资产 sidecar `47c8d6b9c2`；26 个 doc_chinese 第三方/WIP 资产按决定不补且从 annotate 排除；macOS/Ubuntu 全量测试通过；CFO probe 保留；[WP3 报告](upstream_main_merge_wp3_report_2026-12-30.md) |

### WP1：lower PHY 自定义运行时移植（第 1、3、5、7 项）

这是最大、风险最高的一项，也是必须先完成的核心项。

- **目标**：在上游新 lower PHY 的 buffer 所有权、stop 模型和 puxch 并发模型之上，恢复 Apple 的
  fused lane、page-aligned receive buffer、Apple probe/统计，以及 Metal/device-grid 路径。
- **优先做法**：保留上游的 buffer 所有权和 stop 模型，把 Apple 的 fused-lane 调度、probe、
  device-grid 写入挂点移植到上游的 puxch/uplink processor 上；不要另外引入第二套线程/生命周期模型。
- **重点文件**：对照 backup 分支和当前分支检查
  `lib/phy/lower/lower_phy_baseband_processor.{h,cpp}`、
  `lib/phy/lower/processors/uplink/uplink_processor_impl.{h,cpp}`、
  `lib/phy/lower/processors/uplink/puxch/puxch_processor_impl.{h,cpp}`、
  `include/ocudu/phy/lower/processors/uplink/...`、`lib/ru/sdr/...`。
- **device-grid 顶层接通（第 3 项）**：当前 `lower_phy_factory.cpp` 构造
  `uplink_processor_configuration` 时没有传入 `lower_phy_configuration::device_resource_grid`，
  `device_grid_write` 实际为 false。需要重新打通 `lower_phy_configuration -> uplink_processor_configuration
  -> puxch_processor_configuration`，并确认 Apple 自定义 OFDM 解调器的 device-write 路径确实执行。
- **DFT TX/RX 选择（第 7 项）**：确认 `dft_processor_type=metal` 时 TX 是否也应走 Metal DFT。
  Apple 原 lower PHY 是 RX 用 Metal、TX 保持 CPU；如果需要恢复，要在 lower PHY factory 层拆开
  TX/RX 的 DFT factory 选择。
- **测试恢复（第 5 项）**：恢复 Apple 原来被拿掉的 lower PHY 测试（fused-lane/assembly、CFO 属性测试等），
  并更新因上游接口变化而需要调整的 fixture；不再用平台跳过掩盖实现缺失。
- **验收**：macOS/Ubuntu 全量构建通过；lower PHY 相关测试通过；默认配置与 Apple 配置都能构建；
  lower PHY/DFT/OFDM 路径做性能对比，确认没有不可接受的回退。

#### WP1 实现状态与 WP1b 非阻塞遗留（2026-12-30）

**核心已完成：**

- 标准 `baseband_gateway_buffer_dynamic` 改为页对齐存储，保留上游 `baseband_gateway_buffer_ptr` /
  pool 所有权接口。
- PUxCH fused-lane pipeline：Metal OFDM demodulator 走 `submit_symbol()` / `finish_symbol()`；
  CPU 路径保留上游按端口异步任务。
- 完整位于 receive buffer 内的符号保持 in-place，不再为 page alignment 强制每符号复制；只有跨块或
  CFO 需要时才在页对齐临时缓冲区装配。
- `device_resource_grid` 已贯通 `lower_phy_configuration -> uplink_processor_configuration ->
  puxch_processor_configuration -> ofdm_demodulator_configuration`。
- 恢复 RX Metal / TX CPU 的 DFT 拆分；CPU RX 使用 `ofdm_demodulator_pool`，Metal RX 共用一个基础
  OFDM demodulator。
- 恢复 host sample statistics、pipeline-contract checks 和 PUxCH `record_t2f_end()` probe；新增
  页对齐 buffer、PUxCH pipeline、in-place symbol 和 lower PHY 测试用例。

**与最初 WP1 描述的差异：**

- Metal fused lane 在 slot 最后一个符号后 drain 当前 pipeline；上游按端口的异步并发只在 CPU 路径保留。
  因此 Metal 路径不提供跨 slot 的 pipeline 重叠。
- 一个 PUxCH processor 共用一个 OFDM demodulator（与 Apple 原 lower PHY 的资源意图一致），不为
  4 个并发 slot 对象各分配一套 Metal pipeline。
- 没有重新引入 Apple 的 `acquire_symbol_buffer` 接口：上游 view 所有权 + uplink processor 的
  页对齐临时缓冲池承担符号装配。

**WP1b 接收侧 probe/lane_grid/`td_capture`：2026-12-30 已补（`75710a50bd`）。**

- 恢复 lower PHY 接收侧 `ul_pipeline_probe` 系列：`record_start`（在 `receive()` 前，含接收等待）、
  `record_thread_cpu_boundary`、`record_rx_wait`、`record_slot_samples_complete` 和
  `record_slot_rx_wait`。相位建立阶段的未对齐块会跳过 `record_start`，避免形成无完成的起点。
- 恢复 `compat::lane_grid` 接收侧 feed，并在 gNB 的 P0 报告注册中加入 `lane_grid_report`。
- 恢复 `OCUDU_UL_DUMP_TD` 的 `td_capture`。
- 同时修复 `pusch_decoder::configuration.slot` 未赋值的问题；此前 LDPC 起点固定记录成 slot 0，
  导致 `[ul_ldpc_decode]` 和依赖 phase-segment 的序列无法与实际 slot 配对。
- `a95fafd42d` 恢复 `ul_rx_stats`/`[ul_rx_timing]` 和 `radio sample continuity` contract 检查，
  覆盖正常与 discard receive 路径；contract 检查总数从 6 增至 7。
- 无射频 `realtime_loopback` + test-mode 验证（`a95fafd42d`）：`[ul_rx_wait] samples=17014`、
  `[ul_rx_wait_hop] samples=5093`、`[ul_rx] blocks=17026 gaps=0`、`radio sample continuity -> OK`、
  `contract MET (4 of 7 applicable)`；`OCUDU_UL_LANE_GRID=1` 时 `[lane_grid]` 报告已输出、
  `OCUDU_UL_DUMP_TD` 已生成 `_td.txt/_td.bin`。该 test-mode 的 PUSCH 全部 `crc=KO`，因此
  `[ul_pipeline]` 仍无 CRC-OK 样本；随后已用真实 UE 在第 13 轮验证（见下）。
- 第 13 轮真实 UE（`a95fafd42d`）：`[ul_pipeline] samples=7374`、`[ul_ldpc_decode] samples=7326`、
  phase 三段各 7,326、`[ul_rx_wait] samples=340160`、`[ul_rx_wait_hop] samples=4777`、
  `[ul_rx] blocks=340183 gaps=0`、`radio sample continuity -> OK`、`contract MET (4 of 7
  applicable)`；`host sample assembly` 4,762,534/4,762,534。原始日志及终端摘要在
  `doc_chinese/work_tmp/real_ue_20261230_cpu_probe_restore/`。残余计数差异需后续核对。
- `[ul_rx_wait_hop]` 的 map bug 已由 `15482136f9` 修复并有回归测试；fast-forward 后第 14/15 轮
  真实 UE 已验证计数闭合（`[ul_rx_wait_hop]` = `[ul_gpu_pipeline]` 含 stale、并与 lane/解码起点
  一致）。LDPC/phase 少 48 条是 HARQ 跳过解码的预期路径；`[ul_rx]` 与 `[ul_rx_wait]` 的尾部快照
  差异属 shutdown 时序。`metrics_enabled`/baseband metrics 属于 upstream main 移除并迁移到 radio
  metric decorator 的配置，不是遗漏；备份 lower PHY 测试文件由等价测试覆盖。
- 已验证：`lower_phy_test`、`puxch_processor_test`、`ul_pipeline_probe_test`、
  `pusch_decoder_unittest`、`pusch_processor_unittest`（20/20）；probe-on 与 probe-off 的 gNB
  构建均通过。
- `host sample assembly` 的根因已确定为接收流 slot 相位，并已用 `a3a82b86df` 修复、在第 12 轮
  真实 UE 通过（ISS-01 已关闭），与这些 probe 无关。


### WP2：radio `no_data` 语义对齐（第 2 项）

> **状态（2026-12-30）：已完成。** 实现记录见
> [`upstream_main_merge_wp2_report_2026-12-29.md`](upstream_main_merge_wp2_report_2026-12-29.md)。

- **问题**：Apple 的 UHD/radio stream 会通过 `baseband_gateway_receiver::metadata.error` 报告
  `no_data`，上游新 lower PHY 的接收路径没有消费这个字段。ZMQ 在本次合并中已恢复无界等待，但 UHD 路径
  仍可能把未收到的块当作全零样本。
- **处理方式**：在 WP1 的接收路径里恢复对 `metadata.error` 的处理，丢弃无数据块；或者认为上游不采用该
  语义，统一收敛 radio stream。推荐前者，因为它保留了 Apple 分支已有的 block-drop 契约。
- **验收**：UHD/radio 相关测试和 lower PHY 测试覆盖 `no_data` 行为；不把丢失块传给处理链。

### WP3：清理项（第 4、6 项）

> **状态（2026-12-30）：完成（按维护者决定）。** host stats 已消费
> `get_cfo_hz()` / `get_nof_scheduled_commands()`，第 4 项保留；许可证头提交 `7a30376f1a`、格式提交
> `976703ba00`，文本头检查与格式检查通过；93 个位于 `lib/` 的已定型生成资产补了 sidecar
> （`47c8d6b9c2`）；25 个第三方参考 PDF 和 1 个 doc_chinese WIP `burn` 按决定不补 OCUDU 许可证，
> 并已从 annotate 排除。post-FF 的 `b384b2dac8` 关闭了 3 个 OAIUE `LicenseRef-CSSL-1.0`
> 配置、2 个 Markdown 非法 SPDX 表达式和 33 个 CoreML analytics sidecar；REUSE lint 只剩上述
> 26 个按决定不补许可证的 doc_chinese 资产。详见
> [WP3 报告](upstream_main_merge_wp3_report_2026-12-30.md) §6。

- **baseband CFO 探针（第 4 项）**：决定保留还是收起 `get_cfo_hz()`、
  `get_nof_scheduled_commands()`、`applies_compensation()`/`has_cfo()` 这套 Apple 探针。若 WP1 恢复了
  使用这些数值的 lower PHY probe 报告，则保留；否则删掉死字段，避免后续再混淆。
- **许可证头和格式（第 6 项）**：main 的 6122 文件许可证迁移已经合入，但 Apple 新增且未被 main 触碰的
  文件仍需要核对新的 `OCUDU contributors` 头；同时做 `git diff --check` 和 `clang-format` 检查。
  建议把格式/许可证更新作为一个独立提交，避免和 WP1 的功能改动混在一起。
- **验收**：头检查通过；相关文件格式检查通过；没有因为清理引入功能变更。

### WP4：最终验收（第 8 项）

> **状态（2026-12-30 晚）：WP4 功能验收完成，fast-forward 已执行。** 默认 CPU-only 配置构建、
> CLI 冒烟、祖先/差异检查、离线 Metal/DFT/OFDM 基准和 Metal lower PHY 的 loopback gNB 冒烟已完成；
> WP4 发现的 MMSE RSRP 零拷贝 wrap 问题已修复（`418df343a2`）并验证；DU test-mode 合成 PUSCH
> 流量腿已跑（26,140 PUSCH hops、1,220,422 symbols、Metal DFT 52,297 transforms/365,988 radio
> inputs、0 wrap failures），但 CRC 全为 KO，CE host scalar 的已知 7/8 契约已由 `47e5ff0b42`
> 修复；`expert_phy` 的模式帮助/合法组合已在 `e8fd0a0289` 修正。真实 UE 的 13 轮功能测试、
> 第 12/13 轮复验以及 fast-forward 后第 14/15 轮 gpu 复验均已完成；`host sample assembly`、
> 接收侧 probe/continuity、WP1b wait-hop 计数和 CE host-scalar 均已由真实 UE 验证；`47e5ff0b42`
> 后的 macOS/Ubuntu 全量测试通过。CRC-KO/延迟继续作为 post-FF 观察项。结果见
> [`real_ue_mode_test_results_2026-12-30.md`](real_ue_mode_test_results_2026-12-30.md) §2/§7，
> 以及 [`upstream_main_merge_wp4_report_2026-12-30.md`](upstream_main_merge_wp4_report_2026-12-30.md)。

- **macOS 默认配置**：按上游默认选项（Apple Metal/Probe 等特性关闭）新建一个构建目录并构建，
  确认 Apple 宏没有掩盖问题；再保留现有 Apple 配置做一轮构建。
- **CLI 冒烟**：`./build/apps/gnb/gnb --help` 检查 `--dft_factory`、`--pusch_dft_type`、
  `--phy_pipeline`、`--device_resource_grid` 同时存在，非法组合被拒绝，描述符合 main 风格。
- **全量测试**：macOS 与 Ubuntu 都重跑完整构建和 CTest。截至 WP2 的基线是：
  - macOS：13745 tests，0 failed；
  - Ubuntu：13708 tests，0 failed。
  **代码 `a95fafd42d`（源码快照 `2f73a9d3b0`）已通过**：macOS 13,745 tests, 0 failed（719.08 s）；
  Ubuntu 13,708 tests, 0 failed（669.66 s）。`15482136f9`（slot wait map fix）后全量构建/CTest
  也已通过：macOS **13,746 tests, 0 failed**（642.71 s，含新增回归测试）；Ubuntu **13,708 tests,
  0 failed**（674.78 s），证据在 `doc_chinese/work_tmp/full_tests_20261230_slot_wait_fix/`。
  `47e5ff0b42`（CE host-scalar gpu fix）后再次全量通过：macOS CTest 注册 13,762 项（16 项
  DISABLED，实际执行 13,746 项全部通过，609.74 s）；Ubuntu 13,708/13,708（676.57 s）。证据在
  `doc_chinese/work_tmp/full_tests_20261230_ce_host_scalar_fix/`。
- **性能回归**：对比合并前 apple-silicon 的 lower PHY/DFT/OFDM 路径，重点看 lower PHY 并发模型、
  fused lane、DFT 后端和 Metal/CPU 分配是否变化；用 `doc_chinese/phy_latency`、
  `llr_ai_detection` 等现有基准/门限。
- **祖先关系/差异审查**：`git merge-base --is-ancestor main HEAD` 为真，
  `git rev-list --left-right --count HEAD...main` 右侧为 0；抽查 `git diff main..HEAD`，确认没有丢失
  Apple 语义。

## 3. 执行结果与 post-FF 后续

1. **WP1**：核心完成（`88c5f9823e`、`eb5a1def19`）；WP1b 接收侧 probe/lane_grid/`td_capture`/
   continuity 已补（`75710a50bd`、`a95fafd42d`）并经第 13 轮真实 UE 验证；wait-hop map bug 修复
   （`15482136f9`）已由第 14/15 轮真实 UE 验证闭合。
2. **WP2**：完成（`5e32e421e5`、测试修复 `f87edc3b35`）。
3. **WP4**：功能验收与 post-FF 复验完成；CE host-scalar 修复 `47e5ff0b42` 已由无射频 test-mode
   和第 15 轮真实 UE 验证（`host device data crossings` 由 3.00 reads/hop 变为 0，contract MET）。
   `47e5ff0b42` 后 macOS/Ubuntu 全量测试通过。
4. **WP3 / Gate B**：主体完成（`7a30376f1a`、`976703ba00`、`47c8d6b9c2`）；CFO 探针保留；文本
   许可证/格式通过。`b384b2dac8` 已补 CSSL v1.0 文本、OAIUE 版权、Markdown 非法 SPDX ignore
   标记和 33 个 CoreML analytics sidecar；REUSE lint 无缺许可证、无非法表达式，只剩 26 个按
   决定不补许可证的 doc_chinese 参考资产（25 PDF + WIP `burn`）。
5. **fast-forward**：已执行；当前工作区在 `apple-silicon`。

**post-FF 继续关注**：CRC-KO 率与 GPU/CE/PUSCH 延迟按性能项持续优化；完整 stdout/stderr 留存。
AI reception 覆盖率统计不作为性能项，性能比较以最终 CRC-KO 为准。Gate B 可清理项已完成（`b384b2dac8`）；只剩 26 个
按既定决定不补许可证的 doc_chinese 参考资产，需另行决策才能让 REUSE lint 完全绿。用户已明确：
CRC-OK/延迟不作为 fast-forward 前置条件，CE host-scalar 与 WP1b 两个功能 pending 已关闭。

## 4. 回退与应急

- 合并前回退点为 `backup/apple-silicon-pre-main-20261229`（`d3ae697288`）；`sync/main-20261229`
  检查点保留。常规后续工作不再回到这些分支。
- `apple-silicon` 已 fast-forward 到包含 merge checkpoint 和全部功能修复的提交，不做 force-push。
- 后续若需 revert，优先在 `apple-silicon` 上做增量 fix/revert，避免改写共享历史。

## 5. 结束状态

- `apple-silicon` 包含 merge checkpoint、WP1/WP2/WP3 修订以及 post-FF 的 CE host-scalar 修复；
- 当前工作区在 `apple-silicon`；
- 后续日常工作从 `apple-silicon` 继续；
- `sync/main-20261229`、`sync/main-20261229-followups` 和 backup 分支保留作历史/回退用途。
