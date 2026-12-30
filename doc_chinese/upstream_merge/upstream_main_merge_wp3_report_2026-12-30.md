# WP3 清理记录：许可证头与格式

- 日期：2026-12-30
- 分支：原在 `sync/main-20261229-followups`；2026-12-30 fast-forward 后当前在 `apple-silicon`
- 当前代码验证基线：`976703ba00`（WP1/WP2 + WP4 MMSE 修复 + WP3 许可证/格式）；二进制资产 sidecar 补充提交 `47c8d6b9c2`。Gate B 的剩余许可证清理提交为 `b384b2dac8`（post-FF，`apple-silicon`）。
- 计划文档：[`upstream_main_merge_followup_plan_2026-12-29.md`](upstream_main_merge_followup_plan_2026-12-29.md)
- 相关记录：
  - [`upstream_main_merge_wp1_report_2026-12-29.md`](upstream_main_merge_wp1_report_2026-12-29.md)
  - [`upstream_main_merge_wp2_report_2026-12-29.md`](upstream_main_merge_wp2_report_2026-12-29.md)
  - [`upstream_main_merge_wp4_report_2026-12-30.md`](upstream_main_merge_wp4_report_2026-12-30.md)

## 1. CFO 探针决定

host stats 已经消费 `get_cfo_hz()` / `get_nof_scheduled_commands()`，
`applies_compensation()` / `has_cfo()` 仍在 lower PHY 的 CFO 判定路径中使用，因此保留，不删除。
该决定没有代码改动。

## 2. 许可证头

main 的许可证迁移（`c4ff58c591`，6122 个文件）已经合入，但 Apple 新增/修改且未被该迁移覆盖的
文本文件仍缺少新的 `OCUDU contributors` 行。按仓库策略使用：

- `.reuse/annotate-env.txt`：版权年 2026、版权人 `OCUDU contributors`、BSD-3-Clause-Open-MPI；
- `.reuse/annotate-alt.txt`：命中路径需要增加 3GPP 说明行；
- `.reuse/annotate-exclude.txt`：Markdown 等路径的处理规则。

### 2.1 为什么没有直接运行 `annotate_headers.sh -s`

直接使用 `reuse annotate` 的默认“替换第一个头”行为，会把许可证头和紧随其后的文档当成同一个
comment block 替换掉。实测多个 Apple 文件（如 `configs/gnb_rf_b200_tdd_n78_20mhz_ul_ab.yml`、
`gnb_n1_nopin.yml`、Metal 文件中的 derivation 注释）会因此丢失顶层说明文字。

本次改用等价但保留内容的处理：

1. 将现有第一个 comment block 中的 SPDX 行单独提取出来，补上 OCUDU 版权行、许可证和必要的
   3GPP 说明；
2. 原 block 中非 SPDX 的说明文字移动到新头下方，保持原文和注释前缀；
3. 无许可证头的文件在顶部（Python/shell 为 shebang 之后）插入新头，不删除原内容；
4. 没有行内注释能力的文本数据文件（JSON/CSV/TXT/MIL 等）创建 `.license` sidecar。

处理后的文本文件与后续补充的二进制资产 sidecar 一起用官方 `reuse annotate` 再跑一遍时，
不再产生任何文件变更；说明头与文档分离后是 CI 工具稳定的。为此本次验证了原始 885 个文本文件，
并确认没有正文内容丢失（`git diff --check` 通过）。

### 2.2 结果

- 共处理 **885** 个非 Markdown 文本文件：
  - **691** 个带行内注释头的文件：补 OCUDU 行（已有 SRS/Jiacheng 版权行保留），必要时补
    许可证与 3GPP 说明；
  - **194** 个文本数据文件：新增 `.license` sidecar。
- 许可证提交：`7a30376f1a`。
- **按策略跳过**：
  - 3 个 `configs/oaiue_*.conf`：已有 `LicenseRef-CSSL-1.0`，属于 OAI 第三方配置，不添加
    OCUDU/BSD 版权；
  - 281 个 `.md`/`.mdx` 文件：由 `REUSE.toml` 覆盖，按仓库策略不写文件内头；
  - 原 119 个二进制/参考资产按 2.3 的维护者决定处理。
- 头检查结果：文本文件与 93 个新 sidecar 一起用官方 annotate 再跑一遍没有文件变更；26 个
  doc_chinese 第三方/WIP 文件按决定从 annotate 排除。
- `reuse lint`（加入 93 个 sidecar 后在干净检出上）：`Files with copyright information` 从
  7224/8038 提升到 **7980/8039**，`Files with license information` 为 **7979/8039**；仍有 81 个
  文件没有 licensing information（包含按决定排除的 26 个 doc_chinese 文件及既存基线项），另
  3 个 OAIUE 配置无 copyright、LicenseRef-CSSL-1.0 缺少 license 文本，以及一个 Markdown 中有
  2 个非法的 SPDX 表达式。

### 2.3 二进制/生成资产处理（2026-12-30 维护者决定）

119 个原残项不是同一类：

- **25 个第三方参考 PDF**：`doc_chinese/depth4_lpdc_ai/ref_paper/*.pdf`，arXiv/IEEE/学位论文等
  外部参考资料。维护者决定不给它们补 OCUDU 许可证，也不应把它们当作 OCUDU 作品。
- **93 个位于 `lib/phy/upper` 的已定型生成资产**：
  - 69 个 CoreML 模型产物（67 个 `.bin` + 1 个 `.mlmodel` + 1 个 `.keras`）；
  - 10 个 TensorFlow SavedModel 文件（52/106 PRB 两个初始模型）；
  - 12 个 LDPC BLER PNG 图；
  - 2 个 `ruler_s2_amc_5000` 数据集归档分片。
  这些是仓库训练/导出/测试/语料归档流程的产物，不是网络下载的第三方二进制。维护者决定把
  `lib/` 下已定型的部分纳入许可证管理，已为它们新增 `.license` sidecar（提交 `47c8d6b9c2`）。
- **1 个位于 `doc_chinese` 的 WIP 可执行文件**：`doc_chinese/macos_thread_priority/wip/burn`，
  由同目录 `burn.c` 编译而来，源码已经带许可证头；按“doc_chinese 进行中资产可暂不补”的决定，
  未给它补 sidecar。
- 为使 `annotate_headers.sh -s` 与上述决定一致，`.reuse/annotate-exclude.txt` 增加了两条窄排除：
  - `^doc_chinese/depth4_lpdc_ai/ref_paper/`（第三方参考论文）；
  - `^doc_chinese/macos_thread_priority/wip/burn$`（WIP 编译产物）。
- 复核：在包含上述 sidecar 和排除规则的代码上再次运行官方 annotate 入口，状态没有变化；
  `reuse lint` 的剩余项见 2.2 和第 5 节（主要是被有意排除的 doc_chinese 文件和既存基线）。
  93 个 sidecar 不改变任何可执行代码；WP3 的 macOS/Ubuntu 全量测试仍在代码 tip `976703ba00`
  上有效。

## 3. 格式

按仓库的 CI 入口执行：

```bash
OCUDU_CLANG_FORMAT=/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang-format \
  .gitlab/ci/static/run-clang-format-diff.sh main
```

- 使用 Apple clang-format 21.0.0；
- 修改 240 个相对 main 有变化的 C++ 文件（7935 insertions / 6995 deletions）；
- 作为独立提交 `976703ba00`，没有和功能改动混在一起，也没有文件模式变化；
- 再次运行同一检查没有文件变化（幂等）。

## 4. 验证

- 许可证提交与格式提交后，macOS/Ubuntu 全量构建和测试（代码 tip `976703ba00`）：
  - macOS：**13745 tests, 0 failed**（870.26 s）；
  - Ubuntu：**13708 tests, 0 failed**（683.45 s）。
- 此前的 WP1/WP2/WP4 验证记录见各自报告。

## 5. 已知残项

- 仅剩 26 个 doc_chinese 资产按维护者决定暂不补许可证：25 个第三方参考 PDF 和 1 个 WIP `burn`
  可执行文件；它们已从 annotate 的 header 检查排除，`reuse lint` 仍会把它们列为缺许可证，
  但不应把它们当作 OCUDU 作品。
- 3 个 OAIUE 配置的 `LicenseRef-CSSL-1.0` 文本/版权、Markdown 中的 2 个非法 SPDX 表达式、
  其余可清理的 REUSE lint 基线项（包括 33 个 CoreML `analytics/coremldata.bin` sidecar）已在
  `b384b2dac8` 关闭，详见 §6。
- WP1b、CE host-scalar crossing、CE 契约复验、性能验证和真实 UE/radio CRC-OK 功能腿均已完成；
  性能项（CRC-KO/延迟）按用户要求作为 post-FF 持续优化项，不再是功能 pending。

## 6. Gate B 剩余清理（2026-12-30 post-FF，`b384b2dac8`）

- **CSSL v1.0 文本**：新增 `LICENSES/LicenseRef-CSSL-1.0.txt`；文本取自 OAI 官方 CSSL v1.0
  （<https://openairinterface.org/oai-cssl/>，OAI 仓库 `develop` 的 `LICENSE`）。
- **OAIUE 配置版权**：3 个 `configs/oaiue_*.conf` 增加
  `SPDX-FileCopyrightText: Copyright (C) 2026 OpenAirInterface Authors`，保留
  `LicenseRef-CSSL-1.0`；归属依据 OAI 仓库说明：无显式版权头的文件隐含
  “Copyright of OpenAirInterface Authors”。
- **Markdown 非法 SPDX 表达式**：
  `doc_chinese/llr_ai_detection/model_build_reconnaissance.md` 中两处引用性的
  `SPDX-License-Identifier:` 示例（NVIDIA 非商用许可、Sionna/Apache-2.0）用
  `<!-- REUSE-IgnoreStart -->` / `<!-- REUSE-IgnoreEnd -->` 包住，不改正文内容。
- **CoreML 生成资产 sidecar**：为 33 个已跟踪的
  `lib/phy/upper/**/analytics/coremldata.bin` 按既有生成资产策略补 `.license` sidecar
  （与模型权重和 metadata 的 sidecar 一致）。
- **干净树 REUSE 复核结果**（commit `b384b2dac8`，无构建目录）：
  - `Missing licenses: 0`
  - `Invalid SPDX License Expressions: 0`
  - `Files with copyright information: 8018 / 8041`
  - `Files with license information: 8015 / 8041`
  - 仍会报错的只有上述 26 个按决定不补许可证的 doc_chinese 第三方/WIP 资产（25 个参考 PDF +
    `burn`），因此 `reuse lint` 的退出码仍为 1；这是已知策略性基线，不是本次遗漏。
- 本次只改许可证/注释/Markdown/`.license` sidecar，没有改 C++ 代码；`47e5ff0b42` 上完成的
  macOS/Ubuntu 全量测试仍然有效。
