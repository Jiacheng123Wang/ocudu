# gNB 上行 PHY 模式手动测试手册（CPU / cpu_gpu / fused GPU / depth-3 AI）

- 日期：2026-12-30
- 分支：`sync/main-20261229-followups`
- 适用目标：在真实商用 UE 上手动完成空中接入、ping/iperf、PUSCH CRC-OK 和四种 PHY 模式的验收
- 相关记录：
  - [`real_ue_mode_test_results_2026-12-30.md`](real_ue_mode_test_results_2026-12-30.md)（本机真实 UE 测试结果记录）
  - [`upstream_main_merge_wp4_report_2026-12-30.md`](upstream_main_merge_wp4_report_2026-12-30.md)
  - [`upstream_main_merge_followup_plan_2026-12-29.md`](upstream_main_merge_followup_plan_2026-12-29.md)

> 本文只说明 **gNB 的 CLI 模式控制**。射频、小区、AMF/UPF、UE 接入和业务流量由现场配置和手机决定。
> 示例配置使用 `configs/pinned_mcs27.yml`：B210、n78 20 MHz、AMF `192.168.0.106`、gNB bind
> `192.168.0.231`、日志默认 `/tmp/gnb.log`。换配置时只替换 `-c` 后的路径，模式参数不变。
>
> 模式帮助必须看**当前编译产物**：
>
> ```bash
> ./build/apps/gnb/gnb --help
> ./build/apps/gnb/gnb expert_phy --help 2>/dev/null
> ```
>
> 2026-12-30 编译产物的启动日志显示 commit `d80ac105be`（含帮助修正 `e8fd0a0289`）。旧帮助曾漏列
> `npu`，并把已退役的 `gpu + ai` 写成合法组合；现在以 `--help` 和配置校验输出为准。

## 0. 速查

| 目标 | 模式开关 | 关键说明 |
|---|---|---|
| CPU | `--expert_phy.phy_pipeline cpu` | 全 PHY CPU；禁止任何 GPU offload 和 AI |
| 逐模块 CPU/GPU | `--expert_phy.phy_pipeline cpu_gpu` | DFT、CE、EQ/demapper、LDPC、grid 独立选择 |
| fused GPU | `--expert_phy.phy_pipeline gpu` | GPU lane 接管 CE/EQ/demapper；DFT 默认 CPU，LDPC 独立 |
| depth-3 网络 | `--expert_phy.phy_pipeline npu` | 全 PHY CPU/DSP，只有 learned depth-3 receiver 在 ANE；隐含 AI receiver |

三个最容易踩的点：

1. **depth-3 网络入口是 `npu`，不是 `gpu + ai`。** `gpu + ai` 自 2026-11-05 退役，会直接配置报错。
2. **`cpu_gpu` 没有独立的 demodulator 开关。** soft demapper 跟随 equalizer；切换
   `--expert_phy.pusch_channel_equalizer_backend` 会同时切换 EQ 和 demapper。
3. **`cpu_gpu` 模式名不会自动把模块搬到 GPU。** 只写 `--expert_phy.phy_pipeline cpu_gpu`、
   不给任何模块参数时，所有 backend 都以 `auto` 解析到 CPU，是一个 CPU 等价控制臂；必须显式给出
   对应模块的 GPU 参数才是真正的 offload。

## 1. 通用启动模板与日志

### 1.1 启动、日志和停止

模式测试建议每次使用独立日志，避免覆盖上一轮证据：

```bash
# 示例：CPU 模式。把 <tag> 换成 cpu / cpu_gpu / gpu / npu。
sudo ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml \
  --expert_phy.phy_pipeline <mode> \
  <模式相关参数...> \
  --log.filename /tmp/gnb_<tag>.log \
  > /tmp/gnb_<tag>.stdout 2> /tmp/gnb_<tag>.stderr
```

- 停止必须用终端 **Ctrl-C（SIGINT）**，不要用 SIGTERM；shutdown 的 contract 报告在停止时打印。
- ocudulog 文件（`--log.filename`）里有启动模式行、PUSCH/UE 日志；stdout/stderr 里有部分 probe、
  AI arm 启动信息和 shutdown contract 报告。不要把两者混为一谈。
- 查看当前模式行：
  ```bash
  grep -a '\[phy_pipeline\] mode=' /tmp/gnb_<tag>.log
  grep -a 'receiver=' /tmp/gnb_<tag>.log
  ```
- 查看 CRC 统计：
  ```bash
  grep -a -c 'PUSCH:.*crc=OK' /tmp/gnb_<tag>.log
  grep -a -c 'PUSCH:.*crc=KO' /tmp/gnb_<tag>.log
  ```

### 1.2 先验校验（不开射频）

模式参数可以先验证，不打开 B210：

```bash
./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml --dryrun \
  --expert_phy.phy_pipeline cpu_gpu \
  --expert_phy.pusch_dft_type metal
```

`--dryrun` 退出码 0 表示配置校验通过；非法组合会在这里退出 1 并打印具体冲突。

### 1.3 gNB 必须以正确权限运行

本机真实 UE 的 CPU 测试使用 `sudo` 启动。此前无 sudo 的试启出现过 NG Setup 到 AMF 超时，因此
真实空口测试请按现有成功流程用 `sudo`。若用仓库的 `run_leg.sh`，它本身要求 root，并会用
`sudo -E`；直接运行 gNB 时注意环境变量可能被 sudo 清掉（见 §6 的 depth-3 环境变量）。

`doc_chinese/phy_pipeline_gpu/wip/run_leg.sh` 当前只接受 `cpu`、`cpu_gpu`、`gpu`，没有 `npu`
分支。**depth-3 测试需要直接运行 gNB**，或先扩展该脚本。

## 2. 模式与合法组合总表

| 模式 | `--phy_pipeline` | 实际运行位置 | `--pusch_receiver_backend` | 备注 |
|---|---|---|---|---|
| CPU | `cpu` | 全 PHY CPU | `auto` / `classic` | AI 拒绝；任何 GPU 模块参数都是冲突 |
| 逐模块 | `cpu_gpu` | 每个模块独立选择 | `auto` / `classic` | AI 拒绝；demapper 跟随 EQ；grid 可选 |
| fused GPU | `gpu` | CE/EQ/demapper 在 GPU lane | `auto` / `classic` | DFT 默认 CPU，可 `--pusch_dft_type metal`；LDPC 独立；AI 已退役 |
| depth-3 AI | `npu` | 全 PHY CPU/DSP，learned receiver 在 ANE | `auto` / `ai` | `npu` 隐含 AI；禁止任何模块 offload；`classic` 拒绝 |

合法性要点：

- `cpu`、`cpu_gpu`、`gpu` 只能配 `auto` 或 `classic`。`cpu + ai`、`cpu_gpu + ai` 均报错。
- `gpu + ai` 已退役，报错信息会要求改用 `--phy_pipeline npu`。
- `npu` 配 `auto` 或 `ai`；`npu + classic` 报错；`npu` 下任何模块 offload 都报错。
- `npu` 下 `--device_resource_grid on` 也报错（该模式不写设备 grid）。
- AI receiver 的模型路径规则见 §6；不存在的模型路径在启动时直接拒绝，不会静默回退。
- `--phy_pipeline auto` 会根据模块 backend 推导；手工测试建议总是显式写目标模式，避免把
  `auto` 解析成 CPU 后误认为是别的模式。

### 2.1 默认解析规则（2026-12-30 实测确认）

- **不写 `--phy_pipeline`、也不给任何 GPU 模块参数**：`auto` 解析为 CPU（日志 `mode=cpu`）。
- **写 `--phy_pipeline cpu_gpu` 但不给模块参数**：模式名是 `cpu_gpu`，但所有模块仍解析为
  CPU（`dft=cpu/channel_estimator=cpu/equalizer=cpu/demapper=cpu/ldpc_decoder=auto`）。这是
  CPU 等价控制臂，不是 GPU offload 结果。
- **只有显式把某个模块设为 GPU/metal，该模块才走 GPU**；未指定的模块保持 CPU/auto。
  `--pusch_channel_equalizer_backend metal` 会同时让 demapper 走 GPU。
- **只写 `--phy_pipeline gpu`** 时，GPU lane 接管 CE/EQ/demapper；DFT 默认仍是 CPU，除非另加
  `--pusch_dft_type metal`；LDPC 也是独立选择。
- **depth-3 AI 不适用上述默认推导**：必须使用 `--phy_pipeline npu`，`npu` 隐含 AI receiver。

## 3. CPU 模式

### 3.1 启动

```bash
sudo ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml \
  --expert_phy.phy_pipeline cpu \
  --log.filename /tmp/gnb_cpu.log \
  > /tmp/gnb_cpu.stdout 2> /tmp/gnb_cpu.stderr
```

CPU 模式下，DFT、channel estimator、equalizer/demapper、LDPC 必须都是 CPU/auto：

```text
--expert_phy.pusch_dft_type auto|cpu
--expert_phy.pusch_channel_estimator_algo auto|cpu
--expert_phy.pusch_channel_equalizer_backend auto|cpu
--expert_phy.pusch_ldpc_decoder_type auto|generic|neon|avx2|avx512
```

传任何 `metal*` 或 `helena` 都会被判为与 `cpu` 冲突。不要传 `--pusch_receiver_backend ai`。

### 3.2 启动日志应显示

实际 CPU 运行（`--phy_pipeline auto`，在纯 CPU 默认设置下解析为 CPU）的日志示例：

```text
[phy_pipeline] mode=cpu fused=no device_grid=no (written by the HOST DFT) lane=IQ->LLR
[phy_pipeline]   dft=cpu (auto) channel_estimator=cpu (auto) equalizer=cpu (auto) demapper=cpu ldpc_decoder=auto
[phy_pipeline]   receiver=classic (expert_phy --pusch_receiver_backend auto)
```

显式写 `--phy_pipeline cpu` 时，上面的括号说明会显示该显式模式；关键看 `mode=cpu`、
`dft/channel_estimator/equalizer/demapper=cpu`、`receiver=classic`。

### 3.3 功能判定

- gNB 日志出现 UE 的 RACH/RRC 过程并成功完成；AMF 日志出现 N2 和 UE 注册。
- PUSCH 日志持续出现 `crc=OK`，并带有合理的 `sinr`、`iter` 和 MCS/调制信息。
- UE 侧/核心侧 ping、iperf 有正常回包和吞吐。ping 的例子见 §7。
- CPU 模式不需要 `--pusch_receiver_model`，也不需要任何 GPU 参数。

### 3.4 2026-12-30 的真实 CPU 参考运行

本次用 `sudo ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml`（`auto` 解析为 CPU）运行约 5 分钟：

- UE 已附着：RNTI `0x4602`，AMF 侧 IMSI `001010123456789`，RRC Reconfiguration 成功。
- PUSCH：21,983 次 `crc=OK`、278 次 `crc=KO`（约 98.75%）；日志中另有 46 条
  `Real-time failure in RF: underflow` 警告。
- ping（Ubuntu 到 UE `10.45.0.2`，320.638 s）：
  - 31,934 packets transmitted，31,916 received，+38 duplicates；
  - 0.0563663% packet loss；
  - RTT min/avg/max/mdev = 11.518/66.481/341.026/53.564 ms，pipe 34。
- 关闭时 `[phy_pipeline]` contract：`NOT MET: 1 of 3 applicable checks failed`，失败项是
  `host sample assembly`：修复前为 12,651,412 of 13,624,590 symbols 原地读取，973,179 个被复制；
  该问题已由 `a3a82b86df` 修复，第 12 轮真实 UE 复验为 0 copied
  （约 7.14%，约等于每 slot 1/14 个符号），`cfo commands=0`。详见 §8。
- `[ul_pipeline]` 等若干 probe 当时打印了 `no samples recorded`；但 PUSCH 日志有 21,983 条
  `crc=OK`，两者不要混为“没有 CRC-OK”。接收侧 probe 挂点已于 `75710a50bd` 补回，数据面一直
  正常；重跑时以新日志中的 `samples=` 为准。

## 4. cpu_gpu（逐模块 offload）模式

### 4.1 输入与输出

```bash
sudo ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml \
  --expert_phy.phy_pipeline cpu_gpu \
  --expert_phy.pusch_dft_type metal \
  --expert_phy.pusch_channel_estimator_algo metal_mmse \
  --expert_phy.pusch_channel_equalizer_backend metal \
  --expert_phy.pusch_ldpc_decoder_type metal \
  --expert_phy.device_resource_grid on \
  --log.filename /tmp/gnb_cpu_gpu.log \
  > /tmp/gnb_cpu_gpu.stdout 2> /tmp/gnb_cpu_gpu.stderr
```

这是“全模块打开”的 arm。`--device_resource_grid on` 是可选的设备网格开关；不需要时可以去掉。
配置里的 `expert_phy.pusch_ldpc_decoder_type: auto` 会被命令行显式参数覆盖。

**只写 `--expert_phy.phy_pipeline cpu_gpu` 而不带模块参数，不是 GPU offload arm。** 实机日志会显示：

```text
[phy_pipeline] mode=cpu_gpu fused=no device_grid=no ...
[phy_pipeline]   dft=cpu (auto) channel_estimator=cpu (auto) equalizer=cpu (auto) demapper=cpu ldpc_decoder=auto
```

这等价于 CPU 控制臂。要验证模块 offload，必须加上对应的 `--pusch_dft_type metal`、
`--pusch_channel_estimator_algo metal_mmse`、`--pusch_channel_equalizer_backend metal` 或
`--pusch_ldpc_decoder_type metal`；EQ 的 `metal` 会同时切换 demapper。

逐模块切换时，每次只保留对应模块的 GPU 参数，其余保持 auto（CPU）：

```bash
# 仅 FFT/DFT 走 GPU
--expert_phy.phy_pipeline cpu_gpu --expert_phy.pusch_dft_type metal

# 仅 CE 走 GPU
--expert_phy.phy_pipeline cpu_gpu --expert_phy.pusch_channel_estimator_algo metal_mmse

# 仅 EQ 走 GPU（demapper 一起跟随到 GPU）
--expert_phy.phy_pipeline cpu_gpu --expert_phy.pusch_channel_equalizer_backend metal

# 仅 LDPC 走 GPU
--expert_phy.phy_pipeline cpu_gpu --expert_phy.pusch_ldpc_decoder_type metal
```

### 4.2 逐模块参数

| 目标模块 | CLI 参数 | CPU 取值 | GPU 取值 | 说明 |
|---|---|---|---|---|
| FFT / DFT | `--expert_phy.pusch_dft_type` | `auto` / `cpu` | `metal`（别名 `gpu`） | 只影响上行接收 DFT；下行发射路径不受影响 |
| 信道估计 CE | `--expert_phy.pusch_channel_estimator_algo` | `auto` / `cpu` | `metal_mmse` / `metal_nn_mmse` | `helena` 是独立 AI CE，不是 depth-3 网络 receiver；本次模块切换优先用 `metal_mmse`/`metal_nn_mmse` |
| 均衡器 EQ | `--expert_phy.pusch_channel_equalizer_backend` | `auto` / `cpu` | `metal` | 同时决定 soft demapper；**没有独立 demodulator backend 参数** |
| LDPC | `--expert_phy.pusch_ldpc_decoder_type` | `auto` / `generic` / `neon` / `avx2` / `avx512` | `metal` / `metal_flooding` / `metal_persistent` / `metal_async` / `metal_lls` | 与 CE/EQ 独立；Apple 常用 CPU `auto`/`generic`、GPU `metal` |
| 资源网格（可选） | `--expert_phy.device_resource_grid` | `auto` / `off` | `on` | 只在 `cpu_gpu` 下有独立意义；它不是一个 PHY 模块的“backend” |

`cpu_gpu` 的 receiver backend 只能是 `auto` 或 `classic`；传 `ai` 会报错（逐模块 offload 无法表达
depth 3 三个模块一次替换）。需要 AI receiver 时用 §6 的 `npu`。

#### 4.2.1 CPU FFT 实现：vDSP / generic（Apple Silicon）

`--pusch_dft_type` 只选择 DFT 的运行位置（CPU 或 Metal），不选择 CPU FFT 的软件实现。Apple 构建的
CPU DFT 默认使用 Accelerate/vDSP；目前 `--dft_factory` 的合法取值是
`auto, hwy, hwy:<arch>, fftw, fftw_fast, fftw_slow, fftz, generic`，**`vdsp` 不是当前
`--dft_factory` 的合法 CLI 值**（dry-run 会报 `Invalid FFT type`）。vDSP 由环境变量选择：

- 不设置 `OCUDU_DFT_BACKEND`：平台默认；Apple 上 vDSP 打开；
- `OCUDU_DFT_BACKEND=vdsp`：显式强制 vDSP；
- `OCUDU_DFT_BACKEND=generic`：关闭 vDSP，走普通 CPU DFT 链（用于 A/B 对照）。

启动日志会报告实际 CPU 实现，例如：

```text
[lower_phy] DFT backend: rx=cpu tx=cpu (expert_phy --pusch_dft_type cpu; CPU implementation: vdsp)
```

A/B 命令示例（把 `<tag>` 替换为 `vdsp` 或 `generic`）：

```bash
sudo env OCUDU_DFT_BACKEND=<tag> ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml \
  --expert_phy.phy_pipeline cpu
```

注意：

- `--dft_factory generic` 也被接受，但它只改变 RX/上层 DFT 工厂；lower PHY 的 TX IFFT 仍使用平台
  默认 CPU 实现，且启动行的 `CPU implementation` 读取的是全局默认后端名。要做一个完整的 CPU
  FFT A/B，优先用 `OCUDU_DFT_BACKEND`。`--dft_factory vdsp` 目前会被 CLI 拒绝，不要把它写进
  测试命令。
- 2026-12-30 的 11 轮真实 UE 运行中，第 1–10 轮 CPU DFT 侧默认记录 `CPU implementation: vdsp`
  （DFT Metal 轮 RX 为 metal，TX 仍为 CPU/vdsp）；第 11 轮使用 `OCUDU_DFT_BACKEND=generic` 并显式
  `--phy_pipeline cpu`，启动行显示 `CPU implementation: fftw`。vDSP 与 vDSP-off 两条 CPU FFT 链
  都有真实 UE 记录，见测试记录 §2.11/§4。

### 4.3 启动日志与验收

预期启动日志包含：

```text
[phy_pipeline] mode=cpu_gpu fused=no ...
[phy_pipeline]   dft=... channel_estimator=... equalizer=... demapper=... ldpc_decoder=...
[phy_pipeline]   receiver=classic ...
```

`dft/channel_estimator/equalizer/demapper/ldpc_decoder` 的实际值以该行为准；`demapper` 应与
`equalizer` 的 CPU/GPU 选择一致。验收仍看 UE 接入、PUSCH `crc=OK`、ping/iperf 回包。
`host sample assembly` 属于 lower PHY，和 `cpu_gpu` 的模块选择不是同一个开关；该问题已由
`a3a82b86df` 修复，并在第 12 轮真实 UE 上以 0 copied 通过（见 §8）。

## 5. fused GPU 模式

### 5.1 启动

```bash
sudo ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml \
  --expert_phy.phy_pipeline gpu \
  --log.filename /tmp/gnb_gpu.log \
  > /tmp/gnb_gpu.stdout 2> /tmp/gnb_gpu.stderr
```

`gpu` 是 GPU lane 的 fused 模式：CE、EQ、demapper 由 lane 接管，只需要保持默认；不要把这三个模块
手工设成 CPU 或其他冲突值。

可选参数：

- **DFT 也在 GPU 上**：加 `--expert_phy.pusch_dft_type metal`。不加时 `gpu` 模式的 DFT 默认是
  CPU，lane 仍然把 grid 放在设备可见存储中。
- **LDPC 用 GPU**：LDPC 不在 fused lane 内，继续用独立参数，例如
  `--expert_phy.pusch_ldpc_decoder_type metal`；不加时保持 CPU 默认。
- **receiver**：`auto` 或 `classic`；`gpu + ai` 已退役，需要 AI 时用 `npu`。
- **device grid**：`gpu` 模式自己确定，通常为 `device_grid=yes`；不要用 CPU_gpu 的 grid 开关去改它。

典型日志（本次 test-mode 的 GPU 结果）如下；DFT 用 CPU 时启动行会带
`(written by the HOST DFT)`，用 `--pusch_dft_type metal` 时没有该括号：

```text
[phy_pipeline] mode=gpu fused=yes device_grid=yes lane=IQ->LLR
[phy_pipeline]   dft=metal channel_estimator=metal_mmse (auto) equalizer=metal (auto) demapper=metal ldpc_decoder=auto
[phy_pipeline]   receiver=classic ...
```

### 5.2 验收与已知 contract

- 看 `mode=gpu fused=yes device_grid=yes lane=IQ->LLR`、`channel_estimator=metal_mmse`、
  `equalizer=metal`、`demapper=metal`、`receiver=classic`。
- 看 UE attach、PUSCH `crc=OK`、ping/iperf。
- **已知默认行为**：GPU lane 下 CE 的 `cfo/pilots power/sigma2` host scalar 读取会在
  `host device data crossings` 一项上报失败（当前默认 `host_reads_device_scalars` 开启）。这是当前
  设计/默认配置的已知契约现象，不要仅凭这一项判断 `gpu` 模式没有运行。

## 6. depth-3 AI（`npu`）模式

### 6.1 启动

```bash
sudo ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml \
  --expert_phy.phy_pipeline npu \
  --expert_phy.pusch_receiver_backend ai \
  --log.filename /tmp/gnb_npu.log \
  > /tmp/gnb_npu.stdout 2> /tmp/gnb_npu.stderr
```

- `npu` 已经隐含 AI receiver；显式写 `--pusch_receiver_backend ai` 更清楚，但不是必须的。
- **不要**传 `--pusch_receiver_backend classic`；`npu + classic` 是配置错误。
- **不要**在 `npu` 下传 GPU 模块参数（DFT/CE/EQ/LDPC）或 `--device_resource_grid on`；
  该模式的 DFT/CE/EQ/LDPC 都在 CPU/DSP，只有 learned depth-3 receiver 走 ANE。
- 不要在 `npu` 下使用 `gpu + ai` 的旧组合；旧组合已被移除。

### 6.2 模型与覆盖

- `--expert_phy.pusch_receiver_model <path>`：编译后的 Core ML 模型目录（`.mlmodelc`）。
  - 只接受 `.mlmodelc` 目录；源 `.mlpackage` 需要先用 `xcrun coremlcompiler compile` 编译。
  - 路径不存在会在启动时被拒绝。
  - 不传时使用当前构建的默认模型；启动日志会打印实际绑定路径。
- 按调制指定：

  ```text
  --expert_phy.pusch_receiver_model_qpsk
  --expert_phy.pusch_receiver_model_16qam
  --expert_phy.pusch_receiver_model_64qam
  --expert_phy.pusch_receiver_model_256qam
  ```

  slot 优先于 fallback；未声明的调制会退化到 classical chain，并在日志中计数、打印。
- 当前构建的默认模型在本机 test-mode 预检中显示为
  `CeB36_e120d.mlmodelc`，覆盖 QPSK/16QAM/64QAM/256QAM，geometry 612 subcarriers；实际路径和
  覆盖以你的启动日志为准。
- 启动日志必须看到 `receiver=ai` 和 `AI ARM ACTIVE over N model(s)`；随后会有每个 Qm 的
  `computes Qm=...` 行。如果看到 `AI ARM INACTIVE` 或回退到 classical，该轮不能算 depth-3 网络结果。

### 6.3 报告、attach grace 和调试环境变量

可选 startup/报告参数：

- `--pusch_reporting_source classic|net`：默认 `classic`。`net` 只在 AI receiver 处于活动状态时
  有意义；如果绑定的模型没有报告头，日志会说明测量来自共享测量层，不要把它当成模型报告头的结果。
- `--depth3_startup_grace_s N`（0–3600 秒，默认 0）：启动后 N 秒内 AI arm 不计算，reception 退化到
  classical 并计数；模型仍加载并保持热。若深度模型导致 attach 不稳，可先用例如 20–30 秒的 grace
  稳定接入，再评估 AI；grace 期间的 reception 不是 AI 结果。

启动日志中看到的默认行为（仅调试时需要改）：

- `OCUDU_DEPTH3_COMPUTE_UNITS`：默认被设为 `cpu_ne`（CPU+ANE，排除 GPU）；设为 `all` 可让
  Core ML 自行选择。
- `OCUDU_DEPTH3_FALLBACK`：`npu` 默认设为 `none`（PURE，network 失败时不回退 classical）。
  设置非 `none` 仅用于调试 classical fallback，不能作为 depth-3 纯网络验收结果。
- `OCUDU_DEPTH3_DOMAIN_GATE`：默认关闭；旧 gate 可用 `estimator`（或 `net`）重新打开。

sudo 可能清掉环境变量；通过环境变量控制时用 `sudo env OCUDU_DEPTH3_...=... ./build/apps/gnb/gnb ...`。
正常 depth-3 测试不需要改这些环境变量。

### 6.4 验收

- `mode=npu`、`receiver=ai`、`AI ARM ACTIVE`；
- 所有 PHY 模块在 CPU/DSP：启动日志应显示 `dft=cpu ... channel_estimator=cpu equalizer=cpu
  demapper=cpu`；
- UE attach、PUSCH `crc=OK` 和 ping/iperf 正常；
- 检查日志中是否有 `AI depth-3: reception FAILED`、`no fallback` 或大量退化计数。`npu` 默认是
  PURE；失败 reception 会被擦除、不回退 classical，必须作为真实问题记录。
- 当前 test-mode 合成流量的预检里，AI arm 绑定成功、17,275 个 PUSCH hop 被尝试，但合成 PUSCH
  没有可用的参考幅度，所有 reception 都被拒绝（0 个 CRC-OK）。这只能证明 AI arm 的绑定/执行，不是
  真实 UE 结果；真实手机测试必须单独看。启动日志中的 `1 path(s) did not load` 对应
  `buckets/base_w612.mlmodelc` 未提供，root 的满带模型覆盖 612 subcarriers，七个窄带 bucket 均
  已绑定，不是缺模型。

## 7. 手动空中接入 / 流量测试流程

1. **准备**：确认核心网（AMF/UPF）运行、手机有可用 SIM、B210 未被其他进程占用。使用
   `configs/pinned_mcs27.yml` 或现场工作配置。
2. **选模式和日志名**：用 §1 的命令启动，例如 CPU、`cpu_gpu`、`gpu` 或 `npu`；每个模式用独立的
   `--log.filename`。
3. **确认模式**：`grep -a '\[phy_pipeline\] mode='` 和 `receiver=`；`npu` 还要看
   `AI ARM ACTIVE`。确认启动日志出现 N2/AMF 连接，小区已激活。
4. **手动接入商用手机**：在 gNB 日志等 UE 的 RACH/attach/RRC 完成；AMF 侧看 N2 和 UE 注册。
   如果手机不接入，先排查手机频段/PLMN、RF、核心网，而不是先改模式参数。
5. **启动流量**：在核心侧启动 ping 或 iperf。本机 CPU 验证用的示例（从 Ubuntu 到 UE IP）：

   ```bash
   ping -p 5a3cdfd -i 0.005 -s 381 10.45.0.2
   ```

   说明：`-i 0.005`（5 ms 间隔）可能需要 root 权限，UE IP 按现场 PDN 分配修改；这里的
   `10.45.0.2` 是本次运行的 UE IP。iperf3 按现场 UE/服务器应用启动。
6. **看 CRC**：gNB 日志应持续有 `PUSCH: ... crc=OK`；记录 `crc=OK`/`crc=KO` 数和
   RF underflow 等警告。ping 回包统计保存在核心侧终端；如需保留 gNB 侧证据，保存
   `/tmp/gnb_<tag>.log`、`.stdout`、`.stderr`。
7. **停止**：Ctrl-C 等待日志打印 `Stopping...` 和 shutdown contract；核对该模式的 start 行和
   contract 结果。需要切下一个模式前先保存当前日志；`/tmp/gnb.log` 是默认共享路径，会被下一次覆盖。

## 8. 当前已知问题和验证状态（2026-12-30）

> 2026-12-30 的 lower PHY 补移植（`75710a50bd`、`a95fafd42d`）恢复了接收侧 probe、lane-grid、
> `td_capture` 和 `ul_rx_stats`，其中 `radio sample continuity` 使 contract 总数从 6 增至 7。CPU 模式
> 的正常运行应看到 `4 of 7 checks applicable`；历史 §3/§4 记录的 `3 of 6`、`4 of 7` 等计数是
> 恢复前的输出，不能与新一轮计数直接对比。

- **CPU 模式功能已由真实商用 UE 验证**：UE attach、ping（31,934/31,916，0.056% loss、avg
  66.5 ms）和 PUSCH CRC-OK（21,983 次 CRC-OK、278 次 CRC-KO）均有结果。
- **`host sample assembly` 契约已修复并经真实 UE 验证（`a3a82b86df`）**：
  - 修复前 11 轮均约 7.14%（每 slot 1/14）符号被复制；`cfo commands=0`，不是 CFO compensation。
  - 根因是 radio 流起点不在 slot 边界时，接收 block 边界切到 OFDM 符号；lower PHY 接收侧现在先
    建立 slot 相位（最多丢弃两个初始相位块），之后每块是完整 slot。
  - 第 12 轮真实 UE 复验：`4,516,568 of 4,516,568` symbols 原地读取、`0 copied`、contract MET；
    运行日志未出现相位对齐失败警告。`lower_phy_test` 672/672 通过。
- **GPU 模式 CE host scalar**：已由 `47e5ff0b42` 修复；fused lane 的 CE host-scalar reads 为 0，
  第 15 轮真实 UE contract MET。AI arm / CPU-equalizer 路径仍保留 host scalar，见 §5.2。
- **depth-3 AI**：第 10 轮真实 UE `npu` 已完成（AI arm 绑定 4 个调制，PUSCH CRC-OK 7,114/7,312）。
  `npu` 默认 PURE，策略性拒收默认关闭；test-mode 预检当时因合成信号无有效参考幅度、输入平面
  物理上无法组装而全部 KO，不是策略性拒收。AI 性能验收采用最终 CRC-KO（及 ping/延迟），不要求
  逐 reception 覆盖率计数。
- **探针采样与接收统计（已补回并经第 13 轮真实 UE 验证）**：原来 CPU 模式的 `[ul_pipeline]`
  等 probe 打印 `no samples recorded`；根因是接收侧 probe hook 在合并时未移植（已补），以及
  `pusch_decoder::configuration.slot` 未赋值。`75710a50bd` 已恢复 `record_start`、接收等待、
  slot/timing 序列、`lane_grid` feed/report 和 `td_capture`；`a95fafd42d` 又恢复 `[ul_rx]`、
  `[ul_rx_timing]`、接收 no_data 计数和 `radio sample continuity` 检查。第 13 轮真实 UE
  （`a95fafd42d`）已验证：`[ul_pipeline] samples=7374`（= CRC-OK）、`[ul_ldpc_decode] samples=7326`、
  phase 三段各 7,326、`[ul_rx_wait] samples=340160`、continuity 0 gaps/340,183 blocks、contract
  `4 of 7 applicable`。CPU 模式下 `[ul_dft_wait]`、`[ul_by_size] iq2llr`、`[ul_gpu_lane]` 无样本/
  paired 告警属模式预期；`[ul_rx_wait_hop]` 计数差异留作后续 probe 分析。`ENABLE_FLOW_PROBES`
  关闭时 flow-probe series 会按设计为空，但 `radio sample continuity`/`[ul_rx]` 不受该开关影响。
- **模型覆盖**：`gpu`/`npu` 的 GPGPU/ANE 性能与覆盖最终以模型声明和启动日志 coverage 为准；
  `pusch_receiver_model_qpsk/16qam/64qam/256qam` 可逐调制指定，未覆盖的调制会退化到 classical。
- **帮助和模式名**：已修正在 `e8fd0a0289`；旧帮助中的 `gpu + ai` 组合已退役，depth-3 用 `npu`。
- **全量测试**：代码 `a95fafd42d`（源码快照 `2f73a9d3b0`）已完成 macOS/Ubuntu 全量构建和
  CTest：macOS **13745/13745**（719.08 s）、Ubuntu **13708/13708**（669.66 s），0 failed。
  证据：`doc_chinese/work_tmp/full_tests_20261230_receive_probe/`。随后 `15482136f9` 修复了
  `[ul_rx_wait_hop]` 的跨 SFN 回绕淘汰错误并增加回归测试；修复后的全量测试也已通过：
  macOS **13746/13746**（642.71 s）、Ubuntu **13708/13708**（674.78 s），0 failed，证据在
  `doc_chinese/work_tmp/full_tests_20261230_slot_wait_fix/`。`47e5ff0b42` 修复 CE host-scalar 后，
  全量测试再次通过：macOS CTest 注册 13,762 项（16 DISABLED，实际执行 13,746 项，0 failed，
  609.74 s）、Ubuntu 13,708/13,708（0 failed，676.57 s）；证据在
  `doc_chinese/work_tmp/full_tests_20261230_ce_host_scalar_fix/`。
- **CE 契约口径**：`cpu_gpu` 中 CE 保持 CPU 时，`ce device estimates` 已按有效 CE backend 期望
  host estimates；无射频 `cpu_gpu`+host-CE test-mode 结果为 `0 device, 77352 host -> OK`、
  `contract MET (4 of 7 applicable)`。证据：`doc_chinese/work_tmp/ce_contract_cpu_gpu_20261230/`。

## 9. 常见故障速查

| 现象 | 检查 |
|---|---|
| 启动报 `--phy_pipeline ... conflicts` | 按 §2 的合法组合检查；不要把 `gpu + ai` 或 `npu + classic` 传给 resolver |
| 启动报 `--pusch_receiver_model` 不存在 | 传编译后的 `.mlmodelc` 目录绝对路径；`.mlpackage` 先编译 |
| depth-3 没有 `AI ARM ACTIVE` | 看 stderr 的模型绑定错误/`AI ARM INACTIVE`；确认模型路径和格式 |
| `npu` 中出现 `reference amplitude is not usable` | 检查 UE 上行是否有有效 DMRS；合成 test-mode 没有真实上行，不能据此判定真实 UE |
| `host sample assembly ... FAILED` | 先确认二进制包含 `a3a82b86df`；修复后应在第 12 轮基线为 0 copied，仍失败则查 lower PHY 接收相位 |
| `host device data crossings ... FAILED`（GPU） | 当前默认 CE host scalar 已知现象，见 §5.2 |
| `radio sample continuity ... FAILED` | 检查 `[ul_rx]` 的 gaps/ts0/rx_overflows 和 `[ul_rx_timing]`、UHD 日志；这是 radio/USB 样本连续性问题，不是 pipeline 模式选错 |
| `contract MET (4 of 7 applicable)` 缺失 continuity 行 | 确认二进制含 `a95fafd42d`；旧二进制只有 6 个 check |
| UE 不接入 | 先查手机频段/PLMN、RF、NG Setup/AMF 和天线，不要先改 pipeline 模式 |
| `no samples recorded` | 旧二进制/未开 `ENABLE_FLOW_PROBES` 或 probe hook 缺失；确认二进制含 `75710a50bd`，再用 `samples=` 与 PUSCH `crc=OK` 对照，不要误判没有业务 |
| 用 `run_leg.sh` 起 `npu` | 当前脚本未接受 `npu`；用直接 gNB 命令，或先扩展脚本 |
