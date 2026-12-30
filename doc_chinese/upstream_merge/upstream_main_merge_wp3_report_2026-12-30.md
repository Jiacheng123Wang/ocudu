# WP3 清理记录：许可证头与格式

- 日期：2026-12-30
- 分支：`sync/main-20261229-followups`
- 当前代码验证基线：`976703ba00`（WP1/WP2 + WP4 MMSE 修复 + WP3 许可证/格式）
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

处理后的文本文件用官方 `reuse annotate` 再跑一遍时，除二进制/参考资产外不产生任何文件变更；
说明头与文档分离后是 CI 工具稳定的。为此本次验证了原始 885 个文件，并确认没有正文内容丢失
（`git diff --check` 通过）。

### 2.2 结果

- 共处理 **885** 个非 Markdown 文本文件：
  - **691** 个带行内注释头的文件：补 OCUDU 行（已有 SRS/Jiacheng 版权行保留），必要时补
    许可证与 3GPP 说明；
  - **194** 个文本数据文件：新增 `.license` sidecar。
- 许可证提交：`7a30376f1a`。
- **未处理**：
  - 3 个 `configs/oaiue_*.conf`：已有 `LicenseRef-CSSL-1.0`，属于 OAI 第三方配置，不添加
    OCUDU/BSD 版权；
  - 281 个 `.md`/`.mdx` 文件：由 `REUSE.toml` 覆盖，按仓库策略不写文件内头；
  - 119 个二进制/参考资产（25 个 PDF 参考论文、AI 模型 bin/pb、图片、`burn` 可执行文件等）：
    官方 `annotate_headers.sh -s` 会为它们生成 `.license` sidecar；本次按合并计划中的“941 个
    Apple 文本文件”范围，不替第三方参考 PDF 或其他二进制资产声明 OCUDU 版权。该残项见第 5 节。
- 头检查结果：对文本文件，官方 annotate 行为已稳定；剩余输出仅为上述 119 个二进制资产的 sidecar。
- `reuse lint`（在干净检出上）：版权信息从 7224/8038 提升到 7886/8038；仍报告 174 个文件没有
  licensing information（主要是上述二进制/参考资产），另有 3 个 OAIUE 配置无 copyright、
  LicenseRef-CSSL-1.0 缺少 license 文本，以及一个 Markdown 中有 2 个非法的 SPDX 表达式。这些
  都是本次文本许可证提交之外的残留/既存问题。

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

- **119 个二进制/参考资产**没有 `.license` sidecar；如果仓库要求 `annotate_headers.sh -s` 完全
  pristine，需要对这些文件作出许可证政策决定，尤其是 25 个第三方参考 PDF 不应默认声明 OCUDU 版权。
- 3 个 OAIUE 配置的 `LicenseRef-CSSL-1.0` license 文本、Markdown 中的 2 个非法 SPDX 表达式和
  其余 REUSE lint 基线项，需要单独处理。
- 完整 UE/上行流量的端到端性能测试仍待环境；WP1b 非阻塞遗留仍按计划记录。
