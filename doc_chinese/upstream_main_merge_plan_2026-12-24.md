# 上游 main 合入 apple-silicon：可行性分析与执行计划

- 日期：2026-12-24
- apple-silicon：`7873883a3c`（与 `origin/apple-silicon` 相同）
- 本地 main：`4baf426001`（已通过 `git fetch origin main:main` 从 `920f88c76a` 快进）
- merge-base：`920f88c76a`（2026-09-30，`phy: optimize lower PHY demodulation`）
- 上一次上游合并：`d784ea5711`（2026-10-08），当时合并了 458 个上游提交、1150 个文件、30 个冲突。

> 本计划只做分析和试算，没有改动 apple-silicon，也没有修改工作区里已有的未提交文件。

## 0. 结论

**可合，建议按一次正式集成来做，不要当成普通的“解 74 个冲突就结束”。**

- 上游新增 1653 个提交、6645 个文件，但其中很大一部分是 ASN.1 重写和全仓库许可证头迁移，和 Apple 自定义代码的交集集中在 `lib/phy`。
- 两侧都改过的文件 290 个，实际冲突 74 个；其中 71 个内容冲突、2 个 modify/delete、1 个 add/add。上一次是 30 个冲突，这次约 2.5 倍。
- 真正的风险不是冲突数量，而是 **文本上干净、语义上冲突** 的几处：lower PHY 的缓冲所有权/并发模型、DFT 接口、amplitude controller 删除、SCTP 的 EOF/ABORT 路径、metrics service 重写、以及新引入的许可证头策略。
- 粗略工作量：机械冲突 0.5–1 人日；lower PHY/DFT/config 的语义适配 2–4 人日；macOS/Linux 构建与测试 1–2 人日；性能回归 1 人日；许可证头与格式约 0.5 人日。合计约 **5–10 人日**，不含 CI 等待。若只看“树能合上”，1 天内可以做到，但远达不到可验收状态。

## 1. 当前状态与数据

| 项目 | 数值 |
|---|---:|
| main 相对 merge-base 的提交数 | 1653（线性历史，无 merge commit） |
| main 改动文件数 | 6645 |
| main 增/删行数 | +707,014 / -880,941 |
| apple-silicon 相对 merge-base 的提交数 | 4352 |
| apple-silicon 改动文件数 | 1604 |
| apple-silicon 增/删行数 | +958,808 / -1,704 |
| apple-silicon 相对 merge-base 新增文件 | 1313 |
| 两侧都改过的文件 | 290 |
| 实际冲突文件 | 74 |
| 其中 apple 改动 ≤5 行的共享文件 | 68（多为 macOS 可移植性补丁，合并后需要逐项复核） |

`main` 的主要变化（按提交主题粗分）：

- `sched` 184、`cu_cp` 98、`phy` 76、`ci` 67、`cuda` 58、`apps` 45、`tests` 44、`ofh` 40。
- ASN.1 表驱动重写：`1a555079d3`，319 个文件，+464,778 / -646,900，删除 `include/ocudu/asn1/asn1_utils.h` 和 `lib/asn1/asn1_utils.cpp`，改用 `asn1::pack/unpack/to_json` 和新的运行时头文件。
- 许可证头迁移：`c4ff58c591`，6122 个文件各加一行 `SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors`。
- lower PHY 并发与所有权：`5d4ab965e5`、`99b19c8333`、`4ced5a9f3e`、`c03daea088`、`65c49a7c50`。
- 下变频/调制器重构并移除 amplitude controller：`89d1ef3985`。
- baseband IQ metrics 从 lower PHY 移到 radio metric decorator：`64c968ba1b`。
- DFT 接口与工厂：`120d791cba`，`dft_processor` 增加纯虚 `run(span<ci16_t>)`，删除独立的 `dft_processor_ci16` 类型与 AVX2 实现，工厂改为 `create_dft_processor_factory(type)`，新增 `--dft_factory`（`auto/hwy/fftw/fftz/generic` 等）。
- CUDA 相关 58 个提交，以及 resource grid / PRACH buffer 的数据视图接口。
- metrics service 重写：`935dbdd6f2`，改为基于 channel 的收集方式。

## 2. 可行性判断

### 2.1 支持合并的事实

1. 自定义代码和上游新增代码的重叠面有限：mesh 之外，main 的 CUDA、ASN.1 重写、调度器、NTN、PDCP 等大部分改动都不在 Apple 的修改区。
2. 74 个冲突中有 53 个在非测试代码，21 个在测试；冲突类型以“两边各自加了一段代码”和“上游重构、Apple 加挂点”为主，没有目录/文件类型冲突。
3. 上一次 30 个冲突的合并已经证明 SCTP/usrsctp、DFT/Metal、CUDA 资源的共存模式可以维持。
4. 上游本次把 buffer pool 做成引用计数（`4ced5a9f3e`），正好覆盖了 Apple `rx_buffer_handle` 原来解决的问题，长期看是减少分歧的机会。

### 2.2 不能只看冲突数的原因

`git merge-tree` 显示冲突 74 个，但以下文件会被 git 自动合并，仍需人工审查：

| 文件 | Apple 改动行数 | main 改动行数 |
|---|---:|---:|
| `lib/phy/lower/modulation/ofdm_demodulator_impl.cpp` | 739 | 1 |
| `lib/phy/upper/channel_processors/pusch/pusch_demodulator_impl.cpp` | 686 | 3 |
| `lib/phy/upper/signal_processors/channel_estimator/port_channel_estimator_average_impl.cpp` | 686 | 1 |
| `apps/services/worker_manager/worker_manager.cpp` | 92 | 238 |
| `lib/scheduler/common_scheduling/ra_scheduler.cpp` | 15 | 361 |
| `lib/scheduler/ue_scheduling/grant_params_selector.cpp` | 25 | 299 |
| `lib/phy/upper/channel_coding/ldpc/ldpc_decoder_impl.cpp` | 120 | 195 |
| `lib/gateways/udp_network_gateway_impl.cpp` | 8 | 178 |
| `CMakeLists.txt` | 158 | 98 |

另外，main 删除的多个头文件/类型会影响 Apple 的修改，例如：

- `amplitude_controller` 整个目录被删除，main 改用 `gain_backoff_dB`；Apple 的 `lower_phy_configuration` 和 `ru_sdr_config_translator` 仍在用 `amplitude_config`。
- `lower_phy_configuration::are_metrics_enabled` 针对的 lower PHY 功率/削波 metrics 已被 main 搬到 radio metric decorator。
- Apple 的 `dft_processor_metal` / `dft_processor_vdsp` 只实现了 `run()`，没有 main 新加的纯虚 `run(span<ci16_t>)`，合并后必然需要补实现。
- `generic_functions_factories` 的冲突版本里还保留了 `dft_processor_ci16.h` 的 include 和旧工厂，必须按 main 的删除处理。
- Apple 为旧 `asn1_utils` 做的 libc++ 修补（`constexpr`、强类型 switch）不能直接搬进新的 ASN.1 运行时，只能先删除旧文件，再在新接口上验证 Apple Clang/libc++。

## 3. 冲突分布

冲突类型：

- content：71
- modify/delete：2（`include/ocudu/asn1/asn1_utils.h`、`lib/asn1/asn1_utils.cpp`）
- add/add：1（`tests/unittests/phy/lower/processors/baseband_cfo_processor_test.cpp`）

按目录：

| 目录 | 冲突文件数 |
|---|---:|
| `lib/phy` | 19 |
| `tests/unittests` | 16 |
| `include/ocudu` | 9 |
| `apps/units` | 7 |
| `lib/gateways` | 4 |
| `tests/integrationtests` | 3 |
| `lib/radio` | 3 |
| `tests/benchmarks` | 2 |
| `lib/scheduler` | 2 |
| `lib/ru` | 2 |
| `apps/services` | 2 |
| `lib/rrc`、`lib/du`、`lib/asn1`、`apps/gnb`、`.gitignore` | 各 1 |

冲突块最多的文件（>=5 个 hunk）：

| 文件 | hunk 数 |
|---|---:|
| `lib/phy/lower/lower_phy_baseband_processor.cpp` | 7 |
| `lib/phy/lower/processors/uplink/uplink_processor_impl.cpp` | 7 |
| `lib/phy/upper/channel_processors/pusch/pusch_processor_impl.cpp` | 6 |
| `lib/gateways/sctp_network_server_impl.cpp` | 6 |
| `tests/unittests/phy/lower/processors/uplink/uplink_processor_notifier_test_doubles.h` | 5 |
| `lib/phy/lower/processors/uplink/puxch/puxch_processor_impl.h` | 5 |
| `apps/units/flexible_o_du/split_8/helpers/ru_sdr_config_translator.cpp` | 5 |

完整 74 个冲突文件见附录。

## 4. 需要先拍板的设计决策

### 4.1 DFT/FFT 两套配置的合并

两边各自新增了一个 DFT 配置入口：

- main：`--dft_factory`（`auto/hwy/hwy:<arch>/fftw/fftw_fast/fftw_slow/fftz/generic`），同时影响 upper PHY 和 lower PHY 的 DFT 工厂。
- apple：`expert_phy --pusch_dft_type`（`auto/cpu/metal/gpu`）以及 `lower_phy_configuration::dft_processor_type`（`cpu/metal`），描述的是“CPU 还是 Metal”。

**建议**：保留两个概念，但明确职责和优先级：

- `--dft_factory`：CPU DFT 的具体实现选择，默认 `auto`。
- `--pusch_dft_type`：uplink 是否走 Metal 的开关，保留 `auto/cpu/metal`（`gpu` 作为 `metal` 的兼容别名）。
- 当 uplink 选择 CPU 时，lower PHY 的 DFT 类型必须解析为 `--dft_factory` 的值或 `auto`，不能继续把字面量 `"cpu"` 传给 main 的 `create_dft_processor_factory()`（该工厂不认 `"cpu"`）。
- 统一所有 schema/validator 的取值表，并写清冲突组合（例如 `--phy_pipeline gpu` 与 `--pusch_dft_type cpu` 的判定）。
- `dft_processor_metal`、`dft_processor_vdsp` 补上 `run(span<ci16_t>)`；`dft_processor_ci16` 相关的 include、工厂和 benchmark 按 main 删除。

### 4.2 lower PHY 的缓冲所有权与并发

main 的新模型：

- `uplink_processor_baseband::process(baseband_gateway_buffer_ptr, timestamp)`；
- `baseband_gateway_buffer_pool` 已经是引用计数；
- puxch 支持并发符号处理，停止改为 `request_stop()` / `wait_stop()` 和 stop token。

Apple 的模型：

- `process(..., uplink_processor_baseband::rx_buffer_handle owner)`；
- 自定义 `rx_buffer_handle = shared_ptr<baseband_gateway_buffer_dynamic_aligned>`；
- 自己的 Metal lane、命令缓冲和 probes。

**建议**：以 main 的 `baseband_gateway_buffer_ptr` 和 stop 模型为准，删除 Apple 的 `rx_buffer_handle` 传递，把原来的生命周期需求映射到引用计数指针；Apple 的 Metal/probe 逻辑挂到 main 的并发模型上。需要单独确认“谁负责调度符号”，避免 main 的 puxch 并发和 Apple lane 各自起一套线程。

### 4.3 amplitude controller 和 metrics 迁移

main 已删除 amplitude controller，改成 `gain_backoff_dB`；baseband IQ metrics 也已移到 radio metric decorator。Apple 目前：

- `lower_phy_configuration` 还有 `amplitude_config` 和 `are_metrics_enabled`；
- `ru_sdr_config_translator` 还在给 `out_cfg.amplitude_config` 赋值。

**建议**：采用 main 的 `gain_backoff_dB` 和电台层 metrics 模型；从 lower PHY 配置中移除 `amplitude_config` 和 `are_metrics_enabled`，保留应用层 `ru_sdr.amplitude_control` 和 `enable_ru_metrics`。如果 Apple 还有针对 lower PHY 的统计需求，改为在 radio metric decorator 上实现，不要保留已删除的测量路径。

### 4.4 ASN.1

**建议**：直接接受 main 的删除。不要保留 `asn1_utils.h/.cpp` 作为兼容层，也不要把 Apple 原来那几处 libc++ 修补原样搬过去。先合并，再在 Apple Clang/libc++ 下编译 `asn1`、`rrc`、`f1ap`、`ngap` 等测试；如果新生成代码仍触发 `constexpr`/强类型枚举问题，只把最小修补加到新的 `asn1_*.h` 运行时文件中。

### 4.5 SCTP 的 EOF/ABORT

main 把 EOF/ABORT 统一成带 `snd_flags` 的 `sendmsg + sctp_sndinfo`。Apple 有 `sctp_socket_backend` 抽象（Linux 内核 SCTP 和 macOS usrsctp 两套实现）。

**建议**：扩展现有 backend 接口，传入 `snd_flags`（或提供 `send_eof`/`send_abort`）；Linux backend 采用 main 的 `sendmsg` 实现，usrsctp backend 用 usrsctp 的 send API 表达 ABORT/EOF。保留上一轮合并得到的 DTLS 分支逻辑，并在 macOS 与 Linux 上分别跑 SCTP 网关测试。

### 4.6 metrics service 与 CLI

- main 的 `metrics_manager` 改为 channel-based，Apple 在旧构造函数里加的 `names + logger` 参数不能直接保留。
- main 近期重写了大量 CLI 选项描述（布尔项统一成 `Enable X`、去掉重复的值列表等），Apple 的 Metal/pipeline 选项需要按同样风格描述。

**建议**：把 Apple 的指标名字/日志需求迁移到新的 channel API（channel 本身有名字）；CLI 采用 main 的格式规范，同时保留 Apple 的 `phy_pipeline`、`device_resource_grid`、`pusch_*` 选项，并补充组合校验测试。

### 4.7 许可证头

main 的新策略是把 `Copyright (C) 2026 OCUDU contributors` 加进每个文件（`c4ff58c591` 改了 6122 个文件）。Apple 新增的 1313 个文件里有 941 个是文本文件，目前 **0 个**带这行新头。

**建议**：把“许可证头迁移”单独做成一个机械提交，不要混进冲突解决提交。运行 `.gitlab/ci/static/annotate_headers.sh -s`（或仓库当前的等效检查），确认 `CONTRIBUTORS.md` 中的署名规则，再决定 Apple 自研文件是补 `OCUDU contributors` 行还是保留单独的 `Jiacheng Wang` 版权行。这个决定需要维护者确认，但它会影响 CI 和后续每次合并。

### 4.8 macOS 可移植性

上游没有 `macos_compat`，也没有 macOS 专用构建分支。Apple 在 290 个共享文件里有 68 个是 ≤5 行的补丁，例如：

- `lib/rrc/metrics/rrc_du_metrics_aggregator.h` 的 `end()->second` 越界修复；
- `include/ocudu/adt/blocking_queue.h`；
- `lib/support/executors/unique_thread.cpp`；
- `lib/support/network/io_timer_source.cpp`；
- `lib/gateways/sctp_socket.cpp`、`udp_network_gateway_impl.cpp`；
- `apps/services/worker_manager/worker_manager.cpp`；
- 各个 CMake 中的 macOS skip / Metal 目标。

**建议**：合并后做一次“Apple 小补丁盘点”，确认没有在冲突解决时丢掉；上游新代码中若出现 Linux-only 调用或 libc++ UB，再补进 `macos_compat` 或 `#if __APPLE__`。

## 5. 执行计划

### 5.1 准备与冻结（开始前）

```bash
# 记录当前状态
git status --short
git rev-parse HEAD main origin/main

# 备份 apple-silicon 当前状态
git branch backup/apple-silicon-pre-main-20261224 7873883a3c

# 把本机实测用的 tracked 配置改动收起来，避免混进 merge commit。
# 不要用 -u：work_tmp/models 下约 54 MB 的模型产物不应进入这次合并。
git stash push -m "local bench config before main sync" -- configs/pinned_mcs*.yml

# 可选：决定 pinned_mcs27.yml 和 gnn_ldpc_real_5g_deployment_plan.md 是否单独提交；
# 不要提交 doc_chinese/depth3_llr_ai/work_tmp/models/ 下的模型。
```

在动手前先跑一次当前分支的基线构建和测试，保存结果。建议至少记录 `ctest` 输出、已有的 macOS skip 列表和 Metal 相关目标状态。当前 `build/CMakeCache.txt` 里已经有一批 Apple 专用开关（`ENABLE_METAL_DFT/EQUALIZER/LDPC/...`、`ENABLE_DEPTH3_AI`、`ENABLE_FLOW_PROBES=ON`、`ENABLE_ARMPL=ON` 等），后续配置要沿用这些开关，或明确记录关闭了哪些。

### 5.2 建集成分支并试合

```bash
git switch -c sync/main-20261224 apple-silicon

# 先看冲突全貌（不写工作区）
git merge-tree --write-tree --name-only --messages apple-silicon main

# 真正开始合并，先不提交
git merge --no-ff --no-commit main
git status --short
```

`git merge` 会使用本地 `main`（`4baf426001`）。不要改成 `git rebase main`：4352 个 Apple 提交会被重写，`origin/apple-silicon` 需要 force-push，也会破坏已有的两次合并历史和后续 merge-base。

### 5.3 按层次解决冲突

建议顺序如下；每完成一层就先做一次局部 `cmake --build`，不要等 74 个全部解完再编译。

1. **构建与元数据**
   - `.gitignore`：合并两边规则，保留 Apple 的 `doc_chinese` 策略、`/build/`、`CLAUDE.local.md` 等。
   - 根 `CMakeLists.txt`、`lib/du/CMakeLists.txt`、各测试 CMake：取并集。重点确认 Apple 的 Metal/macOS 目标仍然存在，且 main 新加的 CUDA 目标在 macOS 上仍可关闭。
   - 所有冲突 CMake 中不能保留已经删除的源文件（尤其是 `dft_processor_ci16_avx2.cpp` 和 amplitude controller 相关目标）。

2. **ASN.1 / 被删除的类型**
   - 删除 `include/ocudu/asn1/asn1_utils.h`、`lib/asn1/asn1_utils.cpp`。
   - 删除 Apple 对旧 `dft_processor_ci16` 的 include/工厂引用，按 main 的新 `dft_processor` 接口处理。
   - 检查 merge 结果里是否还有指向 main 已删除头文件的 include（目前试算只剩下 ASN.1 和 `dft_processor_ci16.h` 两处）。

3. **lower PHY 与 puxch**
   - 采用 main 的 `baseband_gateway_buffer_ptr`、`request_stop/wait_stop` 和 puxch 并发模型。
   - 删除 `uplink_processor_baseband::rx_buffer_handle` 相关参数、成员和测试夹具；保留 Apple 的 probe、统计和 Metal lane 挂点。
   - 处理冲突文件：
     - `lib/phy/lower/lower_phy_baseband_processor.{h,cpp}`
     - `lib/phy/lower/processors/uplink/uplink_processor_impl.{h,cpp}`
     - `lib/phy/lower/processors/uplink/puxch/puxch_processor_impl.{h,cpp}`
     - `include/ocudu/phy/lower/processors/uplink/uplink_processor_baseband.h`
     - `include/ocudu/phy/lower/processors/uplink/puxch/puxch_processor_baseband.h`
     - `lib/phy/lower/lower_phy_factory.cpp`、`lib/phy/lower/lower_phy_impl.h`、`lib/phy/lower/processors/resource_request_pool.h`
   - 确认停止、重入和 buffer 生命周期：main 的新测试覆盖并发符号；Apple 的 Metal 侧不能持有已经归还的 buffer。

4. **DFT / OFDM / PUSCH / LDPC**
   - `dft_processor.h`：保留 main 的 `run(span<ci16_t>)` 和 Apple 的批量/异步/grid-write 扩展。
   - `generic_functions_factories.{h,cpp}`：按 main 的新工厂重写，再补 Apple 的 metal/vdsp 创建逻辑；不要保留 `dft_processor_ci16_factory`。
   - `dft_processor_metal` / `dft_processor_vdsp` 补新纯虚方法；Metal 的 `run_batch`、async、grid-write 语义不能因为基类变化而丢失。
   - `pusch_processor_impl.cpp`、`pusch_processor.h`、`pusch_processor_pool.h`、装饰器、`pusch_processor_notifier_adaptor.h`：采用 main 拆分后的 common/UE 参数和新数据标志，重新挂 Apple 的 stats/probe。
   - `ldpc_decoder_impl.h`：main 把内核改为 driver template，Apple 的 `count_unsatisfied_checks()` 和环境变量开关需要继续保留并适配新模板。
   - `upper_phy_factories.cpp`、`uplink_processor_impl.cpp`、`demodulation_mapper_impl.cpp`：按 main 的新接口编译。
   - resource grid / 设备视图：main 新增 CUDA 可见数据视图，Apple 有 `resource_grid_device_view`；先保证语义不重叠、接口能编译，不在本次合并里做大规模重构。

5. **SCTP / 网关 / 电台**
   - `sctp_network_server_impl.cpp`、`sctp_network_client_impl.cpp`、`sctp_network_gateway_common_impl.cpp`：按 main 的 `snd_flags` 路径，同时保留 Apple 的 backend 抽象和 DTLS 路径。
   - `udp_network_gateway_impl.h`、`radio_difi_udp_socket.cpp`、两个 ZMQ channel：保留 macOS 的 socket 长度/缓冲区/backoff 兼容层，适配 main 的新通道代码。
   - 把 main 的 ABORT/EOF 语义补进 `sctp_socket_linux.cpp` 和 `sctp_socket_usrsctp.cpp`；两端都要有单测。

6. **apps / 配置 / metrics / 调度器**
   - `ru_sdr_config_translator`：采用 main 的 `gain_backoff_dB`，补回 Apple 的 `dft_processor_type`、`device_resource_grid` 参数。
   - `du_low_config_cli11_schema.cpp`、`du_low_config_validator.cpp`：合并 `--dft_factory` 与 Apple 的 `--pusch_dft_type`/`--phy_pipeline` 等选项，按 main 的新描述风格写帮助文本，并拒绝非法组合。
   - `flexible_o_du_factory.cpp`：把 Apple 的 pipeline resolver 结果和 main 的 DFT 类型合并；不要出现两个都往 `lower_phy_configuration::dft_processor_type` 写的来源。
   - `metrics_manager.h`、`periodic_metrics_report_controller.h`：迁移到 main 的 channel 模型。
   - `gnb.cpp`、`rrc_du_metrics_aggregator.h`、`ta_management_system.cpp`、`ue_link_adaptation_controller.cpp`：保留 Apple 的 debug 日志和 macOS 修复，套用 main 的 API。

7. **测试**
   - 21 个测试冲突全部处理；保留 main 的新测试和 Apple 的 macOS skip。
   - `baseband_cfo_processor_test.cpp` 是 add/add：建议以 main 的版本为主，把 Apple 的“CFO pass 跳过”性质测试拆到单独文件加入 CMake，避免以后每次合并都在同一个文件冲突。
   - DFT benchmark 使用 main 的新 `dft_processor` 接口，同时保留 Apple 的 Metal bench。
   - 为 `--dft_factory`、`--pusch_dft_type`、`--device_resource_grid` 的组合补 CLI/validator 测试。
   - 把 main 新增的、在 macOS 上不工作的测试按现有模式标记 skip，而不是留成 “Not Run”。

8. **macOS 可移植性与许可证**
   - 逐一复核 68 个 Apple 小补丁，尤其是上面列出的 socket/thread/UB 修复。
   - 运行许可证头和格式检查：

```bash
# 具体脚本路径以合并后的仓库为准
.gitlab/ci/static/annotate_headers.sh -s
# 检查格式/空白
git diff --check
```

   - 如果采用 main 的新许可证策略，另起一个 `license: ...` 提交处理 941 个 Apple 文本文件；不要和功能合并提交混在一起。
   - 需要维护者确认 `CONTRIBUTORS.md` 中如何登记 Apple 自研文件的版权。

### 5.4 提交与推送策略

推荐把“冲突解决”和“语义适配”分开记录：

1. 解决文本冲突后，尽快做一个 merge commit（`--no-ff`），提交信息写清楚：合并的 main 提交、冲突数、以及上述设计决策。不要使用 `git merge -s ours` 或 `-X theirs` 掩盖冲突。
2. 用后续提交完成编译驱动的工作，例如：
   - `phy: port Metal/vDSP DFT to the new dft_processor interface`
   - `phy: adopt upstream lower PHY buffer ownership and stop model`
   - `apps: reconcile --dft_factory with --pusch_dft_type`
   - `gateways: carry upstream SCTP EOF/ABORT through the backend`
   - `tests: update Apple tests for the merged PHY APIs`
   - `license: update Apple-owned files for the new header policy`
3. **在所有构建/测试通过之前不要 push**。集成分支可以随时本地保留或删除。
4. 通过后再 `git push origin apple-silicon`，这是普通 fast-forward，**不要 force-push**。
5. 合并完成后清理：删除 `sync/main-20261224`，保留本地 backup 分支；用 `git stash pop` 恢复本机实测配置。

提交信息可以参考上一次合并 `d784ea5711` 的写法：把“保留了哪些 Apple 语义、采用了哪些上游新结构、哪些冲突是两边都保留”写清楚。这对下一次合并很有价值。

### 5.5 构建与验证

1. 复用已有 Apple 构建开关。至少验证：
   - macOS + Apple Clang + libc++；
   - Metal 相关目标开启（`ENABLE_METAL_*`、`ENABLE_DEPTH3_AI`、`ENABLE_FLOW_PROBES=ON`）；
   - 再用默认上游配置（Probe 关闭、无 Apple 特性）配置一次，防止 Apple 宏掩盖问题。

```bash
# 在现有配置上重跑 CMake，沿用它已有的 Apple 选项
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(sysctl -n hw.ncpu)"

# 先跑 PHY/Metal 相关，再跑全量
ctest --test-dir build -L phy -j8 --output-on-failure
ctest --test-dir build -j8 --output-on-failure
```

2. 记录并对比基线：冲突/改动前后分别保存 `ctest` 结果和已知 skip，避免把已有失败误判为本次引入。
3. 在 Linux 上至少跑一次：SCTP 的 Linux backend、metrics、scheduler、ASN.1 测试。上游的 SCTP/DTLS 改动和 Apple 的 `sctp_socket_linux.cpp` 只有在 Linux 上才能完整验证。
4. CLI 冒烟：`./build/apps/gnb/gnb --help` 检查 `--dft_factory`、`--pusch_dft_type`、`--phy_pipeline`、`--device_resource_grid` 是否同时存在，描述是否符合 main 的新风格。
5. 性能回归：重新跑该分支文档（`doc_chinese/phy_latency`、`llr_ai_detection`、`macos_thread_priority` 等）中至少一组基准/门限，重点看 lower PHY 并发模型和 DFT/OFDM 路径是否变化。上游的并发改动和 Apple lane 的线程模型是本轮最可能影响延迟的地方。

### 5.6 验收标准

- 工作区无冲突标记；`git merge-base --is-ancestor main HEAD` 为真，且 `git rev-list --left-right --count HEAD...main` 的右侧为 0。
- `git diff main..HEAD` 只包含预期的 Apple 自定义差异；抽查 68 个 Apple 小补丁，确认没有在解决冲突时丢失。
- macOS 构建通过；Apple Metal/Probe 配置和默认配置各通过一轮构建。
- macOS `ctest` 与 Linux CI 的关键测试通过；已知 skip 与基线一致。
- `gnb` 的帮助/配置解析同时保留两边选项，非法组合被拒绝。
- 许可证头、`git diff --check`、格式检查通过（若采用新头策略）。
- 关键性能指标相对基线没有不可接受的回退；若发生变化，能定位到 main 的特定提交或 Apple 的适配。

## 6. 回退与应急

- 合并前已经有 `backup/apple-silicon-pre-main-20261224`；最坏情况直接回到 `7873883a3c`。
- 集成分支独立操作，在主工作区恢复配置即可放弃，不影响 `apple-silicon`。
- 如果 lower PHY 的语义适配远大于预期，**不要**把半成品合进 `apple-silicon`。可以保留集成分支，或在自然的上游里程碑处分段 merge（仅作 fallback，不推荐用 cherry-pick 代替 merge，因为会破坏 ancestry）。
- 已经 push 的历史不回滚、不 force-push；需要修复时用后续提交。

## 7. 后续降低合并成本

1. 缩短同步周期：上一次 458 个提交/30 个冲突，这次 1653 个提交/74 个冲突。建议固定节奏（例如每 300–500 个上游提交或每月一次），不要等到 2.5 个月。
2. 每次合并都保留一份“冲突/决策记录”（本文件可作为格式参考），下一次可以从上次的设计决策开始。
3. 尽量把 Apple 代码放在独立文件或工厂后面；`lower_phy_baseband_processor.cpp` 这种在共享文件里加 1900 行的做法，会让每次上游改动都产生冲突。长期可与 `doc_chinese/platform_portability_design_rules.md` 的原则一起评估，但不作为本次合并的阻塞项。
4. 给 `doc_chinese/.gitignore` 补上 `depth3_llr_ai/work_tmp/models/` 之类的规则，避免 54 MB 模型文件被误提交。
5. 可考虑每周用 CI 对 `main` 做一次“只合并、不推送”的预演，冲突爆发时提前看到。

## 附录：74 个冲突文件

以下为 `git merge-tree --write-tree --name-only --messages apple-silicon main` 的结果（按路径排序）：

```text
.gitignore
apps/gnb/gnb.cpp
apps/services/metrics/metrics_manager.h
apps/services/metrics/periodic_metrics_report_controller.h
apps/units/flexible_o_du/o_du_low/du_low_config_cli11_schema.cpp
apps/units/flexible_o_du/o_du_low/du_low_config_validator.cpp
apps/units/flexible_o_du/split_8/helpers/ru_sdr_config_cli11_schema.cpp
apps/units/flexible_o_du/split_8/helpers/ru_sdr_config_translator.cpp
apps/units/flexible_o_du/split_8/helpers/ru_sdr_config_translator.h
apps/units/flexible_o_du/split_8/helpers/ru_sdr_factories.cpp
apps/units/flexible_o_du/split_helpers/flexible_o_du_factory.cpp
include/ocudu/asn1/asn1_utils.h
include/ocudu/phy/generic_functions/dft_processor.h
include/ocudu/phy/generic_functions/generic_functions_factories.h
include/ocudu/phy/lower/lower_phy_configuration.h
include/ocudu/phy/lower/processors/uplink/puxch/puxch_processor_baseband.h
include/ocudu/phy/lower/processors/uplink/uplink_processor_baseband.h
include/ocudu/phy/upper/channel_processors/pusch/formatters.h
include/ocudu/phy/upper/channel_processors/pusch/pusch_processor.h
include/ocudu/support/memory_pool/bounded_object_pool.h
lib/asn1/asn1_utils.cpp
lib/du/CMakeLists.txt
lib/gateways/sctp_network_client_impl.cpp
lib/gateways/sctp_network_gateway_common_impl.cpp
lib/gateways/sctp_network_server_impl.cpp
lib/gateways/udp_network_gateway_impl.h
lib/phy/generic_functions/generic_functions_factories.cpp
lib/phy/lower/lower_phy_baseband_processor.cpp
lib/phy/lower/lower_phy_baseband_processor.h
lib/phy/lower/lower_phy_factory.cpp
lib/phy/lower/lower_phy_impl.h
lib/phy/lower/processors/resource_request_pool.h
lib/phy/lower/processors/uplink/puxch/puxch_processor_impl.cpp
lib/phy/lower/processors/uplink/puxch/puxch_processor_impl.h
lib/phy/lower/processors/uplink/uplink_processor_impl.cpp
lib/phy/lower/processors/uplink/uplink_processor_impl.h
lib/phy/upper/channel_coding/ldpc/ldpc_decoder_impl.h
lib/phy/upper/channel_modulation/demodulation_mapper_impl.cpp
lib/phy/upper/channel_processors/pusch/CMakeLists.txt
lib/phy/upper/channel_processors/pusch/logging_pusch_processor_decorator.h
lib/phy/upper/channel_processors/pusch/pusch_processor_impl.cpp
lib/phy/upper/channel_processors/pusch/pusch_processor_notifier_adaptor.h
lib/phy/upper/channel_processors/pusch/pusch_processor_pool.h
lib/phy/upper/uplink_processor_impl.cpp
lib/phy/upper/upper_phy_factories.cpp
lib/radio/difi/radio_difi_udp_socket.cpp
lib/radio/zmq/radio_zmq_rx_channel.cpp
lib/radio/zmq/radio_zmq_tx_channel.cpp
lib/rrc/metrics/rrc_du_metrics_aggregator.h
lib/ru/sdr/lower_phy/lower_phy_factory.cpp
lib/ru/sdr/ru_controller_sdr_impl.cpp
lib/scheduler/ue_context/ta_management_system.cpp
lib/scheduler/ue_context/ue_link_adaptation_controller.cpp
tests/benchmarks/phy/generic_functions/CMakeLists.txt
tests/benchmarks/phy/generic_functions/dft_processor_benchmark.cpp
tests/integrationtests/ofh/CMakeLists.txt
tests/integrationtests/phy/upper/channel_processors/pxsch_bler_test_parse.h
tests/integrationtests/phy/upper/channel_processors/pxsch_bler_test.cpp
tests/unittests/adt/blocking_queue_test.cpp
tests/unittests/gateways/CMakeLists.txt
tests/unittests/phy/generic_functions/CMakeLists.txt
tests/unittests/phy/generic_functions/dft_processor_test.cpp
tests/unittests/phy/lower/lower_phy_test.cpp
tests/unittests/phy/lower/processors/baseband_cfo_processor_test.cpp
tests/unittests/phy/lower/processors/uplink/lower_phy_uplink_processor_test.cpp
tests/unittests/phy/lower/processors/uplink/puxch/puxch_processor_test_doubles.h
tests/unittests/phy/lower/processors/uplink/puxch/puxch_processor_test.cpp
tests/unittests/phy/lower/processors/uplink/uplink_processor_notifier_test_doubles.h
tests/unittests/phy/support/resource_grid_test_doubles.h
tests/unittests/phy/upper/channel_processors/pusch/CMakeLists.txt
tests/unittests/phy/upper/uplink_processor_test.cpp
tests/unittests/radio/difi/radio_difi_udp_socket_test.cpp
tests/unittests/scheduler/rrm/pucch_resource_manager_test.cpp
tests/unittests/support/executors/CMakeLists.txt
```

补充：

- 试算时只发现 `baseband_cfo_processor_test.cpp` 为 add/add；两边内容不同，应合并测试而不是二选一。
- 试算结果里仍可能残留 main 已删除的 include：`generic_functions_factories.h` 中的 `dft_processor_ci16.h`（冲突文件内）以及 `lib/asn1/asn1_utils.cpp` 对旧头的引用；解决后要保证这两个旧文件都删除。
