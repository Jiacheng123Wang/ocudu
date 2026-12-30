# 上游 main 试合并后的后续项：分支与执行计划

- 日期：2026-12-29
- 当前工作分支：`sync/main-20261229-followups`（从检查点分支创建，已切换到该分支）
- 试合并检查点：`sync/main-20261229`，当前指向 `5cf9488e01`
- 合并前备份：`backup/apple-silicon-pre-main-20261229`（`d3ae697288`）
- `apple-silicon`：仍在 `d3ae697288`；`origin/apple-silicon` 未改动
- 最近更新：2026-12-30
- 当前进度：**WP1 核心完成；WP1b 接收侧 probe/timing、lane_grid、td_capture、ul_rx_stats/continuity 已补并经第 13 轮真实 UE 验证，slot wait map bug 已修（`15482136f9`）；WP2 完成；WP3 文本许可证/格式完成（93 个 lib 生成资产已补 sidecar；26 个 doc_chinese 第三方/WIP 资产按决定不补并从 annotate 排除）；WP4 功能验收进行中（DU test-mode 合成 PUSCH 流量腿已跑；`expert_phy` 模式帮助与合法组合已修正（`e8fd0a0289`）；真实 UE 的 CPU（含显式 CPU + vDSP-off/generic）、`cpu_gpu` 空模块控制臂、DFT Metal、CE MMSE Metal、EQ/demapper Metal、LDPC Metal、全模块 Metal + grid、fused GPU、fused GPU + DFT/LDPC Metal、depth-3 AI `npu` 十一轮功能测试、第 12 轮 `host sample assembly` 修复复验及第 13 轮接收侧 probe 回归已完成，见测试记录；`host sample assembly` 与接收侧 probe/continuity 已通过真实 UE 验证；CE host-scalar 快速修复评估为不安全（按用户条件列为 fast-forward 后第一工作项）；CRC-KO/延迟异常按用户决定记录为 fast-forward 后关注项，不作为当前必须项；`15482136f9` 后最终全量测试已通过**。
- WP1 实现记录：[`upstream_main_merge_wp1_report_2026-12-29.md`](upstream_main_merge_wp1_report_2026-12-29.md)
- WP2 实现记录：[`upstream_main_merge_wp2_report_2026-12-29.md`](upstream_main_merge_wp2_report_2026-12-29.md)
- WP4 验收记录：[`upstream_main_merge_wp4_report_2026-12-30.md`](upstream_main_merge_wp4_report_2026-12-30.md)
- 手动运行手册：[`gnb_phy_pipeline_modes_runbook_2026-12-30.md`](gnb_phy_pipeline_modes_runbook_2026-12-30.md)
- 真实 UE 测试结果记录：[`real_ue_mode_test_results_2026-12-30.md`](real_ue_mode_test_results_2026-12-30.md)
- WP3 清理记录：[`upstream_main_merge_wp3_report_2026-12-30.md`](upstream_main_merge_wp3_report_2026-12-30.md)
- 本次移入本文档所在目录的文档：
  - [`upstream_main_merge_plan_2026-12-24.md`](upstream_main_merge_plan_2026-12-24.md)
  - [`upstream_main_merge_result_2026-12-29.md`](upstream_main_merge_result_2026-12-29.md)

## 0. 先回答：现在要不要 fast-forward apple-silicon？

**技术层面可以 fast-forward，但按 Gate A 还不应该。**

**技术检查（2026-12-30 审计时，work tip `6ca3609fde`；其后又增加了代码修复提交）**：`apple-silicon` 在 `d3ae697288`，是当前
follow-up 的祖先；`git rev-list --left-right --count apple-silicon...HEAD` 为 `0 1692`，
`git merge-base --is-ancestor apple-silicon HEAD` 为真。因此如果决定更新，只需
`git switch apple-silicon && git merge --ff-only sync/main-20261229-followups`，不会产生 merge
commit。`origin/apple-silicon` 仍未改动。

**已完成（不再是 pending）**：

- WP1 核心、WP2、WP3 文本许可证/格式清理及已定型的 93 个 lib 二进制 sidecar；
- WP4 默认配置构建、CLI 冒烟、离线 Metal/DFT/OFDM 基准、Metal lower PHY loopback 冒烟；
- 13 轮真实商用 UE 功能测试：CPU（含显式 CPU/vDSP-off）、`cpu_gpu` 各单模块/全模块、fused GPU
  两个 arm、depth-3 `npu`、第 12 轮 host sample assembly 修复复验和第 13 轮接收侧 probe 回归，
  均有 UE 接入、ping 和 PUSCH `crc=OK` 记录。逐轮结果及问题清单见
  [`real_ue_mode_test_results_2026-12-30.md`](real_ue_mode_test_results_2026-12-30.md)，问题索引在
  该文件 §7。`host sample assembly` 修复（`a3a82b86df`）已由第 12 轮真实验证：4,516,568/4,516,568
  symbols 原地读取、0 copied，contract MET；第 13 轮接收侧 probe 回归 4/7 checks applicable，
  `[ul_pipeline] samples=7374`（=7,374 CRC-OK）、continuity 0 gaps。
- CE 契约口径（`846a5290d0`）已在无射频 `cpu_gpu`+host-CE test-mode 验证：
  `ce device estimates: 0 device, 77352 host -> OK`、`contract MET (4 of 7 applicable)`；
  证据在 `doc_chinese/work_tmp/ce_contract_cpu_gpu_20261230/`。
- 代码 `a95fafd42d`（源码快照 `2f73a9d3b0`）已完成 macOS 与 Ubuntu 全量构建/CTest：
  macOS **13,745 tests, 0 failed**（719.08 s）；Ubuntu **13,708 tests, 0 failed**（669.66 s）。
  证据在 `doc_chinese/work_tmp/full_tests_20261230_receive_probe/`。`15482136f9` 后的重跑也已通过：
  macOS **13,746 tests, 0 failed**（642.71 s）；Ubuntu **13,708 tests, 0 failed**（674.78 s），证据在
  `doc_chinese/work_tmp/full_tests_20261230_slot_wait_fix/`。
- WP1b 接收侧 `ul_pipeline_probe`/timing、`compat::lane_grid` feed/report 和 `td_capture` 已于
  `75710a50bd` 补回；同时修复 `pusch_decoder::configuration.slot` 未赋值造成的 LDPC/phase 序列配对
  缺口。`a95fafd42d` 又恢复 `ul_rx_stats`/`[ul_rx_timing]` 和 `radio sample continuity` contract
  检查（contract 总数由 6 增至 7）。无射频 test-mode 已验证 `[ul_rx_wait]`、`[ul_rx_wait_hop]`、
  `[lane_grid]`、`td_capture`、`[ul_rx]`/continuity check 出数；第 13 轮真实 UE 已验证
  `[ul_pipeline]`/CRC-OK 序列（见下）。`15482136f9` 修复 `[ul_rx_wait_hop]` 的 slot wait
  registry 跨 SFN 回绕淘汰错误（按插入序号而非 slot key）并新增回归测试；`[ul_ldpc_decode]`/
  phase 比 pipeline 少 48 条是 HARQ 跳过解码的预期差异。

**仍使 Gate A 未关闭的 pending 项**：

1. **CE host-scalar crossings**：已对照备份 `d3ae697288`；同一文件已有 `host_reads_device_scalars`
   （未设置时开启）和三处 host scalar 读取点，contract check 也存在；因此 ISS-02 不是 merge 遗漏，
   是 Apple 侧既有行为。快速修复调研结论：不是一行开关——默认开启是 `6ed82cab3f` 为修复 AI/CPU
   消费路径零噪声方差的 CRC 缺陷而改的；S5 曾尝试跳过读取但 LLR 改变，被门否决并回退。安全方案
   需按 GPU-resident/无 host-consumer 条件化并重跑离线三网/contract/测量验证，按用户设定
   **列为 fast-forward 后第一个工作项**。CE 契约口径已由 `cpu_gpu` host-CE test-mode 验证。
2. **真实 UE 性能/CRC 观测**：用户 2026-12-30 决定：延迟异常（fused/分模块 GPU、depth-3 网络
   仍为 WIP）可在 fast-forward 后继续；CRC-OK 目前不能确定为异常，不作为 fast-forward 前必须项，
   仅记录并在 fast-forward 后继续关注。第 3/6/7/9 轮 CRC-KO 率差异处于不同 SINR/调制/RF 条件下
   （CPU 各轮自身 1.25%–3.80% KO），当前无确定 CRC 解码 bug 结论。
3. **WP1b 残余 probe**：`[ul_rx_wait_hop]` map bug 已修（`15482136f9`）并有回归测试、全量测试
   通过；严格来说还缺一次该提交后的真实 UE 计数复核（可选验证，不是功能门）。
   `[ul_ldpc_decode]`/phase 少 48 条是 HARQ 跳过解码的预期差异；CPU 模式的 `[ul_dft_wait]`、
   `[ul_by_size] iq2llr`、`[ul_gpu_lane]` 为模式预期。`metrics_enabled`/baseband metrics 属于
   upstream main 移除并迁移到 radio metric decorator 的配置，不是遗漏；备份 lower PHY 测试文件
   由等价测试覆盖。
4. **Gate B 残项**：WP3 报告的已知残项（3 个 OAIUE 配置的 `LicenseRef-CSSL-1.0` 文本、Markdown
   中 2 个非法 SPDX 表达式、REUSE lint 基线项；26 个 doc_chinese 资产按决定暂不补许可证）仍未
   关闭。按计划这些可以作为 fast-forward 之后的独立清理，但不应和 WP1 功能改动混在一起。

**结论**：host sample assembly、接收侧 probe/continuity、CE 契约口径和 `15482136f9` 后的
macOS/Ubuntu 全量测试均已通过。按用户 2026-12-30 的决定，CE host-scalar 快速修复不可行 → 作为
fast-forward 后第一工作项；CRC-KO/延迟观测 → 记录并在 fast-forward 后继续关注。技术上除
fast-forward 的最终授权外已无代码/测试阻断。仍建议在用户明确说“可以 fast-forward”后执行
“fast-forward → 切回 apple-silicon”。

## 1. 分支模型

| 分支 | 作用 | 是否推送 |
|---|---|---|
| `apple-silicon` | 稳定基线；现在仍在 `d3ae697288` | 完成全部 gate 前不推送 |
| `sync/main-20261229` | 试合并检查点，包含 merge commit、适配提交和本工作目录文档 | 可选：作为远端备份单独推送 |
| `sync/main-20261229-followups` | 当前后续项工作分支；从检查点创建 | 可选：阶段性备份 |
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
| WP4 | **待最终授权** | 默认配置/CLI/离线基准/Metal loopback 冒烟、DU test-mode 合成 PUSCH 流量腿、11 轮真实 UE 功能测试、第 12 轮 host sample assembly 修复复验及第 13 轮接收侧 probe 回归均已完成；CE 契约口径已验证；`15482136f9` 后 macOS/Ubuntu 全量测试通过；CE host-scalar 非遗漏且快速修复不可行 → fast-forward 后第一项；CRC/KO 与延迟观测 → fast-forward 后关注 |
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
- `[ul_rx_wait_hop]` 的 map bug 已由 `15482136f9` 修复并有回归测试；LDPC/phase 少 48 条是 HARQ
  跳过解码的预期路径；`[ul_rx]` 与 `[ul_rx_wait]` 的尾部快照差异属 shutdown 时序。严格来说还缺一次
  该提交后的真实 UE 计数复核，但 code+回归测试+全量测试已覆盖该缺陷。`metrics_enabled`/baseband
  metrics 属于 upstream main 移除并迁移到 radio metric decorator 的配置，不是遗漏；备份 lower PHY
  测试文件由等价测试覆盖。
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
> 并已从 annotate 排除。3 个 OAIUE `LicenseRef-CSSL-1.0` 配置和 REUSE lint 基线残项仍记录在
> [WP3 报告](upstream_main_merge_wp3_report_2026-12-30.md)。

- **baseband CFO 探针（第 4 项）**：决定保留还是收起 `get_cfo_hz()`、
  `get_nof_scheduled_commands()`、`applies_compensation()`/`has_cfo()` 这套 Apple 探针。若 WP1 恢复了
  使用这些数值的 lower PHY probe 报告，则保留；否则删掉死字段，避免后续再混淆。
- **许可证头和格式（第 6 项）**：main 的 6122 文件许可证迁移已经合入，但 Apple 新增且未被 main 触碰的
  文件仍需要核对新的 `OCUDU contributors` 头；同时做 `git diff --check` 和 `clang-format` 检查。
  建议把格式/许可证更新作为一个独立提交，避免和 WP1 的功能改动混在一起。
- **验收**：头检查通过；相关文件格式检查通过；没有因为清理引入功能变更。

### WP4：最终验收（第 8 项）

> **状态（2026-12-30）：进行中。** 默认 CPU-only 配置构建、CLI 冒烟、祖先/差异检查、离线
> Metal/DFT/OFDM 基准和 Metal lower PHY 的 loopback gNB 冒烟已完成；WP4 发现的 MMSE RSRP 零拷贝
> wrap 问题已修复（`418df343a2`）并验证；DU test-mode 合成 PUSCH 流量腿已跑（26,140 PUSCH
> hops、1,220,422 symbols、Metal DFT 52,297 transforms/365,988 radio inputs、0 wrap failures），
> 但 CRC 全为 KO，CE host scalar 的已知默认 7/8 契约仍存在；`expert_phy` 的模式帮助/合法组合
> 已在 `e8fd0a0289` 修正（depth-3 网络入口是 `npu`，`gpu + ai` 已退役；cpu_gpu 的 demapper 跟随
> equalizer）。真实 UE/radio CRC-OK 功能腿已于后续 11 轮完成；host sample assembly
> 第 12 轮修复复验通过。CE 契约口径、接收侧 probe 和当前代码全量测试均已验证；性能验收、
> CE host-scalar crossing 和残余 probe/metrics 决策仍未关闭。2026-12-30 的 13 轮真实 UE
> 功能测试结果见
> [`real_ue_mode_test_results_2026-12-30.md`](real_ue_mode_test_results_2026-12-30.md)，详见该文件
> §2 / §7。
> 记录见 [`upstream_main_merge_wp4_report_2026-12-30.md`](upstream_main_merge_wp4_report_2026-12-30.md)。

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
- **性能回归**：对比合并前 apple-silicon 的 lower PHY/DFT/OFDM 路径，重点看 lower PHY 并发模型、
  fused lane、DFT 后端和 Metal/CPU 分配是否变化；用 `doc_chinese/phy_latency`、
  `llr_ai_detection` 等现有基准/门限。
- **祖先关系/差异审查**：`git merge-base --is-ancestor main HEAD` 为真，
  `git rev-list --left-right --count HEAD...main` 右侧为 0；抽查 `git diff main..HEAD`，确认没有丢失
  Apple 语义。

## 3. 执行顺序与 gate

建议顺序与当前状态：

1. **WP1**：核心完成（`88c5f9823e`、`eb5a1def19`）；WP1b 接收侧 probe/lane_grid/`td_capture`/continuity 已补（`75710a50bd`、`a95fafd42d`）并经第 13 轮真实 UE 验证，wait-hop map bug 已修（`15482136f9`）且全量测试通过；
2. **WP2**：完成（`5e32e421e5`、测试修复 `f87edc3b35`）；
3. **WP4 的功能项**：**进行中**——默认配置构建、CLI 冒烟、既有全量基线、离线性能对比、Metal loopback 冒烟和 DU test-mode 合成 PUSCH 流量腿已完成；MMSE RSRP 已修复；CPU（含显式 CPU/vDSP-off）、CPU_gpu 单模块/全模块 arm、fused GPU 两个 arm 及 depth-3 AI `npu` 共 11 轮真实 UE 功能测试、第 12 轮 host assembly 修复复验和第 13 轮接收侧 probe 回归已完成；host sample assembly 与接收侧 probe/continuity 已通过真实 UE 验证；CE 契约口径已用 `cpu_gpu` test-mode 验证；`15482136f9` 后全量测试通过（CE host-scalar 按 user 决定列为 fast-forward 后第一项，CRC/KO 与延迟观测后续关注）；
4. **WP3 清理**：主体完成（`7a30376f1a`、`976703ba00`）；CFO 探针保留，文本许可证/格式通过；二进制/参考资产 sidecar 与第三方配置为残项；
5. **Gate 判定后**：fast-forward `apple-silicon` 并切回该分支。

Gate 建议：

- **Gate A（必须通过才能更新 `apple-silicon`）**：WP1 + WP2 + WP4 中的默认配置/CLI/全量测试/
  性能对比。原因是这些项目决定合并后的 `apple-silicon` 是否还是一个功能完整、性能可接受的分支。
  WP1b 的接收侧 probe/lane_grid/`td_capture`/continuity 已补回并经第 13 轮真实 UE 验证；
  `15482136f9` 修复 wait-hop map 且全量测试通过；用户已决定 CE host-scalar 快速修复不可行时
  放 fast-forward 后第一项、CRC/KO 与延迟不作为当前必须项。WP4 的 DU test-mode 合成 PUSCH 腿提供了 lower
  PHY/DFT/CE 的负载证据，但 CRC 全为 KO；CPU、`cpu_gpu` 控制臂、DFT/CE/EQ/demapper/LDPC
  单模块和全模块 arm、fused GPU 两个 arm 和 depth-3 AI `npu` 已用真实 UE 跑通，host sample
  assembly 已由第 12 轮复验通过；CE 契约口径已验证；`15482136f9` 后全量测试通过。Gate A 的
  功能/契约/测试证据已齐，仅剩用户对 fast-forward 的最终授权；CE host-scalar 与 CRC/KO 按上述
  决定留到 fast-forward 后处理。
- **Gate B（清理，建议在 fast-forward 前完成）**：WP3 的许可证头/格式清理（CFO 探针已因 host
  stats 使用而决定保留）。文本许可证/格式和 93 个 lib 生成资产 sidecar 已完成（`7a30376f1a`、
  `976703ba00`、`47c8d6b9c2`）；26 个 doc_chinese 第三方/WIP 资产按维护者决定不补 OCUDU 许可证，
  已从 annotate 排除。
  如果希望更早回到 `apple-silicon` 做日常开发，Gate B 也可以在 fast-forward 之后作为
  `apple-silicon` 上的独立清理提交继续；不建议把 WP3 和 WP1 的功能改动混在一个提交里。
  WP3 的文本许可证/格式已在 `7a30376f1a`、`976703ba00` 完成；二进制/参考资产 sidecar 和第三方
  OAIUE 配置属于需要维护者决定的残项，不阻塞 WP1 功能验收。

## 4. 回退与应急

- 任何阶段都可以回到 `sync/main-20261229` 检查点；此时 `apple-silicon` 仍在 `d3ae697288`，不受影响。
- 如果 WP1 的移植方案被证明代价过大，可以保留检查点分支，重新评估是继续移植还是改用上游 lower PHY
  并在后续版本中重新引入 Apple 特性。
- 合并前备份 `backup/apple-silicon-pre-main-20261229` 保留到最终 `apple-silicon` 验证完成。
- 最终更新 `apple-silicon` 时只做 fast-forward，不 force-push。

## 5. 结束状态

当 Gate A（以及默认计划中的 Gate B）通过后：

- `apple-silicon` 指向包含 merge checkpoint 和全部后续项的提交；
- 当前工作区切回 `apple-silicon`；
- 后续日常工作重新从 `apple-silicon` 继续；
- `sync/main-20261229`、`sync/main-20261229-followups` 和 backup 分支按需要保留或清理。
