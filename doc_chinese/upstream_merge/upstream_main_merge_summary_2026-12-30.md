# 上游 main 合入 apple-silicon：合并总结 Summary（memo）

- 日期：2026-12-30
- 状态：**main 快照合并、WP1–WP4、验收、fast-forward、post-FF 功能修复与 DIFI 测试稳定性修复已完成。** 剩余项见 §6，均不阻断本次合并。
- 合并对象：upstream main `4baf426001`
- merge-base：`920f88c76a`
- 合并提交：`5619da8fcd`（2026-12-29；parent `d3ae697288` + `4baf426001`）
- 合并前 apple-silicon：`d3ae697288`（备份分支 `backup/apple-silicon-pre-main-20261229`）
- 试合并检查点：`sync/main-20261229`（`5cf9488e01`）
- FF 前 follow-up 分支：`sync/main-20261229-followups`（`69461a8881`；fast-forward 后为历史检查点）
- 工作分支 / 代码基线：`apple-silicon`；合并与功能验收基线为 `f19cbd9ac2`，之后只有 test-only
  DIFI RX loopback 测试同步修复 `6e7f8d5133`（无产品代码变更；见 §4.4）。`origin/apple-silicon`
  和 Ubuntu 已同步到该代码基线；此后只追加 docs-only 收尾。
- 远端：`origin/main` 当前仍指向 `4baf426001`；`main` 是 `apple-silicon` 的祖先，未有未合并的 main 提交。
- 实施方式：不 force-push；在 `apple-silicon` 上增量完成后置修复与文档收尾。
- 关联计划与结果：[follow-up plan](upstream_main_merge_followup_plan_2026-12-29.md)、
  [trial merge result](upstream_main_merge_result_2026-12-29.md)。

## 1. 结论

本次工作把 upstream main `4baf426001` 合入 Apple 分支，解决 74 个冲突，在上游新 lower PHY 的所有权和
stop 模型上恢复了 Apple fused lane、page-aligned buffer、device-grid、probe/统计和 ML/DFT 相关路径；
随后按 WP1–WP4 补齐测试、许可证/格式、CLI 与验收，完成了 macOS/Ubuntu 全量测试和真实 UE 验证，
并把 `apple-silicon` fast-forward 到 follow-up 检查点后切回 `apple-silicon`。

**功能、契约和全量测试门槛已通过**；CE host-scalar、WP1b wait-hop 两个 post-FF functional pending 已关闭。
CRC-KO/延迟是持续优化的性能项，未作为合并 gate；Gate B 只剩按维护者决定不补许可证的 26 个资产。
因此，就“这次 upstream main 合并”而言已经收口；后续见 §6。

## 2. 分支与提交状态

| 分支 | 代码/验收基线或检查点 | 作用 / 状态 |
|---|---|---|
| `apple-silicon` | `6e7f8d5133` | 当前代码基线（merge、WP1–WP4、CE、Gate B 和 DIFI test-only fix） |
| `origin/apple-silicon` | `6e7f8d5133` | 该代码基线已推送；docs-only 追加另行推送 |
| Ubuntu `apple-silicon` | `6e7f8d5133` | 该代码基线已同步；docs-only 追加另行同步 |
| `main` / `origin/main` | `4baf426001` | 本次合入的上游 main 快照；已完整包含在 HEAD 中 |
| `sync/main-20261229` | `5cf9488e01` | 试合并 checkpoint，保留用于历史与回退 |
| `sync/main-20261229-followups` | `69461a8881` | fast-forward 前的 follow-up 检查点；post-FF 修复只在新分支上 |
| `backup/apple-silicon-pre-main-20261229` | `d3ae697288` | 合并前回退点 |

- macOS/Ubuntu 全量测试在 FF 前已通过；FF 后又在 CE host-scalar 修复 `47e5ff0b42` 上重新完成全量测试。
  `47e5ff0b42` 之后先只有 Gate B 许可证/注释/文档和文档收尾；随后一次全量 macOS 运行暴露了 DIFI
  loopback 测试竞态，test-only 修复 `6e7f8d5133` 已重跑验证（§4.4）。最后的产品代码 C++ 改动仍是
  `47e5ff0b42`；`6e7f8d5133` 只改测试。
- 当前 target 工作树没有未提交的 tracked 文件改动；存在未跟踪的构建/临时产物，不属于合并提交。
- 不计划清理 `sync/main-20261229*` 或 backup 分支；它们继续作为快照/回退点。

## 3. 主要交付

| 工作包 | 结果 | 关键提交 / 说明 |
|---|---|---|
| 试合并 | 74 个冲突已解决 | `5619da8fcd`（merge）；随后 `d0cfba6574`（macOS / 新 lower/upper PHY API 适配）、`88141e99a4`（macOS 测试适配与 Apple upper-PHY 测试恢复）、`922c35fa10`、`c4c4d64e9c`。 |
| **WP1** | Apple lower PHY 自定义运行时已迁回上游新 lower PHY | `88c5f9823e`（fused lane、page-aligned buffer、device-grid 挂点）、`eb5a1def19`（共享 OFDM demodulator）；RX Metal / TX CPU 方向在 WP1 中恢复。 |
| **WP1b** | 接收侧 probe、lane_grid、`td_capture`、rx stats/continuity 补移植；wait-hop 计数闭合 | `75710a50bd`、`a95fafd42d`；`15482136f9` 修复 `[ul_rx_wait_hop]` 跨 SFN 回绕淘汰；第 14/15 轮真实 UE 验证。 |
| **WP2** | radio `no_data` 丢弃语义、timestamp 0 不污染 TX throttle | `5e32e421e5`；测试修复 `f87edc3b35`。 |
| **WP3** | 许可证/格式清理；CFO probe 保留；生成资产 sidecar | `7a30376f1a`（许可证头）、`976703ba00`（clang-format）、`47c8d6b9c2`（93 个 `lib/` 生成资产 sidecar）；26 个 doc_chinese 第三方/WIP 资产按决定排除。 |
| **WP4** | 验收、CLI/模式矩阵、性能与功能验证；MMSE RSRP export-ring 修复 | `418df343a2`、`e8fd0a0289`；真实 UE 功能轮次与第 12/13 轮复验记录见 [测试结果](real_ue_mode_test_results_2026-12-30.md)。 |
| **post-FF CE 修复** | fused gpu lane 不再回读 CE host scalars；AI/CPU-equalizer 路径保持 | `47e5ff0b42`；第 15 轮真实 UE `host device data crossings: 0 reads, 0 writes`、contract MET。文档 `1565626faf`。 |
| **Gate B** | 可清理的 REUSE 项关闭 | `b384b2dac8`（CSSL 文本、OAIUE 版权、2 个 Markdown 非法 SPDX ignore、33 个 CoreML analytics sidecar）、`c6ed5c1f2d`（文档）。 |
| **DIFI test 稳定性** | 修复 raw DIFI loopback 测试缺少投递同步导致的 flake | `6e7f8d5133`（test-only）：失败用例在 CPU 负载下可复现；raw-send 现在等待 loopback 投递。修复后 macOS 全量复跑 13,746/13,746 通过；详见 §4.4。 |
| **观测/文档收尾** | 纯 AI 验收口径确认；环境旋钮清单按当前代码更新 | AI coverage 统计不再是 pending（见 §5）；[环境旋钮清单](../ocudu_env_knobs_inventory_and_leg_whitelist.md) 更新到 213 个旋钮（含补录的 25 个 helper-read 旋钮），提交 `f19cbd9ac2`。 |

初始已知项（lower PHY 自定义特性、no_data、device-grid、CFO probe、旧 lower PHY 测试、许可证/格式、
DFT TX/RX 方向）均已在 WP1–WP4 中处理；性能评估形成基线，持续优化作为 §6 跟踪。没有留待“以后再说”的
功能性合并项。

## 4. 验收结果

### 4.1 macOS / Ubuntu 全量测试

合并验收的完整全量测试在 **`47e5ff0b42`**（CE host-scalar 修复后）执行；后续 test-only DIFI 修复的全量 macOS 复验见 §4.4：

| 平台 | CTest 注册数 | 实际执行 | 失败 | 耗时 |
|---|---:|---:|---:|---:|
| macOS | 13,762（其中 16 个 `DISABLED`） | 13,746 | 0 | 609.74 s |
| Ubuntu | 13,708 | 13,708 | 0 | 676.57 s |

证据目录：`doc_chinese/work_tmp/full_tests_20261230_ce_host_scalar_fix/`。后续的 Gate B 和文档提交没有
C++ 改动，因此不改变上述测试结论。

### 4.2 真实 UE（gpu 模式）

| 轮次 / 代码 | 结果 |
|---|---|
| 第 14 轮 / `69461a8881`（CE 修复前） | 9,105 hops，8,728 CRC-OK / 377 KO；CE host-scalar contract 以约 3.00 reads/hop 失败；WP1b wait-hop 计数已闭合。 |
| 第 15 轮 / `47e5ff0b42`（CE 修复后） | 8,604 hops，8,283 CRC-OK / 321 KO；`host device data crossings` 0 reads / 0 writes，contract MET（7/8 applicable checks）；ping 丢包 0.0274048%，平均 RTT 57.150 ms；`[ul_pipeline]` median 1331.0 us、p99 1609.0 us。 |

第 15 轮之后的性能基线：`[ul_rx_wait]` mean 约 493 us、`mmse_time_sum defer_wait` 约 750.8 us；
GPU lane 权重提交到队首约 282.4 us。这些是后续性能优化候选，不是合并验收项。

### 4.3 Gate B / REUSE

在干净 checkout 上运行 `reuse lint`（commit `b384b2dac8`）：

- `Missing licenses: 0`
- `Invalid SPDX License Expressions: 0`
- `Files with copyright information: 8018 / 8041`
- `Files with license information: 8015 / 8041`
- 仍列出 26 个按决定不补许可证的 doc_chinese 资产（25 个第三方参考 PDF + 1 个 WIP `burn`），因此退出码仍为 1。

这是已记录的策略性基线，不是本次合并遗漏；本次 Gate B 修改不涉及 C++。

### 4.4 DIFI RX loopback 测试稳定性（post-FF 补丁）

一次后续完整 macOS 测试中出现 1 个失败：`#8602 radio_difi_rx_stream_loopback_test` 的
`RxReassembly.StraddlingPacketTailIsCarriedOver`。根因是测试自身缺少 loopback 投递同步：raw UDP fragment
发送后立即 `receive()`，在 CPU 负载下数据报尚在途中，接收端先读到了全零 buffer。手工在 CPU 负载下可复现
（修复前第 27 次重复失败，`first.data()[0]` 为 0）。

修复 `6e7f8d5133` 只改测试：`send_raw_fragment` 以及另外两个直接 raw-send 的测试现在都在发送后调用
已有的 `wait_for_loopback_delivery()`，与 `transmit()` helper 的测试同步方式一致。没有产品代码改动。

验证：

- 修复前单测在 CPU 负载下可复现；修复后 `StraddlingPacketTailIsCarriedOver` 在同等负载下 **500/500** 通过；
  5 个 raw-send 测试合计 **1000/1000** 通过；DIFI binary **27/27** 通过。
- 修复后完整 macOS CTest：**100% tests passed out of 13746**（注册 13,762，16 `DISABLED`，0 failed，
  545.86 s）。
- Ubuntu 对同一测试 binary 重新编译并跑该 target，27/27 通过；`47e5ff0b42` 的完整 Ubuntu
  13,708/13,708 结果没有产品代码变化需要推翻。
- 证据目录：`doc_chinese/work_tmp/full_tests_20261230_difi_loopback_fix/`（含修复前复现、stress 日志和
  macOS 全量日志）。

该问题定性为 **test-only timing flake**，不是 DIFI 产品路径回归；不影响 macOS/Ubuntu 按产品代码的合并验收结论。

## 5. 已关闭的口径与决定

- **AI reception 统计**：用户 2026-12-30 决定以**最终 CRC-KO**（以及 ping/延迟）作为纯 AI 性能验收口径；
  `npu` 默认 PURE，策略门（domain gate、startup grace、MIN_PRB floor）默认关闭，正常 reception 由 AI 计算；
  不需要持久化 AI 覆盖率/拒绝率统计。现有 degradation counters 只作可选诊断。
- **`metrics_enabled` / baseband metrics**：属于 upstream main 的 radio metric decorator 迁移，不是合并遗漏。
- **Apple 备份 lower PHY 测试文件**：按现有结论由等价覆盖测试代替，不恢复原文件。
- **CFO probe**：`get_cfo_hz()` / `get_nof_scheduled_commands()` 等保留，`has_cfo()` 作为别名；WP3 不删除。
- **DFT TX/RX 方向**：WP1 明确 RX 用 `config.dft_processor_type`（Metal/GPU 可用时 Metal），TX 保持 CPU；
  该方向已在 gNB 启动日志中确认。
- **验收腿白名单**：两条旧验收闸门的固定白名单本次没有扩大。
- **DIFI RX loopback flake**：分类为 test-only 的 loopback 投递竞态，已由 `6e7f8d5133` 修复；不影响产品代码。

## 6. 仍未关闭 / 后续事项（均非本次合并阻塞）

1. **性能持续优化**
   - CRC-KO 率、`[ul_pipeline]` 延迟、CE/GPU lane queue/defer wait、接收等待继续用同条件 A/B 优化。
   - 用户已明确：CRC-OK/延迟不作为 fast-forward 或合并 gate，当前没有确定性 CRC 解码缺陷结论。
   - 第 15 轮基线见 §4.2；后续工作应继续记录同口径数据。

2. **Gate B 的 26 个未许可资产**
   - REUSE 完全变绿需要另定政策：移除资产、逐个确认第三方许可、或补许可元数据。
   - 当前保持“已知排除”基线和 `reuse lint` 退出码 1；不再往 `sync/main-20261229-followups` 回溯。

3. **环境旋钮清单与验收腿证据**
   - 最新的清单已更新到 213 个旋钮；但当前工作树的 `doc_chinese/*/wip/logs` 没有任何 `*.log.stderr`，
     所以“飞过的腿”列为 0，旧腿计数保留在 git 历史中。
   - 较新的诊断旋钮（如 `OCUDU_RECEIVER_PROBE`、`OCUDU_UL_PHASE_INTERIOR`、depth-3/depth-4 打印开关）
     未并入两条旧验收闸门的固定白名单；如需带入验收腿，需要一条已知好腿并显式更新两个闸门。
   - 环境清单的生成过程、helper-read 补录和过时项清理见该文档 §6–§8。

4. **观测改进**
   - 完整保存每轮 stdout/stderr、启动与 shutdown 信息，便于后续区分空口失败、AI 物理失败和版本问题；
     这是非阻塞的观测项。

5. **未来 upstream main 更新**
   - 本次合并的是 `4baf426001` 快照；`origin/main` 在收口时仍指向该提交。
   - 如果 upstream main 之后有新提交，需要新一轮 fetch/merge；本轮不包含未来提交。

## 7. 相关记录

- [合并计划（2026-12-24）](upstream_main_merge_plan_2026-12-24.md)
- [试合并结果（2026-12-29）](upstream_main_merge_result_2026-12-29.md)
- [后续执行计划与 fast-forward 状态](upstream_main_merge_followup_plan_2026-12-29.md)
- [WP1 / WP1b 报告](upstream_main_merge_wp1_report_2026-12-29.md)
- [WP2 报告](upstream_main_merge_wp2_report_2026-12-29.md)
- [WP3 报告](upstream_main_merge_wp3_report_2026-12-30.md)
- [WP4 报告](upstream_main_merge_wp4_report_2026-12-30.md)
- [真实 UE 测试结果](real_ue_mode_test_results_2026-12-30.md)
- [PHY pipeline 模式运行手册](gnb_phy_pipeline_modes_runbook_2026-12-30.md)
- [环境旋钮清单（当前代码）](../ocudu_env_knobs_inventory_and_leg_whitelist.md)
