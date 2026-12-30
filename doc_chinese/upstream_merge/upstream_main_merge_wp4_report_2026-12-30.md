# WP4 验收记录：默认配置、CLI、性能与最终检查

- 日期：2026-12-30
- 分支：原在 `sync/main-20261229-followups`；2026-12-30 fast-forward 后当前在 `apple-silicon`
- 当前代码验证基线：`418df343a2`（WP4 初测：WP1/WP2 + SCTP 测试修复 + MMSE RSRP 修复）；WP3
  的许可证/格式变更在 `976703ba00`，其全量测试与新增的 DU test-mode 流量腿也在该 tip 上执行。
  `e8fd0a0289` 仅修正 `expert_phy` 的帮助/冲突消息文本；该提交上 `du_low_phy_pipeline_test` 31/31
  和四种模式的 `--dryrun` 矩阵通过（macOS 与 Ubuntu）。
- 2026-12-30 代码 `a95fafd42d`（源码快照 `2f73a9d3b0`）已完成 macOS 与 Ubuntu 全量构建/CTest：
  macOS **13,745 tests, 0 failed**（719.08 s），Ubuntu **13,708 tests, 0 failed**（669.66 s）。
  证据：`doc_chinese/work_tmp/full_tests_20261230_receive_probe/`。CE 契约口径另用
  `cpu_gpu`+host-CE 无射频 test-mode 验证：`ce device estimates: 0 device, 77352 host -> OK`、
  `contract MET (4 of 7 applicable)`。随后 `15482136f9` 修复 `[ul_rx_wait_hop]` map 并增加回归
  测试，当前代码全量构建/CTest 已再次通过：macOS 13,746 tests（0 failed，642.71 s）、Ubuntu
  13,708 tests（0 failed，674.78 s）；证据在
  `doc_chinese/work_tmp/full_tests_20261230_slot_wait_fix/`。
- fast-forward 后：第 14/15 轮真实 UE gpu 验证完成；`47e5ff0b42` 修复 CE host-scalar，第 15 轮
  确认 `host device data crossings` 0、contract MET；该提交后 macOS/Ubuntu 全量测试通过
  （macOS 实际执行 13,746/13,762 注册项，Ubuntu 13,708/13,708）。详见测试记录 §2.14。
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

### 2.1 `expert_phy` 模式帮助与合法组合（2026-12-30）

手动运行手册：[`gnb_phy_pipeline_modes_runbook_2026-12-30.md`](gnb_phy_pipeline_modes_runbook_2026-12-30.md)；
真实 UE 测试结果记录：[`real_ue_mode_test_results_2026-12-30.md`](real_ue_mode_test_results_2026-12-30.md)。

检查编译产物的 `gnb --help` / `gnb expert_phy --help` 时发现帮助文本滞后于 resolver：
`--phy_pipeline` 的描述只列到 `gpu`，漏掉了 `npu`；`--pusch_receiver_backend` 仍把已退役的
`gpu + ai` 列为合法组合。`e8fd0a0289` 修正了这些说明和 `npu` 的冲突消息（运行行为不变）。

实际模式与组合（已由 `--help`、resolver 源码和 `--dryrun` 核对）：

| 目标 | 开关 | 说明 |
|---|---|---|
| CPU | `--expert_phy.phy_pipeline cpu` | 全模块 CPU/auto；任何 offload 都是冲突 |
| 逐模块 offload | `--expert_phy.phy_pipeline cpu_gpu` | `--pusch_dft_type`、`--pusch_channel_estimator_algo`、`--pusch_channel_equalizer_backend`、`--pusch_ldpc_decoder_type` 和可选的 `--device_resource_grid` 逐项选择 |
| fused GPU | `--expert_phy.phy_pipeline gpu` | CE/EQ/demapper 由 GPU lane 接管；DFT 默认 CPU，可加 `--pusch_dft_type metal` |
| depth-3 网络 | `--expert_phy.phy_pipeline npu` | 全 PHY 在 CPU/DSP，只有 learned depth-3 receiver 在 ANE；`npu` 隐含 `--pusch_receiver_backend ai` |

合法组合：

- `cpu`、`cpu_gpu`、`gpu` + `auto|classic`（经典接收机）；`cpu + ai`、`cpu_gpu + ai`、
  `gpu + ai` 均拒绝（后者的错误信息要求改用 `npu`）。
- `npu` + `auto|ai`（隐含 AI receiver）；`npu + classic` 拒绝；`npu` 下任何模块 offload 也拒绝。
- `--pusch_receiver_model` 接受编译后的 `.mlmodelc` 目录（不是 `.mlpackage`）；不传时使用构建默认模型。
  启动日志必须显示 `receiver=ai` 和 `AI ARM ACTIVE`；若为 `AI ARM INACTIVE` 或回退到 classic，
  该轮不是 depth-3 网络结果。

对运行方式有影响的两点：

- **cpu_gpu 的 soft demapper 没有独立开关。** 它跟随 channel equalizer：
  `--pusch_channel_equalizer_backend metal` 同时切换 EQ 和 demapper。若验收要求 demapper 独立于 EQ
  选择 CPU/GPU，当前 CLI 不提供这个能力。
- **depth-3 网络不是 `gpu + ai`。** 该组合自 2026-11-05 退役，当前正确入口是 `npu`。

代表性命令（`<cfg>` 为实际 radio 配置，例如当前含 192.168.0.106/192.168.0.231 地址的
`configs/pinned_mcs14.yml`）：

```bash
./build/apps/gnb/gnb -c <cfg> --expert_phy.phy_pipeline cpu
./build/apps/gnb/gnb -c <cfg> --expert_phy.phy_pipeline cpu_gpu \
  --expert_phy.pusch_dft_type metal
./build/apps/gnb/gnb -c <cfg> --expert_phy.phy_pipeline gpu
./build/apps/gnb/gnb -c <cfg> --expert_phy.phy_pipeline npu \
  [--expert_phy.pusch_receiver_model /path/to/model.mlmodelc]
```

已验证的 `--dryrun` 组合（均以 `configs/pinned_mcs14.yml` 为底稿）：`cpu`、`cpu_gpu` 的单模块
（`dft`/`ce`/`eq`/`ldpc`）与全开、`gpu`、`gpu + metal DFT`、`npu`、`npu + ai`、`npu + net`
全部退出 0；`gpu + ai`、`npu + classic`、`npu + metal` 全部退出 1 并打印明确冲突。
`du_low_phy_pipeline_test` 在 macOS 与 Ubuntu 上均 31/31 通过。

手动运行时的启动核对点：

- `[phy_pipeline] mode=cpu|cpu_gpu|gpu|npu ...` 及其有效的模块 backend；
- `gpu` 的 `fused=yes`，`npu` 的 `receiver=ai`；
- `[pusch_receiver] backend=ai: AI ARM ACTIVE ...`（depth-3）；
- 真实 UE 的 RACH/attach 和 PUSCH `crc=OK`。

2026-12-30 已用真实商用 UE 完成 CPU、`cpu_gpu` 空模块控制臂、DFT Metal、CE MMSE Metal、
EQ/demapper Metal、LDPC Metal、全模块 Metal + device grid、fused GPU、fused GPU + DFT/LDPC Metal、
depth-3 AI `npu`、显式 CPU + vDSP-off（`OCUDU_DFT_BACKEND=generic`）十一轮功能测试及第 12 轮
host assembly 修复复验（UE 附着、ping、PUSCH CRC-OK 均有结果；逐轮结果见
[`real_ue_mode_test_results_2026-12-30.md`](real_ue_mode_test_results_2026-12-30.md)）。CPU 轮曾发现
`host sample assembly` contract 失败；第 12 轮修复复验为 4,516,568/4,516,568 symbols 原地读取、
0 copied、contract MET（`a3a82b86df`）。四个目标模式及 `cpu_gpu` 各单模块/全模块 arm、fused GPU
各变体均已有真实 UE 功能记录。


## 3. 全量测试基线

- macOS：在 WP2 代码 `f87edc3b35` 上 `13745 tests, 0 failed`（597.66 s）；MMSE RSRP 修复
  `418df343a2` 后再次全量构建/测试：`13745 tests, 0 failed`（560.61 s）；WP3 代码 tip
  `976703ba00` 上再次全量：`13745 tests, 0 failed`（870.26 s，见 WP3 报告）。
- Ubuntu：在 WP2 代码 `5e32e421e5` 上 `13708 tests, 0 failed`（675.93 s）；`f87edc3b35` 的 SCTP
  测试修复后重跑 `sctp_network_gateway_test`，57/57 通过。最终代码 `418df343a2` 上再次全量构建/测试：
  `13708 tests, 0 failed`（664.11 s）；WP3 代码 tip `976703ba00` 上再次全量：`13708 tests, 0 failed`
  （683.45 s，见 WP3 报告）。
- **代码 `a95fafd42d`（源码快照 `2f73a9d3b0`）**：macOS **13,745 tests, 0 failed**
  （719.08 s）；Ubuntu **13,708 tests, 0 failed**（669.66 s）。测试包含 host sample assembly、
  接收侧 probe/continuity、CE 契约和 PUSCH 相关新增单测；日志在
  `doc_chinese/work_tmp/full_tests_20261230_receive_probe/`。`15482136f9` 后的全量构建/CTest
  已通过（macOS 13,746 / Ubuntu 13,708，0 failed），证据见
  `doc_chinese/work_tmp/full_tests_20261230_slot_wait_fix/`。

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

### 4.2 MMSE RSRP export-ring 修复

在只改 `--pusch_dft_type auto`（lower PHY 为 CPU DFT，upper PHY GPU lane）的兼容性冒烟中，MMSE engine
曾报了一条 `zero-copy wrap of the exported buffer ... (32 bytes) failed`，使 `zero-copy wraps`
contract 显示 1 次 failures。定位到 `port_channel_estimator_metal_mmse_impl.cpp` 的 RSRP 导出环：
它以 `alloc_aligned` 分配了 page-aligned 但只有 256 bytes 的缓冲区，且没有在 engine 构造时通过
`reserve_shared_buffer()` 预留，而 `wrap_no_copy()` 按整页映射，导致 32-byte 导出请求失败。

修复提交 `418df343a2`：

- `gpu_rsrp` 改用 `alloc_aligned_pages<float>()`（页取整分配）；
- engine 初始化时对整个 RSRP ring 调用 `reserve_shared_buffer()`。

修复后的验证：

- `port_channel_estimator_metal_mmse_unit_test`：全部通过。
- 同一个 `--pusch_dft_type auto` 的 CPU-lower + GPU-upper lane loopback：`contract MET (3 of 7 checks
  applicable)`，`zero-copy wraps: 16 creates / 0 failures`，`host sample assembly` OK。
- Metal lower PHY loopback（`--pusch_dft_type metal`，当前网络地址 192.168.0.106/192.168.0.231）：
  `rx=metal (GPU) tx=cpu`，`[ul_host] symbols=411236 in_place=411236 ... assembled=0`，`contract MET
  (4 of 7 checks applicable)`，`zero-copy wraps` 0 failures，`host sample assembly` OK。
- 修复后的 macOS 全量测试：`13745 tests, 0 failed`（560.61 s）。

该问题在修复前存在于合并前 backup 分支（该文件当时与当前逐字节相同），不是 WP1/WP2 lower PHY 改动
引入的；现在作为 WP4 发现的上层 PHY 问题一并修复。

### 4.3 DU test-mode 合成 PUSCH 流量腿

为验证 lower PHY/DFT/通道估计在真实 PUSCH grant 下是否工作，给 loopback 配置追加了 O-DU high 的
内置 `test_mode`（1 个 test UE，`pusch_active: true`、`pdsch_active: true`），在 WP3 代码 tip
`976703ba00` 上运行 45 秒：

```yaml
test_mode:
  test_ue:
    rnti: 0x44
    ri: 1
    cqi: 15
    nof_ues: 1
    pusch_active: true
    pdsch_active: true
```

运行参数为 `--expert_phy.phy_pipeline gpu --expert_phy.pusch_dft_type metal`。test mode 自动启用
no-core，并成功注入 F1 Setup/RRC Setup；日志确认 `TEST_MODE: All 1 UE(s) established`。

结果：

- `[ul_host] symbols=1220422 in_place=1220422 ... assembled=0`；
- `metal_stats dft`: `commits=52297 transforms=52297 radio_inputs=365988 wrap_copies=0
  radio_zero_copy=365988`，即 lower PHY Metal DFT 在 PUSCH 流量下实际运行；
- `PUSCH hops=26140`；`ce device estimates=313680, host=0`；
- `[phy_pipeline] dft radio inputs`：418285 个 transform 全部通过两个 submit 路由，host copy=0；
- `zero-copy wraps`：0 failures；`host sample assembly` 100% in-place；`cfo compensation` OK；
- contract 6/7 适用检查通过，**`host device data crossings` FAILED**：78420 次 host read
  （313680 bytes），全部是 CE 的 `cfo scalar` / `pilots power scalar` / `sigma2 scalar`，
  每 hop 3 次。当前代码的 `host_reads_device_scalars()` 默认就是开启（为 AI/CPU 路径的噪声方差
  正确性，2026-11-01 修正），设计文档/历史 session handoff 也把默认配置下的这条记为 7/8 的
  预期失败；它不是 WP1 lower PHY 改动引入的。

限制：该 test mode 是 PHY/MAC 合成负载，不是完整 E2E 基准。因为 loopback 没有真实 UE，PUSCH
日志全部 `crc=KO`（LDPC 迭代 6 次），所以 `[ul_pipeline]` 没有 CRC-OK 样本，不能作为带 UE 的吞吐/
时延验收。它证明了 lower PHY/DFT/CE 在 PUSCH grant 下正常工作，但不能替代完整的真实 UE/radio
性能腿。后续 11 轮真实 UE 功能测试及第 12 轮 host assembly 修复复验见
[`real_ue_mode_test_results_2026-12-30.md`](real_ue_mode_test_results_2026-12-30.md)；功能腿已覆盖，
host sample assembly 已通过，性能异常仍未关闭。

**范围说明**：上述基准覆盖 Metal/CPU 的 DFT 和 OFDM demodulator 路径；完整的 gNB 空口 lower PHY
端到端时延还需要 real UE/radio 长腿。当前 loopback 使用的是本地地址副本（当前 Mac 地址
192.168.0.231，核心地址 192.168.0.106；原配置的 `192.168.100.x` 地址已不在当前网络）。维护者已要求
在本机用真实 UE/radio 确认四种模式的 CRC-OK 端到端结果。2026-12-30 的 11 轮真实 UE 测试及第 12 轮
host assembly 复验及第 13 轮接收侧 probe 回归已覆盖 CPU、`cpu_gpu`、fused GPU、depth-3 `npu`
功能腿（含显式 CPU/vDSP-off 和各模块 arm）；结果及性能异常见
[`real_ue_mode_test_results_2026-12-30.md`](real_ue_mode_test_results_2026-12-30.md)。功能腿、
host sample assembly、接收侧 probe/continuity、CE 契约口径和当前代码全量测试均已通过；
CE host-scalar 已在 `47e5ff0b42` 修复，并由 fast-forward 后第 15 轮真实 UE 验证为 0 reads/0 writes、
contract MET；CRC-KO 与延迟观测按用户决定仅记录、post-FF 继续关注。

### 4.4 `npu` 模式的 runtime 预检（DU test-mode，合成流量）

在真实 UE 腿之前，在 `e8fd0a0289`（相对 `976703ba00` 仅帮助/错误文本变化）的构建上，看了一次
`npu` 模式的启动与 PUSCH 处理。使用与 §4.3 相同的实时 loopback 配置（`test_mode` 内置 test UE，
无真实 radio、无核心），命令为：

```bash
./build/apps/gnb/gnb -c <loopback test-mode cfg> --expert_phy.phy_pipeline npu
```

结果：

- 启动模式行确认 `mode=npu fused=no device_grid=no`、`receiver=ai`；
- AI arm 绑定成功：`AI ARM ACTIVE over 4 model(s)`，默认模型为
  `lib/phy/upper/ai_signal_processors/depth3/ai_assets/depth3_ceb36_e120d_1128/CeB36_e120d.mlmodelc`，
  覆盖 QPSK/16QAM/64QAM/256QAM，geometry 612 subcarriers；七个窄带 bucket 已绑定
  108/180/252/324/396/468/540 subcarrier；启动日志的 `1 path(s) did not load` 是
  `buckets/base_w612.mlmodelc` 未提供，而 root 的 `CeB36_e120d.mlmodelc` 本身就是 612-subcarrier
  满带模型，不是缺失资产；
- 40 秒内 `TEST_MODE: All 1 UE(s) established`，共 17,275 个 PUSCH hop、806,960 symbols，
  PUSCH 全部 `crc=KO`（0 个 `crc=OK`）；
- AI 路径对每次 reception 都报
  `input plane was refused: the reference amplitude is not usable ...`，并在 `OCUDU_DEPTH3_FALLBACK=none`
  （`npu` 的 PURE 语义）下直接擦除、不回退 classical；消息按 1k/2k...计数，最后可见计数已达 17,000；
- 启动/处理期间没有 crash，shutdown 契约报告正常输出；`host sample assembly` 806,960/806,960 OK，
  `cfo compensation` OK，`depth3_receiver` 的 host grid reads 被计入（34,550 次）。

结论边界：该预检证明 `npu` 模式会把 AI receiver 真正绑定并在 PUSCH 路径上执行（不是只解析 CLI），
但 test-mode 的合成 PUSCH 没有真实 UE 上行，AI 输入平面无法建立参考幅度，不能验证 AI 解码或
CRC-OK。它是真实 UE 腿前的 runtime 预检，不替代 §4.3 的限制说明和真实 UE/radio 验收。
后续第 10 轮真实 UE 的 `npu` 功能测试已完成（见测试记录）。用户 2026-12-30 明确：`npu` 为
PURE、策略性拒收默认关闭，性能以最终 CRC-KO 衡量，不要求 AI reception 覆盖率/拒绝率统计。
`buckets/base_w612.mlmodelc` 的缺失是满带 root 模型与窄带 bucket 的分工，不是模型包缺失。


## 5. 祖先关系和差异检查

- `git merge-base --is-ancestor main HEAD`：通过。
- `git rev-list --left-right --count HEAD...main`：`4372 0`（在代码 tip `418df343a2` 上；后续文档提交会继续增加 HEAD 侧计数，main 侧仍为 0）。
- 冲突标记检查：未发现 `<<<<<<<` / `=======` / `>>>>>>>`。
- `git diff --stat main..HEAD`：1606 个文件，预期为 Apple 分支相对上游的差异（lower/upper PHY、Metal、
  probe、macOS 兼容层、测试和文档等）。

- **全量测试（CE host-scalar 修复后）**：`47e5ff0b42` 后 macOS CTest 注册 13,762 项（16 项
  DISABLED，实际执行 13,746 项全部通过，609.74 s）；Ubuntu 13,708/13,708（676.57 s）。
  证据：`doc_chinese/work_tmp/full_tests_20261230_ce_host_scalar_fix/`。

## 6. 结论与未完成项

- CPU-only 默认配置构建、CLI 冒烟、祖先关系、离线 Metal/DFT/OFDM 基准和 Metal lower PHY 的
  loopback gNB 冒烟已完成；DU test-mode 合成 PUSCH 流量腿已验证 lower PHY/DFT/CE 在真实 grant
  下工作（CRC 全为 KO，属于合成流量历史结果）。2026-12-30 的 13 轮真实 UE 功能测试及第 13 轮
  接收侧 probe 回归已完成；功能腿、host sample assembly、接收侧 probe/continuity、CE 契约口径
  和当前代码全量测试均已通过；性能异常、CE host-scalar crossing 和残余 probe 决策仍未关闭。
- CPU-lower + GPU-upper lane 的 MMSE RSRP 零拷贝问题已在 `418df343a2` 修复并验证；修复后的
  loopback 与 MMSE 单测均通过。
- 已知默认行为：GPU mode 下 CE 的 host scalar 回读使 `host device data crossings` 为 7/8 的预期
  FAILED（当前代码默认 host scalar 开启）。已对照备份 `d3ae697288`：同样的
  `host_reads_device_scalars` 和三处 host scalar 读取点、以及该 contract 检查都已存在，因此
  不是 WP1/merge 回归。
- `expert_phy` 的 CLI 帮助已在 `e8fd0a0289` 修正：四种模式（`cpu`/`cpu_gpu`/`gpu`/`npu`）与
  `--pusch_receiver_backend` 的合法组合现与 resolver 一致，depth-3 网络使用 `npu`；`cpu_gpu`
  下 demapper 无独立开关、跟随 equalizer 的限制已记录。`--dryrun` 模式矩阵和 pipeline 单测通过。
- `npu` 模式已在 test-mode 合成流量上做过 runtime 预检：AI arm 绑定并覆盖四种调制，17,275 个 PUSCH
  hop 均被实际尝试；合成测试信号没有可用参考幅度，输入平面因无有效参考幅度而无法组装
  （物理失败），全部 `crc=KO`；这不是策略性拒收。后续第 10 轮真实 UE `npu` 功能测试已完成（见测试记录）；AI arm 的覆盖率统计不作为
  性能验收项，`npu` 性能以最终 CRC-KO（以及 ping/延迟）为准。
- WP3 的许可证头/格式清理已完成（`7a30376f1a`、`976703ba00`），93 个位于 `lib/` 的已定型
  生成资产补了 sidecar（`47c8d6b9c2`）；25 个第三方参考 PDF 和 1 个 doc_chinese WIP `burn`
  按维护者决定不补 OCUDU 许可证并从 annotate 排除（见 WP3 报告）。
- 后续状态（2026-12-30 晚）：
  - CPU、CPU_gpu 单模块/全模块 arm、fused GPU 变体、depth-3 `npu` 均已测，host sample assembly
    已在第 12 轮复验通过（见测试记录）；
  - CE host-scalar crossings：非遗漏；`47e5ff0b42` 已修复，并经无射频 test-mode + 第 15 轮真实 UE
    验证（`host device data crossings` 0、contract MET）；
  - CRC-KO 率/延迟观测：按用户决定记录，post-FF 继续关注；
  - WP1b 的接收侧 probe/lane_grid/`td_capture`/rx stats/continuity 已补（`75710a50bd`、
    `a95fafd42d`）并有 test-mode 和第 13 轮真实 UE 验证（`[ul_pipeline] samples=7374`、
    continuity 0 gaps、contract 4/7）；`15482136f9` 修复 `[ul_rx_wait_hop]` map，第 14/15 轮
    真实 UE 验证计数闭合；`metrics_enabled` 为 upstream 移除配置，非遗漏。
- `apple-silicon` 已完成 fast-forward 并切回 `apple-silicon`；post-FF 功能修复与验证记录见计划
  §0 和测试记录 §2.14。
