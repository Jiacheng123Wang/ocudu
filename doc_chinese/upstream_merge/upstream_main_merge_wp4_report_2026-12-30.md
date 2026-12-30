# WP4 验收记录：默认配置、CLI、性能与最终检查

- 日期：2026-12-30
- 分支：`sync/main-20261229-followups`
- 当前代码验证基线：`f87edc3b35`（WP2 + SCTP 测试修复）；之后只增加了文档提交。
- 计划文档：[`upstream_main_merge_followup_plan_2026-12-29.md`](upstream_main_merge_followup_plan_2026-12-29.md)
- WP1/WP2 记录：
  - [`upstream_main_merge_wp1_report_2026-12-29.md`](upstream_main_merge_wp1_report_2026-12-29.md)
  - [`upstream_main_merge_wp2_report_2026-12-29.md`](upstream_main_merge_wp2_report_2026-12-29.md)

## 1. macOS CPU-only 配置构建

上游默认在 Apple Silicon 上会打开 Metal 和 depth-3 AI，因此这里按计划明确关闭 Apple 专用特性，验证
非 Metal/非 Probe 路径能够独立编译：

```bash
cmake -S . -B build_default -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF \
  -DENABLE_METAL_LDPC=OFF -DENABLE_METAL_CHEST=OFF -DENABLE_METAL_DFT=OFF \
  -DENABLE_METAL_EQUALIZER=OFF -DENABLE_METAL_DEMODULATION=OFF \
  -DENABLE_DEPTH3_AI=OFF -DENABLE_FLOW_PROBES=OFF -DENABLE_METAL_STATS=OFF
cmake --build build_default --target gnb -j"$(sysctl -n hw.ncpu)"
```

- 配置结果：成功（`CMAKE_BUILD_TYPE=Release`，Unix Makefiles）。
- `gnb` 目标构建结果：成功（退出码 0）；CPU-only 路径完整编译并链接出 `gnb`。
- 该配置的 `BUILD_TESTING=OFF`：只验证 CPU-only 路径的编译；全量测试在 Apple 配置和 Ubuntu 上执行。
- Apple 配置（Metal/Probe/depth3 开启）的全量构建和测试已经在 WP1/WP2 完成。

## 2. CLI 冒烟

- `gnb --help` 的顶层帮助列出 `expert_phy` 子命令；相关选项位于子命令中。
- `gnb expert_phy --help` 同时列出：
  - `--dft_factory`
  - `--pusch_dft_type`
  - `--phy_pipeline`
  - `--device_resource_grid`
- `du_low_phy_pipeline_test`（全部 31/31）验证了管道模式、backend 选择、合法/非法组合。
  - 针对性非法组合用例 5/5 通过：
    `cpu_mode_rejects_every_offload_module`、`gpu_mode_requires_the_lane_backends`、
    `device_resource_grid_is_rejected_by_the_cpu_pipeline`、`invalid_device_resource_grid_is_rejected`、
    `invalid_mode_is_rejected`。

## 3. 全量测试基线

- macOS：在 `f87edc3b35` 上 `13745 tests, 0 failed`（597.66 s）。
- Ubuntu：在 `5e32e421e5` 上 `13708 tests, 0 failed`（675.93 s）；`f87edc3b35` 的 SCTP 测试修复后
  重跑 `sctp_network_gateway_test`，57/57 通过。
- 之后只修改计划/报告文档；没有改动可执行代码。

## 4. 性能对比

当前 Apple 配置下的离线性能/正确性检查（Metal OFDM、Metal DFT、CPU DFT）：

- `ofdm_demodulator_metal_batch_test`：`ALL OK`；`nmse=-88.73 dB`；pipelined/host-grid 输出
  `device-grid=1015.4us host-grid=1346.2us`；`metal(batched)=223.5us`，`cpu(per-symbol)=91.7us`；
  `[grid]`/`[armed]`/`[reuse]` 的 RE 失配均为 0。
- `dft_processor_metal_unit_test`：`ALL OK`；slot batch(14) 在 size=1024 时为 119.1us（per-symbol
  dispatch 111.5us），size=2048 时为 120.5us（120.6us）；ring/grid/ci16 校验通过。
- `dft_processor_benchmark -D vdsp -R 10`：执行成功；CPU vDSP 路径正常。
- 合并前 `backup/apple-silicon-pre-main-20261229` 的相同基准（同一构建类型、Metal/Probe 开启）：
  - OFDM batch：`device-grid=1102.2us`、`host-grid=1387.4us`、`metal(batched)=225.5us`、
    `cpu(per-symbol)=98.8us`，`ALL OK`。
  - DFT metal：size=1024 的 slot batch(14)=168.3us，size=2048=200.8us；ring/grid/ci16 校验通过。

对比结论：当前 Metal OFDM 与 DFT 路径**没有回退**（本次观测当前值均不高于合并前；单项差异在
短跑波动范围内）。两个版本单独运行 `dft_processor_metal_unit_test` 时，benchmark harness 都打印了
一条 `dft radio inputs` contract 失败（单次 staged host copy），但测试自身 `ALL OK` 并退出 0；这是
基准 harness 的既有读数，不是本次合并引入的差异。

### 4.1 GPU loopback gNB 冒烟

使用 `doc_chinese/phy_latency/wip/gnb_loopback_n78.yml` 的本地地址副本（原配置的
`192.168.100.x` 地址已不在当前网络），以 `realtime_loopback` radio 运行 20 秒后 SIGINT：

```bash
build/apps/gnb/gnb -c /tmp/gnb_loopback_local.yml \
  --expert_phy.phy_pipeline gpu --expert_phy.pusch_dft_type metal \
  --log.filename /tmp/gnb_gpu_metal_loop.log
```

结果：

- `[lower_phy] DFT backend: rx=metal (GPU) tx=cpu`：WP1 的 RX Metal / TX CPU 拆分在真实 gNB 启动路径中
  生效。
- `[phy_pipeline] mode=gpu fused=yes device_grid=yes`。
- `[ul_host] symbols=411124 in_place=411124 ... assembled=0`：20 秒内处理 411,124 个符号，全部走
  in-place 视图，没有 host 符号装配。
- `[phy_pipeline] contract MET (4 of 7 checks applicable)`；`zero-copy wraps` 12 creates / 0 failures，
  `host sample assembly` 411124/411124 OK，`cfo compensation` OK。
- 该运行没有 UE/上行 grant，因此只有启动/接收链路的符号处理，没有实际 PUSCH 流量的端到端时延读数。
- NG Setup 因没有 AMF 失败并重试，这是 loopback 无核心环境的预期现象。

另一个只改 `--pusch_dft_type auto`（lower PHY 为 CPU DFT，upper PHY GPU lane）的兼容性冒烟中，
MMSE engine 报了一条 `zero-copy wrap of the exported buffer ... (32 bytes) failed`，使
`zero-copy wraps` contract 显示 1 次 failures。该报错位于
`port_channel_estimator_metal_mmse_impl.cpp` 的 RSRP 导出缓冲区；该文件与合并前 backup 分支逐字节
相同，因此不是 WP1/WP2 引入的 lower PHY 回归。它说明在 CPU-lower + GPU-upper lane 组合下，MMSE
RSRP 小缓冲区的零拷贝 wrap 存在一个已有的分配/页取整边界问题；建议作为独立 upper-PHY 问题修复，
或在 WP4 结论中明确接受此已知项。

**范围说明**：上述基准覆盖 Metal/CPU 的 DFT 和 OFDM demodulator 路径；完整的 gNB 空口 lower PHY
端到端时延还需要 UHD/loopback 长腿和实际上行流量。当前 Mac 的网络/电台环境不具备 `gnb_loopback_n78.yml`
中旧的 `192.168.100.x` 地址条件，且重上行空口腿需要 radio 和 UE 流量；因此下表中的数字是离线基准，
不是空口回归结论。最终 fast-forward 前还需要确认是否要跑完整空口/loopback leg。

## 5. 祖先关系和差异检查

- `git merge-base --is-ancestor main HEAD`：通过。
- `git rev-list --left-right --count HEAD...main`：`4370 0`（HEAD 领先，main 侧落后 0）。
- 冲突标记检查：未发现 `<<<<<<<` / `=======` / `>>>>>>>`。
- `git diff --stat main..HEAD`：1606 个文件，预期为 Apple 分支相对上游的差异（lower/upper PHY、Metal、
  probe、macOS 兼容层、测试和文档等）。

## 6. 结论与未完成项

- CPU-only 默认配置构建、CLI 冒烟、祖先关系、离线 Metal/DFT/OFDM 基准和 Metal lower PHY 的
  loopback gNB 冒烟已完成；Metal lower PHY 路径在启动/接收链路中通过了 pipeline contract 检查。
- 未完成/待确认：
  - 完整 UE/上行流量的空口或 loopback 端到端时延腿（当前冒烟没有 PUSCH 流量）；
  - CPU-lower + GPU-upper lane 模式下 MMSE RSRP 32-byte 导出缓冲区的零拷贝 wrap 已知问题（文件与
    合并前相同，需决定是否作为独立 upper-PHY 修复）；
  - WP3 的许可证头/格式清理；
  - WP1b 的接收侧 Apple probe/lane-grid hook 和 `td_capture`（已记录为非阻塞遗留）。
- 在这些项确认之前，不把 `apple-silicon` fast-forward 到 follow-up 分支。
