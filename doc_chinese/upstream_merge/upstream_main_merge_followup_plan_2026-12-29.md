# 上游 main 试合并后的后续项：分支与执行计划

- 日期：2026-12-29
- 当前工作分支：`sync/main-20261229-followups`（从检查点分支创建，已切换到该分支）
- 试合并检查点：`sync/main-20261229`，当前指向 `5cf9488e01`
- 合并前备份：`backup/apple-silicon-pre-main-20261229`（`d3ae697288`）
- `apple-silicon`：仍在 `d3ae697288`；`origin/apple-silicon` 未改动
- 本次移入本文档所在目录的文档：
  - [`upstream_main_merge_plan_2026-12-24.md`](upstream_main_merge_plan_2026-12-24.md)
  - [`upstream_main_merge_result_2026-12-29.md`](upstream_main_merge_result_2026-12-29.md)

## 0. 先回答：现在要不要 fast-forward apple-silicon？

**不建议现在把 `apple-silicon` 指到当前集成分支。**

“直接推送集成分支并 fast-forward apple-silicon”只能把已经验证过的 merge checkpoint 放到
`apple-silicon` 上，**不会消除 `upstream_main_merge_result_2026-12-29.md` 第 5 节的 8 个后续项**。
其中 lower PHY 的自定义 fused lane、page-aligned buffer、probe 和 device-grid 顶层接通还没有移植，
UHD 的 `no_data` 语义也确实存在缺口。现在 fast-forward 会让 `apple-silicon` 暂时处于“文本合并完成、
Apple lower PHY 特性不完整”的中间状态。

推荐的做法是：

1. `apple-silicon` 暂时留在 `d3ae697288`，不推送、不改写；
2. 把 `sync/main-20261229` 作为只读的 merge checkpoint；
3. 在 `sync/main-20261229-followups` 上完成后续项；
4. Gate A（以及默认计划中的 Gate B）通过后，再把 `apple-silicon` fast-forward 到 follow-up 分支，
   切回 `apple-silicon` 继续日常工作。

如果确实需要先在远端保存 merge checkpoint，可以只推送 `sync/main-20261229` 这个**集成分支**，不要推送
`apple-silicon`。这两件事是独立的：检查点可以先备份，但 `apple-silicon` 仍然是稳定基线。

如果最终仍选择现在先 fast-forward `apple-silicon`，8 个后续项的处理方式本质上不变：在从新的
`apple-silicon` 切出的 follow-up 分支上完成，再合并回 `apple-silicon`。区别只是 `apple-silicon`
会在一段时间内暴露中间状态；以这个分支的用途看，不推荐。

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

8 项来自结果文档第 5 节，按依赖关系合并为四个工作包：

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

### WP2：radio `no_data` 语义对齐（第 2 项）

- **问题**：Apple 的 UHD/radio stream 会通过 `baseband_gateway_receiver::metadata.error` 报告
  `no_data`，上游新 lower PHY 的接收路径没有消费这个字段。ZMQ 在本次合并中已恢复无界等待，但 UHD 路径
  仍可能把未收到的块当作全零样本。
- **处理方式**：在 WP1 的接收路径里恢复对 `metadata.error` 的处理，丢弃无数据块；或者认为上游不采用该
  语义，统一收敛 radio stream。推荐前者，因为它保留了 Apple 分支已有的 block-drop 契约。
- **验收**：UHD/radio 相关测试和 lower PHY 测试覆盖 `no_data` 行为；不把丢失块传给处理链。

### WP3：清理项（第 4、6 项）

- **baseband CFO 探针（第 4 项）**：决定保留还是收起 `get_cfo_hz()`、
  `get_nof_scheduled_commands()`、`applies_compensation()`/`has_cfo()` 这套 Apple 探针。若 WP1 恢复了
  使用这些数值的 lower PHY probe 报告，则保留；否则删掉死字段，避免后续再混淆。
- **许可证头和格式（第 6 项）**：main 的 6122 文件许可证迁移已经合入，但 Apple 新增且未被 main 触碰的
  文件仍需要核对新的 `OCUDU contributors` 头；同时做 `git diff --check` 和 `clang-format` 检查。
  建议把格式/许可证更新作为一个独立提交，避免和 WP1 的功能改动混在一起。
- **验收**：头检查通过；相关文件格式检查通过；没有因为清理引入功能变更。

### WP4：最终验收（第 8 项）

- **macOS 默认配置**：按上游默认选项（Apple Metal/Probe 等特性关闭）新建一个构建目录并构建，
  确认 Apple 宏没有掩盖问题；再保留现有 Apple 配置做一轮构建。
- **CLI 冒烟**：`./build/apps/gnb/gnb --help` 检查 `--dft_factory`、`--pusch_dft_type`、
  `--phy_pipeline`、`--device_resource_grid` 同时存在，非法组合被拒绝，描述符合 main 风格。
- **全量测试**：macOS 与 Ubuntu 都重跑完整构建和 CTest。当前基线是：
  - macOS：13744 tests，0 failed（32 skipped，16 disabled）；
  - Ubuntu：13707 tests，0 failed。
  恢复 lower PHY 测试后数量会变化，需要记录新的基线和预期跳过项。
- **性能回归**：对比合并前 apple-silicon 的 lower PHY/DFT/OFDM 路径，重点看 lower PHY 并发模型、
  fused lane、DFT 后端和 Metal/CPU 分配是否变化；用 `doc_chinese/phy_latency`、
  `llr_ai_detection` 等现有基准/门限。
- **祖先关系/差异审查**：`git merge-base --is-ancestor main HEAD` 为真，
  `git rev-list --left-right --count HEAD...main` 右侧为 0；抽查 `git diff main..HEAD`，确认没有丢失
  Apple 语义。

## 3. 执行顺序与 gate

建议顺序：

1. **WP1**：先做 lower PHY 运行时移植、device-grid 顶层接通、DFT TX/RX 决定和 lower PHY 测试恢复；
2. **WP2**：UHD/radio `no_data` 对齐（与 WP1 的接收路径紧耦合，可合并在同一阶段）；
3. **WP4 的功能项**：默认配置构建、CLI 冒烟、全量测试、性能对比；
4. **WP3 清理**：CFO 探针清理、许可证头/格式；
5. **Gate 判定后**：fast-forward `apple-silicon` 并切回该分支。

Gate 建议：

- **Gate A（必须通过才能更新 `apple-silicon`）**：WP1 + WP2 + WP4 中的默认配置/CLI/全量测试/
  性能对比。原因是这些项目决定合并后的 `apple-silicon` 是否还是一个功能完整、性能可接受的分支。
- **Gate B（清理，建议在 fast-forward 前完成）**：WP3 的 CFO 探针和许可证/格式清理。
  如果希望更早回到 `apple-silicon` 做日常开发，Gate B 也可以在 fast-forward 之后作为
  `apple-silicon` 上的独立清理提交继续；不建议把 WP3 和 WP1 的功能改动混在一个提交里。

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
