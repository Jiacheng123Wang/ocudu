# 真实商用 UE 空中接入 / 流量测试记录

- 日期：2026-12-30
- 分支：第 1–13 轮在 `sync/main-20261229-followups`；fast-forward 后的第 14/15 轮在 `apple-silicon`
- 二进制：`build/apps/gnb/gnb`；第 1–13 轮起始为 commit `d80ac105be`，第 14 轮为 `69461a8881`，
  第 15 轮为 `47e5ff0b42`
- 配置：`configs/pinned_mcs27.yml`（B210、n78、20 MHz、ARFCN 627264、PLMN 00101、TAC 7；
  AMF `192.168.0.106`，gNB bind `192.168.0.231`）
- 操作方式：操作员手动让商用手机完成空中接入；Ubuntu 核心侧发起
  `ping -p 5a3cdfd -i 0.005 -s 381 10.45.0.2`（UE IP 以当轮实际分配为准）；gNB 侧运行
  `sudo ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml` 及对应模式参数，按 Ctrl-C 停止并取
  shutdown contract。
- 当前阶段：**功能性测试**。性能异常先记录，暂不做原因结论；fast-forward 后追加第 14/15 轮
  对 WP1b probe 和 CE host-scalar 修复的验证。
- 命令行/合法组合说明见 [`gnb_phy_pipeline_modes_runbook_2026-12-30.md`](gnb_phy_pipeline_modes_runbook_2026-12-30.md)。
- 原始 ocudu 日志已保存在 `doc_chinese/work_tmp/` 下（不提交到 Git），见 §6。

## 0. 当前结论

- WP4 阶段已完成 13 轮手机接入/流量测试：CPU、`cpu_gpu` 空模块参数控制臂、DFT/FFT Metal offload、
  CE MMSE Metal offload、EQ/demapper Metal offload、LDPC Metal offload、全模块 Metal + grid on、
  fused GPU、fused GPU + DFT/LDPC Metal、depth-3 AI（npu）、显式 CPU + vDSP-off（generic）、
  含 host sample assembly 修复的 CPU 复验、接收侧 probe 回归复验；fast-forward 后追加第 14/15 轮
  gpu 验证（§2.14）。
- 第 14 轮（`69461a8881`，gpu，CE host-scalar 修复前）验证了 WP1b 的 wait-hop map 修复：
  9,073 个 `[ul_rx_wait_hop]` = `[ul_gpu_pipeline]` 9,072 + 1 个 stale，pipeline 8,727 + 1 个
  stale = 8,728 CRC-OK；contract 唯一失败仍是 CE host-scalar 3.00 reads/hop。
- 第 15 轮（`47e5ff0b42`，gpu，CE host-scalar 修复后）真实 UE 确认 `host device data crossings:
  0 host read(s), 0 host write(s)`，`contract MET (7 of 8 checks applicable)`，8,604 hop、ping
  0.0274% loss（平均 RTT 57.150 ms）；WP1b 计数同样闭合（`[ul_rx_wait_hop]` 8,497 =
  `[ul_gpu_pipeline]` 8,494 + 3 stale；`[ul_pipeline]` 8,280 + 3 stale = 8,283 CRC-OK）。
- WP4 的十三轮均完成 UE 接入并产生 PUSCH `crc=OK`，ping 均有流量（第 13 轮补报丢包 0.0294%、
  平均 64.5 ms；全模块轮的丢包/时延异常见 §2.7）；fast-forward 后第 14/15 轮见 §2.14。
- 第 1–11 轮均存在 lower PHY `host sample assembly` contract 失败（约 7.14% 符号被复制）；
  第 12 轮经 `a3a82b86df` 修复后通过：4,516,568/4,516,568 symbols 原地读取、0 复制，contract MET。
- `cpu_gpu` 空模块参数是 CPU 等价控制臂；第 2、3、5、6 轮因 CE 仍为 CPU 而出现
  `ce device estimates` FAILED。该判定已改为按有效 CE backend 判断（`846a5290d0`），单测通过，
  并在 `--phy_pipeline cpu_gpu`、CE 保持 CPU 的无射频 test-mode 中验证：
  `ce device estimates: 0 device, 77352 host -> OK`、`contract MET (4 of 7 applicable)`。
- 第 12 轮日志中 `[ul_pipeline]` 等探针无样本的根因已定位并补回：接收侧 probe 钩子未移植，
  且 `pusch_decoder::configuration.slot` 未赋值导致 LDPC/phase 序列无法配对（`75710a50bd`）；
  随后又补回 `ul_rx_stats`/`[ul_rx_timing]`/`radio sample continuity` 检查（`a95fafd42d`）。
  第 13 轮真实 UE 复验通过：`[ul_pipeline] samples=7374`（与 7,374 个 CRC-OK 相等）、
  `[ul_ldpc_decode] samples=7326`、phase 三段各 7,326、`[ul_rx_wait] samples=340160`、
  `radio sample continuity` 0 gaps，`contract MET (4 of 7 checks applicable)`；详见 §2.13。
  仍有少量 probe 计数差异和非 CPU 模式专属序列，作为残余观测记录。
- 后续每个模式的测试结果追加到本文件的 §2 / §3。
- 真实 UE 测试中发现的功能/契约/性能问题及处理状态见 §7。

## 1. 汇总

| 轮次 | 模式 / arm | 实际生效 backend | UE RNTI | ping 丢包 | RTT avg / max (ms) | PUSCH hop | CRC OK / KO | RF underflow | contract |
|---:|---|---|---|---:|---:|---:|---:|---:|---|
| 1 | CPU（无模式参数，auto→CPU） | 全 CPU | `0x4602` | 0.0564% | 66.481 / 341.026 | 22,261 | 21,983 / 278 | 46 | 1/3 FAILED |
| 2 | `cpu_gpu`（无模块参数） | 全 CPU（控制臂） | `0x4601` | 0.0150% | 67.598 / 358.811 | 18,601 | 18,321 / 280 | 114 | 2/3 FAILED |
| 3 | `cpu_gpu` + DFT Metal | DFT Metal；CE/EQ CPU | `0x4601` | 0.0271% | 67.549 / 316.353 | 7,774 | 7,579 / 195 | 6 | 2/4 FAILED |
| 4 | `cpu_gpu` + CE `metal_mmse` | CE Metal；DFT/EQ CPU | `0x4656` | 0.0293% | 65.612 / 208.824 | 9,249 | 9,041 / 208 | 14 | 1/4 FAILED |
| 5 | `cpu_gpu` + EQ/demapper Metal | EQ/demapper Metal；DFT/CE CPU | `0x4601` | 0.0461% | 67.842 / 320.171 | 7,404 | 7,272 / 132 | 32 | 2/4 FAILED |
| 6 | `cpu_gpu` + LDPC Metal | LDPC Metal；DFT/CE/EQ CPU | `0x4601` | 0.0271% | 74.660 / 332.919 | 7,572 | 7,215 / 357 | 1 | 2/3 FAILED |
| 7 | `cpu_gpu` + DFT/CE/EQ/LDPC Metal + grid on | 全模块 Metal + device grid | `0x4601` | 3.4182% | 188.944 / 886.431 | 5,456（CRC 日志 5,298） | 4,924 / 374 | 1 | 1/6 FAILED |
| 8 | fused GPU（`--phy_pipeline gpu`） | CE/EQ/demapper Metal；DFT CPU；LDPC auto | `0x4601` | 0.0272% | 67.816 / 335.237 | 7,614 | 7,493 / 121 | 0 | 2/6 FAILED |
| 9 | fused GPU + DFT Metal + LDPC Metal | DFT/CE/EQ/LDPC Metal | `0x4601` | 0.0273% | 81.251 / 314.418 | 7,040 | 6,795 / 245 | 2 | 2/7 FAILED |
| 10 | depth-3 AI（`--phy_pipeline npu`） | 全 PHY CPU/DSP；AI receiver ANE | `0x4601` | 0.1426% | 68.639 / 306.448 | 7,312 | 7,114 / 198 | 11 | 1/2 FAILED |
| 11 | 显式 CPU + `OCUDU_DFT_BACKEND=generic` | 全 CPU；CPU DFT 实际为 fftw（vDSP 关闭） | `0x4601` | 0.1812% | 63.803 / 203.510 | 7,326 | 7,221 / 105 | 11 | 1/3 FAILED |
| 12 | 显式 CPU + host assembly 修复复验 | 全 CPU；CPU DFT 为 vdsp | `0x4601` | 0.0291% | 64.724 / 207.683 | 7,235 | 7,062 / 173 | 14 | MET（3/6 applicable） |
| 13 | 显式 CPU + 接收侧 probe/continuity 回归 | 全 CPU；CPU DFT 为 vdsp | `0x4601` | 0.0294% | 64.522 / 203.280 | 7,665 | 7,374 / 291 | 32 | MET（4/7 applicable） |
| 14 | post-FF fused GPU（CE host-scalar 修复前） | CE/EQ/demapper Metal；DFT CPU；LDPC auto | `0x4601` | 0.0447% | 52.275 / 320.989 | 9,105 | 8,728 / 377 | 5 | NOT MET（1/7 applicable failed） |
| 15 | post-FF fused GPU（CE host-scalar 修复后） | CE/EQ/demapper Metal；DFT CPU；LDPC auto | `0x4601` | 0.0274% | 57.150 / 451.529 | 8,604 | 8,283 / 321 | 8 | MET（7/8 applicable） |

说明：

- 各轮的 ping 持续时间和手机/RF 条件不完全相同，CRC/时延是功能记录，不是控制变量后的性能比较。
- RTT 完整统计（min/avg/max/mdev、pipe、packets、duplicates）在各轮详情中。
- RF underflow 数由完整 ocudu 日志统计；第 4 轮最终为 14（此前核验时看到 6，最终日志为 14）。
- 第 1–12 轮的 `[ul_pipeline]`（以及若干其他性能 probe）都打印过 `no samples recorded`，但 PUSCH
  `crc=OK` 日志大量存在；这是探针采样问题，不是没有解码成功。第 13 轮已恢复出数。
- 第 1–12 轮使用恢复前的 6-check contract 输出；`a95fafd42d` 恢复了 `radio sample continuity`
  检查后，新运行的 contract 总数为 7（CPU/真实 UE 预期 4 个 applicable：ce、cfo、host sample
  assembly、radio continuity）。第 13 轮实测为 `4/7`；历史轮次的 contract 计数不能与新轮次直接比较。

- 第 14/15 轮是 fast-forward 后在 `apple-silicon` 上追加的 gpu 验证，不属于 WP4 的 13 个模式
  arm；其中第 15 轮是 CE host-scalar 修复后的正式空口复验。

## 2. 分轮详情

### 2.1 CPU 模式（第 1 轮）

```bash
sudo ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml
```

实际解析：`mode=cpu fused=no device_grid=no`；`dft=channel_estimator=equalizer=demapper=cpu`，
`ldpc_decoder=auto`，`receiver=classic`。没有写 `--phy_pipeline` 时 `auto` 解析为 CPU。

- UE：RNTI `0x4602`，gNB 日志出现 UE Context Setup / RRC Reconfiguration 完成；AMF 侧
  IMSI `001010123456789` 已注册。
- ping：31,934 transmitted，31,916 received，+38 duplicates，0.0563663% loss，time 320638 ms；
  RTT min/avg/max/mdev = 11.518/66.481/341.026/53.564 ms，pipe 34。
- PUSCH：22,261 hops；21,983 `crc=OK`、278 `crc=KO`（98.75% OK）；46 条
  `Real-time failure in RF: underflow`。
- Contract（mode=cpu，1/3 FAILED）：
  - `ce device estimates: 0 device, 267117 host -> OK`；
  - `host sample assembly: 12651412 of 13624590 ... 973179 copied -> FAILED`；
  - `cfo compensation -> OK`；
  - `dft radio inputs` / zero-copy / lane host participation 不适用。
- 备注：`[ul_pipeline]`、`[ul_dft_wait]` 等 probe 无样本记录。
- 原始日志：`doc_chinese/work_tmp/real_ue_20261230_cpu/gnb.log`。

### 2.2 `cpu_gpu` 空模块参数控制臂（第 2 轮）

```bash
sudo ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml \
  --expert_phy.phy_pipeline cpu_gpu
```

实际解析：`mode=cpu_gpu fused=no device_grid=no`；但
`dft=channel_estimator=equalizer=demapper=cpu`、`ldpc_decoder=auto`，是 CPU 等价控制臂；没有发生
模块 GPU offload。

- UE：RNTI `0x4601`。
- ping：26,740 transmitted，26,736 received，+32 duplicates，0.0149589% loss，time 268496 ms；
  RTT min/avg/max/mdev = 12.752/67.598/358.811/54.675 ms，pipe 36。
- PUSCH：18,601 hops；18,321 `crc=OK`、280 `crc=KO`（98.49% OK）；114 条 RF underflow。
- Contract（mode=cpu_gpu，2/3 FAILED）：
  - `ce device estimates: 0 device, 223206 host -> FAILED`：当前检查在非 CPU mode 下要求
    至少一次 device CE；该轮 CE 没有 offload，因此失败，这是 mode/契约语义而不是数据面异常；
  - `host sample assembly: 9327188 of 10044664 ... 717477 copied -> FAILED`（最终日志口径
    9327325/10044804、717480 copied，约 7.14%）；
  - `cfo compensation -> OK`。
- 原始日志：`doc_chinese/work_tmp/real_ue_20261230_cpu_gpu_control/gnb.log`。

### 2.3 DFT / FFT Metal offload（第 3 轮）

```bash
sudo ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml \
  --expert_phy.phy_pipeline cpu_gpu \
  --expert_phy.pusch_dft_type metal
```

实际解析：`mode=cpu_gpu`；`dft=metal`；CE/EQ/demapper 为 CPU，LDPC `auto`，receiver classic。

- UE：RNTI `0x4601`。
- ping：11,066 transmitted，11,063 received，+14 duplicates，0.0271101% loss，time 111130 ms；
  RTT min/avg/max/mdev = 13.819/67.549/316.353/53.970 ms，pipe 32。
- PUSCH：7,774 hops；7,579 `crc=OK`、195 `crc=KO`（97.49% OK）；6 条 RF underflow。
- Contract（mode=cpu_gpu，2/4 FAILED）：
  - `dft radio inputs: 531209 transform(s) ... plain route 531209; 0 buffer wrap -> OK`；
    日志显式有 `dft=metal`，`metal_stats dft` 显示 350,511 commits / 531,209 transforms；
  - `ce device estimates: 0 device, 93284 host -> FAILED`（CE 未 offload，当前契约规则）；
  - `host sample assembly: 3679489 of 3962527 ... 283038 copied -> FAILED`（最终日志口径
    3679631/3962672、283042 copied，约 7.14%）；
  - `cfo compensation -> OK`。
- 备注：DFT Metal 实际运行且 DFT 检查通过；但本轮 CRC-KO 率（2.51%）高于 CPU/控制臂，且
  SINR 中位数约 19.5 dB 并不低。该差异记入待分析项，暂不用于性能结论。
- 原始日志：`doc_chinese/work_tmp/real_ue_20261230_dft_metal/gnb.log`。

### 2.4 CE MMSE Metal offload（第 4 轮）

```bash
sudo ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml \
  --expert_phy.phy_pipeline cpu_gpu \
  --expert_phy.pusch_channel_estimator_algo metal_mmse
```

实际解析：`mode=cpu_gpu`；`dft=cpu`；`channel_estimator=metal_mmse`；equalizer/demapper 为 CPU；
LDPC `auto`，receiver classic。

- UE：RNTI `0x4656`。
- ping：10,222 transmitted，10,219 received，+12 duplicates，0.0293485% loss，time 101744 ms；
  RTT min/avg/max/mdev = 12.274/65.612/208.824/51.796 ms，pipe 21。
- PUSCH：9,249 hops；9,041 `crc=OK`、208 `crc=KO`（97.75% OK）；最终日志 14 条 RF underflow。
- Contract（mode=cpu_gpu，1/4 FAILED，是目前最干净的一条）：
  - `ce device estimates: 110891 device, 0 host -> OK`；
  - `zero-copy wraps: 46011 hits, 6249 creates, 0 failures, 0 misaligned -> OK`；
  - `host sample assembly: 5754593 of 6197254 ... 442662 copied -> FAILED`（约 7.14%）；
  - `cfo compensation -> OK`；
  - `host device data crossings` 在 `cpu_gpu` 下不适用；日志同时显示每 hop 仍存在 CE 的
    cfo/pilots power/sigma2 三次 host scalar 读取。
  - `[mmse_time_sum]`：9,249 次 GPU CE，mean total 597.9 us，gpu_path 596.7 us（gpu_wait
    294.6 us）；`hops_gpu=9249`、`hops_no_gpu=0`，没有 CPU fallback。
- 备注：这一轮手机侧日志的 SINR 中位数约 5.7 dB（此前约 18–19 dB），调制几乎全是 QPSK，
  且 `epre=-inf`；PUSCH `t` 均值约 1.1 ms（此前约 60 us）。这些性能/测量异常按当前约定先记录，
  暂不结论；需要确认手机/RF 条件是否变化。
- 原始日志：`doc_chinese/work_tmp/real_ue_20261230_ce_metal/gnb.log`。

### 2.5 EQ / demapper Metal offload（第 5 轮）

```bash
sudo ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml \
  --expert_phy.phy_pipeline cpu_gpu \
  --expert_phy.pusch_channel_equalizer_backend metal
```

说明：用户消息中这一参数显示为 `meta`，但启动日志和实际运行显示为 `equalizer=metal`；若命令行
直接传 `meta`，会被参数校验拒绝。此处记录实际生效的命令。

实际解析：`mode=cpu_gpu`；`dft=cpu`；`channel_estimator=cpu`；`equalizer=metal`；
`demapper=metal`；LDPC `auto`，receiver classic。

- UE：RNTI `0x4601`。
- ping：10,835 transmitted，10,830 received，+12 duplicates，0.0461467% loss，time 108762 ms；
  RTT min/avg/max/mdev = 14.098/67.842/320.171/53.733 ms，pipe 32。
- PUSCH：7,404 hops；7,272 `crc=OK`、132 `crc=KO`（98.22% OK）；32 条 RF underflow。
- Contract（mode=cpu_gpu，2/4 FAILED）：
  - `ce device estimates: 0 device, 88844 host -> FAILED`（CE 未 offload，当前契约规则）；
  - `zero-copy wraps: 30267 hits, 14934 creates, 0 failures, 0 misaligned -> OK`；
  - `host sample assembly: 6503250 of 7003500 ... 500251 copied -> FAILED`（最终日志口径
    6503387/7003640、500254 copied，约 7.14%）；
  - `cfo compensation -> OK`；`dft radio inputs` 不适用；
  - lane 统计确有 EQ/demapper GPU 路径：`lanes=7404`、`equalizer ch_re device=88844 host=0`、
    `demapper=2727` 次 batch dispatch、`zero-copy wraps` 正常。
- 备注（性能细节先记录，后续分析）：PUSCH `t` 均值约 523.6 us（此前 CPU/控制/DFT 约 60 us）；
  `ul_gpu_lane` 的 EQ/demap lane 7404 个，commit->completion mean 329.8 us、queue wait mean
  303.6 us、device busy mean 26.2 us；SINR 中位数约 22.6 dB；256QAM 占 2,727/7,404。
- 原始日志：`doc_chinese/work_tmp/real_ue_20261230_eq_metal/gnb.log`。

### 2.6 LDPC Metal offload（第 6 轮）

```bash
sudo ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml \
  --expert_phy.phy_pipeline cpu_gpu \
  --expert_phy.pusch_ldpc_decoder_type metal
```

实际解析：`mode=cpu_gpu`；`dft=cpu`；`channel_estimator=cpu`；`equalizer=cpu`；`demapper=cpu`；
`ldpc_decoder=metal`，receiver classic。

- UE：RNTI `0x4601`。
- ping：11,086 transmitted，11,083 received，+14 duplicates，0.0270612% loss，time 111628 ms；
  RTT min/avg/max/mdev = 13.945/74.660/332.919/55.528 ms，pipe 34。
- PUSCH：7,572 hops；7,215 `crc=OK`、357 `crc=KO`（95.29% OK）；1 条 RF underflow。
- Contract（mode=cpu_gpu，2/3 FAILED）：
  - `ce device estimates: 0 device, 90860 host -> FAILED`（CE 未 offload，当前契约规则）；
  - `host sample assembly: 3686033 of 3969574 ... 283542 copied -> FAILED`（最终日志口径
    3686170/3969714、283545 copied，约 7.14%）；
  - `cfo compensation -> OK`；
  - `dft radio inputs`、`zero-copy wraps`、`lane host participation` 均不适用。
  - **LDPC decoder 没有单独的 contract check**；LDPC offload 的证据是
    `ldpc_time_sum: calls=9837 ok=9329 ko=508` 和 `metal_stats ldpc_decoder commits=9838 waits=9838
    max_in_flight=5`。日志末尾的 `FAILED` 不是 LDPC 自身的失败。
- 备注（性能细节先记录，后续分析）：`ldpc_time_sum` mean wall 4,608.3 us，gpu 3,300.0 us；
  PUSCH `t` 均值约 3,969.6 us（median 2,635.3 us，p95 14,682.3 us），ping 平均 RTT 74.660 ms。
- 原始日志：`doc_chinese/work_tmp/real_ue_20261230_ldpc_metal/gnb.log`。

### 2.7 全模块 Metal + device grid（第 7 轮）

```bash
sudo ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml \
  --expert_phy.phy_pipeline cpu_gpu \
  --expert_phy.pusch_dft_type metal \
  --expert_phy.pusch_channel_estimator_algo metal_mmse \
  --expert_phy.pusch_channel_equalizer_backend metal \
  --expert_phy.pusch_ldpc_decoder_type metal \
  --expert_phy.device_resource_grid on
```

实际解析：`mode=cpu_gpu`；`device_grid=yes`；`dft=metal`；`channel_estimator=metal_mmse`；
`equalizer=metal`；`demapper=metal`；`ldpc_decoder=metal`，receiver classic。

- UE：RNTI `0x4601`。
- ping：10,561 transmitted，10,200 received，+14 duplicates，3.41824% loss，time 106918 ms；
  RTT min/avg/max/mdev = 16.594/188.944/886.431/140.911 ms，pipe 88。
- PUSCH：contract 的 `ul slots by PUSCH hops` 为 5,456 hops；ocudu 日志中可配对的 PUSCH
  CRC 记录为 5,298 条（4,924 `crc=OK`、374 `crc=KO`），另有 2 条 PUSCH 行没有 CRC 字段；
  PUSCH 记账与 CRC 日志相差 158 条。RF underflow 1 条。
- Contract（mode=cpu_gpu，1/6 FAILED）：
  - `dft radio inputs: 701162 transforms (handover 280448 / plain 420714); 0 buffer wrap -> OK`；
  - `ce device estimates: 63572 device, 0 host -> OK`；
  - `zero-copy wraps: 329122 hits, 9993 creates, 0 failures -> OK`；
  - `lane host participation: 5298/5298 lanes -> OK`；
  - `host device data crossings` 在 `cpu_gpu` 下不适用；仍记录到每 hop 3 次 CE host scalar
    读取（cfo/pilots power/sigma2）；`cfo compensation -> OK`；
  - `host sample assembly: 3627611 of 3906658 ... 279219 copied -> FAILED`（最终日志口径
    3627748/3906798、279222 copied，约 7.14%）。
  - 最后一个 `-> FAILED` 仍是 `host sample assembly`；`host device data crossings` 是
    `-> not applicable`，不是失败的来源。
- 模块 offload 证据：
  - CE：`[mmse_time_sum] calls=5298 hops_gpu=5298 hops_no_gpu=0`；
  - DFT：`metal_stats dft commits=280493 transforms=420717 radio_inputs=280448 radio_zero_copy=280448`；
  - EQ/demapper：`metal_stats burst commits=5298 ... dispatches=5743`；
  - LDPC：`ldpc_time_sum calls=9336 ok=8678 ko=658`、`metal_stats ldpc_decoder commits=9337 waits=9337`。
  - LDPC decoder 本身没有单独的 contract check。
- 备注（性能细节先记录，后续分析）：全模块 arm 的 ping 丢包 3.41824%、平均 RTT 188.944 ms；
  `ldpc_time_sum` mean wall 3,724.3 us；`mmse_time_sum` defer_wait mean 2,059.6 us；
  `ul_gpu_lane` 5298 lanes，period p99 约 237.9 ms；PUSCH `t` 会显著升高。性能分析按当前约定后置。
- 原始日志：`doc_chinese/work_tmp/real_ue_20261230_all_gpu/gnb.log`。

### 2.8 fused GPU 模式（第 8 轮）

```bash
sudo ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml \
  --expert_phy.phy_pipeline gpu
```

实际解析：`mode=gpu fused=yes device_grid=yes`（DFT 是 HOST CPU，故启动行带
`written by the HOST DFT`）；`dft=cpu`；`channel_estimator=metal_mmse`；`equalizer=metal`；
`demapper=metal`；`ldpc_decoder=auto`；receiver classic。

- UE：RNTI `0x4601`。
- ping：11,035 transmitted，11,032 received，+14 duplicates，0.0271862% loss，time 110730 ms；
  RTT min/avg/max/mdev = 13.507/67.816/335.237/55.084 ms，pipe 34。
- PUSCH：7,614 hops；7,493 `crc=OK`、121 `crc=KO`（98.41% OK）；0 条 RF underflow。
- Contract（mode=gpu，2/6 FAILED）：
  - `ce device estimates: 91363 device, 0 host -> OK`；
  - `zero-copy wraps: 71965 hits, 9342 creates, 0 failures -> OK`；
  - `lane host participation: 7614/7614 lanes -> OK`；
  - `host device data crossings: 3.00 read(s) per hop -> FAILED`：每 hop 3 次 CE host scalar
    读取（cfo/pilots power/sigma2）；这是 fused GPU 下已知的默认 CE host-scalar 契约，和前面
    `cpu_gpu` 下该项不适用不同；
  - `cfo compensation -> OK`；`dft radio inputs` 不适用（DFT 仍是 CPU）；
  - `host sample assembly: 3568838 of 3843364 ... 274527 copied -> FAILED`（最终日志口径
    3568975/3843504、274530 copied，约 7.14%）；
  - 因此 2 of 6 失败：CE host scalar crossings（已知预期）与 lower PHY host assembly。
- 性能观察（后续分析）：`[mmse_time_sum]` mean total 552.0 us、gpu_wait 277.2 us；
  `ul_gpu_lane` 7,614 lanes、busy mean 425.0 us、host stage->lane commit mean 1,057.9 us；
  PUSCH `t` 均值约 1,299.3 us（中位 1,257.9 us，p95 1,685.3 us）；ping RTT 平均约 67.8 ms。
- 原始日志：`doc_chinese/work_tmp/real_ue_20261230_fused_gpu/gnb.log`。

### 2.9 fused GPU + DFT Metal + LDPC Metal（第 9 轮）

```bash
sudo ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml \
  --expert_phy.phy_pipeline gpu \
  --expert_phy.pusch_dft_type metal \
  --expert_phy.pusch_ldpc_decoder_type metal
```

说明：用户消息中 LDPC 参数写作 `meta`；启动日志实际是 `ldpc_decoder=metal`，与实际运行一致。

实际解析：`mode=gpu fused=yes device_grid=yes`；`dft=metal`；`channel_estimator=metal_mmse`；
`equalizer=metal`；`demapper=metal`；`ldpc_decoder=metal`；receiver classic。

- UE：RNTI `0x4601`。
- ping：10,986 transmitted，10,983 received，+14 duplicates，0.0273075% loss，time 111675 ms；
  RTT min/avg/max/mdev = 18.175/81.251/314.418/60.217 ms，pipe 32。
- PUSCH：7,040 hops；6,795 `crc=OK`、245 `crc=KO`（96.52% OK）；2 条 RF underflow。
- Contract（mode=gpu，2/7 FAILED）：
  - `dft radio inputs: 584707 transforms (handover 353766 / plain 230941), 0 buffer wraps -> OK`；
  - `ce device estimates: 84476 device, 0 host -> OK`；
  - `zero-copy wraps: 418338 hits, 9724 creates, 0 failures -> OK`；
  - `lane host participation: 7040/7040 lanes -> OK`；
  - `host device data crossings`: 3.00 reads/hop（CE cfo/pilots power/sigma2），在 `gpu` 下
    适用并 FAILED（当前默认 CE host-scalar 已知行为）；
  - `host sample assembly: 5019417 of 5405526 ... 386110 copied -> FAILED`（最终日志口径
    5019552/5405666、386115 copied，约 7.14%）；
  - `cfo compensation -> OK`；LDPC 无单独 contract check。
- 模块 offload 证据：DFT `metal_stats dft commits=230953 transforms=230953 radio_inputs=353766`；
  CE `[mmse_time_sum] hops_gpu=7040`；EQ `metal_stats burst commits=7040`；
  LDPC `ldpc_time_sum calls=9204 ok=8835 ko=369`、`metal_stats ldpc_decoder commits=9205`。
- 性能观察（后续分析）：`ldpc_time_sum` mean wall 3,496.3 us、gpu 3,032.0 us；
  `[mmse_time_sum]` mean total 461.9 us、defer_wait 2,168.2 us；PUSCH `t` 均值约 4,564 us；
  ping 平均 RTT 81.251 ms。`ul_gpu_lane` 7040 lanes，period p99 165.1 ms。
- 原始日志：`doc_chinese/work_tmp/real_ue_20261230_fused_gpu_metal_dft_ldpc/gnb.log`。

### 2.10 depth-3 AI / npu 模式（第 10 轮）

```bash
sudo ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml \
  --expert_phy.phy_pipeline npu
```

实际解析：`mode=npu fused=no device_grid=no`；`dft=cpu`；`channel_estimator=cpu`；
`equalizer=cpu`；`demapper=cpu`；`ldpc_decoder=auto`；`receiver=ai`；`receiver_backend auto`
在 npu 下解析为 AI。

AI arm 启动信息：

- 模型绑定：`AI ARM ACTIVE over 4 model(s)`，默认
  `CeB36_e120d.mlmodelc`，覆盖 Qm={2,4,6,8}（QPSK/16QAM/64QAM/256QAM），geometry 612
  subcarrier(s)，PURE 模式（`OCUDU_DEPTH3_FALLBACK=none`），compute units `cpu_ne`；
- 启动日志没有 `AI ARM INACTIVE`；`narrow-band buckets` 报告 `1 path(s) did not load`，对应
  缺少的 612 满带 bucket（root 模型本身覆盖 612），不是 AI 绑定失败；
- 启动时 `startup grace = 0 s`，`--pusch_reporting_source` 为 classic（默认）。

- UE：RNTI `0x4601`。
- ping：10,521 transmitted，10,506 received，+14 duplicates，0.142572% loss，time 105602 ms；
  RTT min/avg/max/mdev = 15.675/68.639/306.448/54.031 ms，pipe 30。
- PUSCH：7,312 hops；7,114 `crc=OK`、198 `crc=KO`（97.29% OK）；11 条 RF underflow。
- Contract（mode=npu，1/2 FAILED）：
  - `host device data crossings` 在 npu 下不适用；但计数显示
    `depth3: host grid read for the input plane 116997 read(s), 572817312 bytes`，证明 depth-3
    receiver 正在读取输入资源网格；
  - `cfo compensation -> OK`；
  - `host sample assembly: 5033652 of 5420856 ... 387205 copied -> FAILED`（最终日志口径
    5033788/5420996、387209 copied，约 7.14%）；
  - `dft radio inputs`、`ce device estimates`、`zero-copy wraps`、`lane host participation` 不适用；
  - 日志最后那个 `-> FAILED` 仍是 lower PHY 的 host sample assembly，不是 AI receiver。
- 性能观察（后续分析）：PUSCH `t` 均值约 1,206 us（median 929.5 us，p95 3,583.5 us）；
  中位 SINR 22.5 dB；本轮未出现 GPU LDPC 路径（LDPC 仍是 CPU/auto）。
- 原始日志：`doc_chinese/work_tmp/real_ue_20261230_npu/gnb.log`。

### 2.11 显式 CPU + vDSP-off（`OCUDU_DFT_BACKEND=generic`，第 11 轮）

```bash
sudo env OCUDU_DFT_BACKEND=generic ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml \
  --expert_phy.phy_pipeline cpu
```

实际解析：`mode=cpu fused=no device_grid=no`（`expert_phy --phy_pipeline cpu`）；`dft=cpu (auto)`；
`channel_estimator=cpu (auto)`；`equalizer=cpu (auto)`；`demapper=cpu`；`ldpc_decoder=auto`；
receiver classic。启动日志：

```text
[lower_phy] DFT backend: rx=cpu tx=cpu (expert_phy --pusch_dft_type auto; CPU implementation: fftw)
```

`OCUDU_DFT_BACKEND=generic` 关闭 vDSP；本构建实际落到 FFTW，所以这轮不是 vDSP，而是明确的
vDSP-off 对照。

- UE：RNTI `0x4601`。
- ping（目标 `10.45.0.3`）：10,483 transmitted，10,464 received，+12 duplicates，0.181246% loss，
  time 105204 ms；RTT min/avg/max/mdev = 11.976/63.803/203.510/51.483 ms，pipe 21。
- PUSCH：7,326 hops；7,221 `crc=OK`、105 `crc=KO`（98.57% OK）；11 条 RF underflow。
- Contract（mode=cpu，1/3 FAILED）：
  - `ce device estimates: 0 device, 87904 host -> OK`；
  - `host sample assembly: 6906302 of 7437556 ... 531255 copied -> FAILED`（最终日志口径
    6906439/7437696、531258 copied，约 7.14%）；
  - `cfo compensation -> OK`；`dft radio inputs`、zero-copy、lane host participation 不适用。
- 性能观察（后续分析）：PUSCH `t` 均值约 51.9 us；中位 SINR 22.5 dB；256QAM 4,238/7,326。
- 原始日志：`doc_chinese/work_tmp/real_ue_20261230_cpu_generic/gnb.log`。

### 2.12 host sample assembly 修复复验 / 显式 CPU（第 12 轮）

```bash
sudo ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml \
  --expert_phy.phy_pipeline cpu
```

启动日志显示 `Built ... using commit 1c65e7b8e1`；该二进制在构建时已包含 `a3a82b86df` 的
host assembly 修复（该修复的提交晚于这次构建）。后续的 CE 契约提交 `846a5290d0` 尚未链接进
本次运行。

实际解析：`mode=cpu fused=no device_grid=no`；`dft=cpu (auto)`；
`channel_estimator=cpu (auto)`；`equalizer=cpu (auto)`；`demapper=cpu`；`ldpc_decoder=auto`；
receiver classic；CPU 实现为 vdsp。

- UE：RNTI `0x4601`。
- ping（目标 `10.45.0.4`）：10,311 transmitted，10,308 received，+12 duplicates，0.0290951% loss，
  time 103666 ms；RTT min/avg/max/mdev = 11.139/64.724/207.683/51.455 ms，pipe 21。
- PUSCH：7,235 hops；7,062 `crc=OK`、173 `crc=KO`（97.61% OK）；14 条 RF underflow。
- Contract（mode=cpu，`MET (3 of 6 checks applicable)`）：
  - `ce device estimates: 0 device, 86812 host -> OK`；
  - `cfo compensation -> OK`；
  - `host sample assembly: 4516414 of 4516414 ... 0 copied -> OK`（最终日志口径
    4516568/4516568、0 copied）；`[ul_host] symbols=4516568 in_place=4516568 ... assembled=0`；
  - 其他检查（DFT radio inputs、zero-copy、lane host participation、host device crossings）
    在本轮 CPU 模式下不适用；
  - 日志中没有 `Unable to align the uplink receive stream to slot boundaries` 警告。
- 原始日志：`doc_chinese/work_tmp/real_ue_20261230_cpu_host_assembly_fix/gnb.log`。

### 2.13 接收侧 probe / lane-grid / continuity 回归 / 显式 CPU（第 13 轮）

```bash
sudo ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml \
  --expert_phy.phy_pipeline cpu
```

构建版本：`a95fafd42d`。日志时间 2026-12-30 14:05:09–14:08:02（约 173 s）；`mode=cpu`，
CPU DFT 为 vdsp。

- UE：RNTI `0x4601`。
- ping（目标地址未在补充消息中注明）：10,209 transmitted，10,206 received，+12 duplicates，
  0.0293858% loss，time 102488 ms；RTT min/avg/max/mdev = 13.907/64.522/203.280/51.045 ms，
  pipe 21。
- PUSCH：7,665 hops；7,374 `crc=OK`、291 `crc=KO`（96.2% OK）；32 条 `Real-time failure in RF:
  underflow`，45 条 `late`。
- Contract（mode=cpu，`MET (4 of 7 checks applicable)`）：
  - `radio sample continuity: 0 gaps over 340183 blocks ... 7 timestamp-0 blocks, 0 radio receive
    overflow(s) -> OK`；
  - `host sample assembly: 4762534 of 4762534 symbols ... 0 copied -> OK`；
  - `ce device estimates: 0 device, 91972 host -> OK`；`cfo compensation -> OK`；
  - 其余检查不适用。
- 探针（shutdown stderr）：
  - `[ul_pipeline] samples=7374 mean=625.8us median=603.0us min=247.0us max=2473.0us p95=742.0us
    p99=820.0us`，`stale=0`；样本数恰好等于本轮 CRC-OK 数 7,374；
  - `[ul_time_frequency] samples=7326 mean=544.0us median=521.2us`；
  - `[ul_channel_estimation] samples=7326 mean=20.0us median=18.5us`；
  - `[ul_equalization_demod] samples=7326 mean=29.5us median=27.2us`；
  - `[ul_ldpc_decode] samples=7326 mean=31.8us median=24.0us`；`[ul_fapi_mac] samples=7374`；
  - `[ul_rx_wait] samples=340160 mean=497.1us median=473.2us`，startup 样本
    101,257.3 us 单独排除；`[ul_rx_wait_hop] samples=4777`；
  - `[ul_rx] blocks=340183 samples=3918827513 gaps=0 gap_samples=0 ts0_blocks=7
    rx_overflows=0 rx_lates=0 rx_other=0 rx_no_data=0`；
  - `[ul_rx_timing] calls=340183 recv(max=101257us over 1ms=22 over 5ms=6)
    loop(max=660us over 1ms=0 over 5ms=0) slip(max=12909us over 1ms=18) load1(max=3.59)`；
  - CPU 模式下按设计无样本/不适用：`[ul_dft_wait]` 无样本、`[ul_by_size]` 的 `iq2llr_*` 为
    `nan`（仅 fused lane 记录）、`[ul_gpu_lane]` 无 lane（其 paired/phase 的 `MISMATCH` 是 CPU
    无 GPU lane 时的配对观测，不是 contract 失败）。
  - 残余探针计数差异：`[ul_rx_wait_hop]` 4,777 条，而 pipeline/hops 为 7,374/7,665；
    `[ul_ldpc_decode]`/phase 三段为 7,326，少 48 条。功能契约通过，但这些差异留作后续 probe/性能
    分析时核对。
- 原始日志：`doc_chinese/work_tmp/real_ue_20261230_cpu_probe_restore/gnb.log`；
  用户提供的 shutdown stdout/stderr 摘要在同目录 `probe_shutdown_1408.txt`。

### 2.14 fast-forward 后 fused GPU 复验（第 14/15 轮）

两轮都在 `apple-silicon` 上运行同一命令，用于关闭剩余 pending：

```bash
sudo ./build/apps/gnb/gnb -c ./configs/pinned_mcs27.yml \
  --expert_phy.phy_pipeline gpu
```

#### 第 14 轮：`69461a8881`（CE host-scalar 修复前，WP1b 复验）

- 日志时间 2026-12-30 15:18:59–15:21:42（约 163 s），`mode=gpu fused=yes device_grid=yes`
  （host DFT），receiver=classic。
- UE RNTI `0x4601`。ping 目标 `10.45.0.6`：11,176 transmitted，11,171 received，+14 duplicates，
  0.0447387% loss，time 111,758 ms；RTT min/avg/max/mdev = 15.324/52.275/320.989/36.912 ms，
  pipe 33。
- PUSCH：9,105 hops；8,728 `crc=OK`、377 `crc=KO`；RF underflow 5 条、late 5 条。
- Contract：`mode=gpu`，7 个 applicable 检查中 6 个 OK，仅 `host device data crossings` 失败：
  27,315 host reads / 9,105 hops = 3.00 reads/hop（ce cfo、pilots power、sigma2 各 9,105 次），
  0 host writes。其余检查均通过。
- WP1b 计数（本轮的关键验证）：
  - `[ul_rx_wait_hop] samples=9073`；
  - `[ul_gpu_pipeline] samples=9072`、`stale=1`，合计 9,073；
  - `[ul_gpu_lane] lanes=9105`，`dropped=0`；
  - `[ul_pipeline] samples=8727`、`stale=1`，合计 8,728 = CRC-OK hops；
  - 9,105 hops 中 32 个跳过 LDPC 解码，故 `[ul_gpu_pipeline]`/wait-hop 的 9,073 与实际解码
    起点一致；`[ul_ldpc_decode] samples=8696`（8,728 CRC-OK 中 32 个跳过）也吻合。
  - 结论：`15482136f9` 的 wait-hop registry 修复在真实 UE 上验证通过。
- 原始日志：`doc_chinese/work_tmp/real_ue_20261230_gpu_post_ff/gnb.log`。

#### 第 15 轮：`47e5ff0b42`（CE host-scalar 修复后，正式空口复验）

- 日志时间 2026-12-30 19:01:13–19:03:59（约 166 s），`mode=gpu fused=yes device_grid=yes`
  （host DFT），receiver=classic；构建包含 `47e5ff0b42`（CE host-scalar 策略）。
- UE RNTI `0x4601`。ping 目标 `10.45.0.7`：10,947 transmitted，10,944 received，+14 duplicates，
  0.0274048% loss，time 109,758 ms；RTT min/avg/max/mdev = 14.061/57.150/451.529/54.672 ms，
  pipe 46。
- PUSCH：8,604 hops；8,283 `crc=OK`、321 `crc=KO`；RF underflow 8 条、late 25 条。
- Contract：`mode=gpu`，`contract MET (7 of 8 checks applicable)`，全部 applicable 检查 OK：
  - `radio sample continuity: 0 gaps over 325605 blocks ...`；
  - `ce device estimates: 103238 device, 0 host`；
  - `zero-copy wraps: 88685 hits, 10312 creates, 0 failures`；
  - `lane host participation: tail measured for 8604 of 8604 lanes`；
  - `host device data crossings: 0 host read(s) (0 bytes) and 0 host write(s) (0 bytes) of device data
    over 8604 device hop(s) = 0.00 read(s) + 0.00 write(s) per hop ... -> OK`；
  - `cfo compensation`、`host sample assembly` 均 OK。
- 探针：
  - `[ul_pipeline] samples=8280`、`stale=3`，合计 8,283 = CRC-OK hops；
  - `[ul_gpu_pipeline] samples=8494`、`stale=3`，合计 8,497；
  - `[ul_rx_wait_hop] samples=8497`；`[ul_gpu_lane] lanes=8604`、`dropped=0`；
  - `[ul_ldpc_decode] samples=8212`（8,283 CRC-OK 中 71 个跳过 LDPC 解码）；
  - `[ul_rx] blocks=325605 gaps=0`，`radio sample continuity` 通过；
  - `[ul_pipeline] median=1331.0us p99=1609.0us`（第 14 轮分别为 1741.0/2542.0 us）；
  - `mmse_time_sum mean total=29.8us, gpu_wait=0.0us, defer_wait=750.8us`。
- `[ce_sigma2] samples=8604 first=0 min=0 max=0`：fused lane 的 host scalar 已按设计关闭；真实 UE
  的 CRC-OK 与 ping 仍正常。`cpu_gpu` + CE Metal + CPU equalizer 的 test-mode 仍保留 3 reads/hop，
  证明策略按消费路径生效。
- 结论：CE host-scalar crossing 已关闭；`host device data crossings` 从第 14 轮的 3.00 reads/hop
  变为 0.00，contract 通过。WP1b wait-hop 计数同样闭合。
- 原始日志：`doc_chinese/work_tmp/real_ue_20261230_gpu_ce_fixed/gnb.log`。

## 3. 跨轮观察与待分析项

> 详细问题清单见 §7；本节保留跨轮观察。以下性能/契约观察以 WP4 的第 1–13 轮为对象；fast-forward
> 后第 14/15 轮的结果见 §2.14，CE host-scalar 与 WP1b wait-hop 计数已由第 15 轮关闭。

功能方面：

- WP4 的十三轮均完成手机接入和 ping 流量；PUSCH 均持续出现 `crc=OK`。
- CPU 模式和 CPU 等价控制臂的数据面相同；`cpu_gpu` 的 mode 名本身不产生 offload。
- DFT Metal 轮的 DFT 契约通过，CE Metal 轮的 CE 与 zero-copy 契约通过，EQ/demapper Metal 轮的
  zero-copy 契约也通过；LDPC Metal 轮有 LDPC GPU 统计；全模块轮的 DFT/CE/zero-copy/lane host
  participation 契约全部通过；fused GPU 的 CE/zero-copy/lane participation/cfo 通过，但
  CE host-scalar crossings 失败，各 arm 都没有 CPU fallback；fused GPU + DFT/LDPC Metal 的
  DFT/CE/zero-copy/lane participation/cfo 全部通过，CE host-scalar crossings 仍失败；
  depth-3 npu 的 AI arm 绑定/覆盖正常，host device data crossings 不适用，但 depth3 读取了
  116,997 次输入网格。
- 第 1–11 轮共有的 `host sample assembly` 失败（约 7.14% 复制）是 lower PHY 接收分块问题；
  第 12 轮在修复后 0 复制、contract MET，已通过真实 UE 复验；第 13 轮再次 100% in-place。

性能/测量记录（当前先不做结论）：

- CPU vDSP-off（generic→fftw）：ping 丢包 0.181%、平均 RTT 63.8 ms；PUSCH `t` 均值约 51.9 us；
  本轮是 CPU FFT 实现对照，不改变四个目标模式的结论。
- DFT Metal：CRC-KO 率 2.51%，高于 CPU 的 1.25% 和控制的 1.50%；SINR/其他条件需要对齐后再判断。
- CE Metal：PUSCH `t` 从约 60 us 升到约 1.1 ms，且 SINR/EPRE 显著异常；需要确认 RF 条件并进一步
  分析 CE MMSE 的测量与延迟。
- EQ/demapper Metal：PUSCH `t` 约 524 us，EQ/demap lane 的 commit->completion mean 约 330 us、
  queue wait 约 304 us；MCS/256QAM 比例和 SINR 也不同于 CPU 轮，暂不做性能结论。
- LDPC Metal：`ldpc_time_sum` 的 mean wall 约 4.6 ms、gpu 约 3.3 ms；PUSCH `t` 均值约 3.97 ms，
  本轮 ping 平均 RTT 74.66 ms；暂不做性能结论。
- 全模块 Metal：ping 丢包 3.42%、平均 RTT 188.9 ms；`ldpc_time_sum` mean wall 约 3.72 ms；
  `mmse_time_sum` defer_wait 均值约 2.06 ms；`ul_gpu_lane` period p99 约 237.9 ms。另有
  contract PUSCH hop（5,456）与 CRC 日志（5,298）不一致的 158 条差额，待性能分析时核对。
- fused GPU：ping 丢包 0.027%、平均 RTT 67.8 ms；PUSCH `t` 均值约 1.3 ms；`ul_gpu_lane`
  7,614 lanes、busy mean 425 us；`host device data crossings` 因 CE host scalar 默认行为
  失败，`host sample assembly` 仍失败。
- fused GPU + DFT/LDPC Metal：ping 丢包 0.027%、平均 RTT 81.3 ms；PUSCH `t` 均值约 4.56 ms；
  `ldpc_time_sum` mean wall 约 3.50 ms；`host device data crossings` 和 `host sample assembly`
  仍失败，DFT/CE/zero-copy/lane participation/cfo 全部通过。
- depth-3 npu：ping 丢包 0.1426%、平均 RTT 68.6 ms；PUSCH `t` 均值约 1.21 ms；AI arm 绑定
  4 个调制，PUSCH CRC-OK 7,114/7,312；AI 相关 contract 没有独立通过/失败项。
- WP4 十三轮的 RF underflow 数分别为 46、114、6、14、32、1、1、0、2、11、11、14、32；fast-forward
  后第 14/15 轮分别为 5 和 8。各轮 ping RTT 平均约 52–189 ms，最大值和时延尾分布有差异，暂不做
  模式性能结论。第 15 轮 `[ul_pipeline]` median 1331.0us、p99 1609.0us，继续作为性能观察记录。
- probe 采样：第 1–12 轮 `[ul_pipeline]` 等 probe 都出现 `no samples recorded`，但 PUSCH CRC-OK
  正常。补回接收侧 probe/timing、lane-grid 与 `td_capture`（`75710a50bd`）以及
  `ul_rx_stats`/continuity 检查（`a95fafd42d`）后，第 13 轮真实 UE 已输出 `[ul_pipeline] samples=7374`
  等全套数据；fast-forward 后第 14/15 轮进一步验证 wait-hop 计数闭合，见 §2.14 和 ISS-10。

## 4. 测试覆盖检查与后续项

### 4.1 已覆盖

| 维度 | 已覆盖的真实 UE arm |
|---|---|
| 模式 | CPU（`auto`→CPU 及显式 `--phy_pipeline cpu`）；`cpu_gpu`；fused `gpu`；depth-3 `npu` |
| `cpu_gpu` 模块 | 空模块控制臂；DFT Metal；CE `metal_mmse`；EQ/demapper Metal；LDPC Metal；全模块 Metal + grid on |
| fused GPU | 默认（DFT CPU、LDPC auto）；DFT Metal + LDPC Metal |
| depth-3 | 默认 `CeB36_e120d` 模型，Qm={2,4,6,8} 全覆盖；PURE/no fallback |
| contract | 各轮分别验证了 DSP/CE/EQ/demapper/LDPC 路径、zero-copy、lane host participation、DFT handover、CE host-scalar crossings 等项 |
| CPU FFT | 第 1–10 轮 CPU DFT 侧默认记录 `CPU implementation: vdsp`；第 11 轮 `OCUDU_DFT_BACKEND=generic` 后实际为 `fftw`。vDSP 与 vDSP-off 两条链都有真实 UE 记录。 |

说明：模式层面的四个目标入口都有真实 UE 记录；CPU 空模块参数、显式 CPU、`cpu_gpu` 控制臂、
各单模块和全模块 arm、fused GPU 的组合及 depth-3 均有至少一轮功能运行。vDSP 与 vDSP-off
（本构建为 fftw）的两条 CPU FFT 链均已覆盖。

### 4.2 尚未覆盖的可选变体

CPU FFT A/B 已完成：第 1–10 轮默认 vDSP，第 11 轮 `OCUDU_DFT_BACKEND=generic` 关闭 vDSP，
启动日志实际 `CPU implementation: fftw`；`--phy_pipeline cpu` 也已在第 11 轮用真实 UE 跑通。
当前 `--dft_factory vdsp` 仍不是合法 CLI 值；如果要在命令行直接选 vdsp，需要另外加一个
CLI 取值，这不属于“未覆盖 backend”的问题。

**其他可选算法/参数变体（不影响四个模式的覆盖）**

- CE：`--pusch_channel_estimator_algo metal_nn_mmse` 和 `helena` 尚未用真实 UE 跑；目前只覆盖
  CE `metal_mmse`。
- LDPC：GPU 的 `metal_flooding`、`metal_persistent`、`metal_async`、`metal_lls`，以及 CPU 的
  `generic`/`neon`/`avx2`/`avx512` 尚未逐一跑；目前覆盖 `auto` 和 `metal`。
- depth-3：显式 `--pusch_receiver_backend ai`（npu 已隐含）、显式 `--pusch_receiver_model`/
  按 Qm 的 model slots、`--pusch_reporting_source net`、非零
  `--depth3_startup_grace_s` 尚未做专门的 UE 运行；默认模型和默认选项已覆盖。
- 其他组合：不写 `--phy_pipeline` 但给 GPU 模块参数（会解析为 `cpu_gpu`）；fused GPU 只开
  DFT Metal 或只开 LDPC Metal 的中间组合；`cpu_gpu` 仅部分模块时打开 `device_resource_grid`。
- 非法组合（`gpu+ai`、`cpu+ai`、`cpu_gpu+ai`、`npu+classic`、`npu` + 模块 offload 等）已在
  配置校验/`du_low_phy_pipeline_test` 层面覆盖，不能作为真实 UE 运行。

### 4.3 当前后续项

- CPU FFT A/B 已完成（vDSP 默认 + vDSP-off/generic→fftw）；后续可选补 CE 算法、LDPC 变体和
  depth-3 参数。
- lower PHY `host sample assembly` 已修复并经第 12 轮真实 UE 复验；WP1b 接收侧 probe/timing、
  lane-grid、`td_capture` 和 `ul_rx_stats`/continuity 已补回（`75710a50bd`、`a95fafd42d`），并在
  第 13 轮真实 UE 上验证出数；第 14/15 轮进一步确认 wait-hop 计数闭合（`[ul_rx_wait_hop]` =
  `[ul_gpu_pipeline]` 含 stale、lane 与解码起点一致）。该 pending 已关闭。
- CE host-scalar crossings 已在 `47e5ff0b42` 修复，并由第 15 轮真实 UE 验证：`host device data
  crossings` 为 0 reads/0 writes、contract MET；`cpu_gpu` CE-Metal/CPU-equalizer test-mode 仍保留
  3 reads/hop，`OCUDU_CE_HOST_SCALARS=1` A/B 开关仍有效。
- 仍需后续关注：CRC-KO 率与延迟作为性能项持续优化；`metrics_enabled` probe 与备份 lower PHY
  测试文件恢复的历史决策（按现有结论为 upstream 设计/等价覆盖）。
  AI 性能验收以最终 CRC-KO（及 ping/延迟）为准，不要求 reception 覆盖率/拒绝率统计；当前 counters
  仅作可选诊断。Gate B 的可清理项已由 `b384b2dac8` 完成；REUSE lint 只剩 26 个按决定不补许可证的
  doc_chinese 参考资产（25 个第三方 PDF + 1 个 WIP `burn`）。
- 全量测试（代码 `a95fafd42d`，源码快照 `2f73a9d3b0`）已通过：macOS **13,745 tests, 0 failed**
  （719.08 s）；Ubuntu **13,708 tests, 0 failed**（669.66 s）。CE 契约口径已在无射频 `cpu_gpu`
  test-mode 中验证（见上），证据和日志在 `doc_chinese/work_tmp/full_tests_20261230_receive_probe/`
  和 `doc_chinese/work_tmp/ce_contract_cpu_gpu_20261230/`。
- **`15482136f9`（`[ul_rx_wait_hop]` map fix）后全量测试已通过**：macOS **13,746 tests, 0 failed**
  （642.71 s，含新增回归测试）；Ubuntu **13,708 tests, 0 failed**（674.78 s）。证据在
  `doc_chinese/work_tmp/full_tests_20261230_slot_wait_fix/`。
- **`47e5ff0b42`（CE host-scalar gpu fix）后全量测试已通过**：macOS CTest 注册 **13,762** 项，
  其中 16 项 `DISABLED`，实际执行 **13,746** 项全部通过（0 failed，609.74 s）；Ubuntu
  **13,708/13,708** 通过（0 failed，676.57 s）。证据在
  `doc_chinese/work_tmp/full_tests_20261230_ce_host_scalar_fix/`。
- **CTest 计数口径**：macOS 的 `ctest -N` 注册总数是 13,762；`100% tests passed out of 13746`
  是 CTest 汇总行，不含 16 个 `DISABLED`（8 个 OFH integration、7 个 RLC stress、1 个
  du_high_benchmark）。当前 Ubuntu 构建注册/执行均为 13,708。
- **DIFI RX loopback 测试稳定性（test-only，`6e7f8d5133`）**：一次后续完整 macOS 测试中，
  `radio_difi_rx_stream_loopback_test` 的 `RxReassembly.StraddlingPacketTailIsCarriedOver` 失败；
  根因是 raw UDP fragment 发送后未等待 loopback 投递，`receive()` 在数据报到达前读到全零。
  CPU 负载下可复现（修复前第 27 次重复失败）。修复后三个 raw-send 点都使用已有的
  `wait_for_loopback_delivery()`；500 次失败用例、1000 次 raw-send 测试在负载下通过，DIFI binary
  27/27；完整 macOS CTest `100% tests passed out of 13746`（注册 13,762，16 DISABLED，0 failed，
  545.86 s）。Ubuntu 受影响 target 编译并 27/27 通过；上一次完整 Ubuntu 结果（47e5 的
  13,708/13,708）不因这个 test-only 改动而失效。证据在
  `doc_chinese/work_tmp/full_tests_20261230_difi_loopback_fix/`。

## 5. 追加模板

后续每轮按这个格式追加到 §2：

````markdown
### 2.x <模式/arm>（第 N 轮）

```bash
<完整启动命令>
```

- 实际解析：`mode=...`、`dft=...`、CE/EQ/demapper/LDPC、receiver。
- UE：RNTI。
- ping：packets、loss、time、RTT min/avg/max/mdev、pipe。
- PUSCH：hops、crc=OK/KO、RF underflow。
- Contract：适用检查数、失败项、CE/DFT/zero-copy/host assembly 数据。
- 备注与原始日志路径。
````

## 6. 原始日志位置

以下文件位于被 Git 忽略的 `doc_chinese/work_tmp/`，用于保留完整证据：

- `real_ue_20261230_cpu/gnb.log`、`ping_stats.txt`
- `real_ue_20261230_cpu_gpu_control/gnb.log`、`ping_stats.txt`
- `real_ue_20261230_dft_metal/gnb.log`、`ping_stats.txt`
- `real_ue_20261230_ce_metal/gnb.log`、`ping_stats.txt`
- `real_ue_20261230_eq_metal/gnb.log`、`ping_stats.txt`
- `real_ue_20261230_ldpc_metal/gnb.log`、`ping_stats.txt`
- `real_ue_20261230_all_gpu/gnb.log`、`ping_stats.txt`
- `real_ue_20261230_fused_gpu/gnb.log`、`ping_stats.txt`
- `real_ue_20261230_fused_gpu_metal_dft_ldpc/gnb.log`、`ping_stats.txt`
- `real_ue_20261230_npu/gnb.log`、`ping_stats.txt`
- `real_ue_20261230_cpu_generic/gnb.log`、`ping_stats.txt`
- `real_ue_20261230_cpu_host_assembly_fix/gnb.log`、`ping_stats.txt`
- `real_ue_20261230_gpu_post_ff/gnb.log`、`summary.txt`（第 14 轮）
- `real_ue_20261230_gpu_ce_fixed/gnb.log`、`summary.txt`（第 15 轮）

其中的 `gnb.log` 是从当轮 `/tmp/gnb.log` 复制；终止时的 contract stdout/stderr 以本文件记录的
数值和终端输出为准。


## 7. 真实 UE 测试发现的问题汇总（含处理状态）

> 本节归集 2026-12-30 第 1–13 轮真实商用 UE 接入/流量测试（以及 fast-forward 后第 14/15 轮
> 对剩余 pending 的复验）中观察到的功能、契约、性能和观测问题；
> 每个问题的处理状态写在该项中；性能条目的原因按要求留待后续分析，当前不做结论。逐轮数据见
> §2，覆盖检查见 §4，原始日志见 §6。表中的“轮次”指 §1 的轮次编号。
>
> **2026-12-30 范围澄清与用户决定**：性能项主要是时间延迟异常（fused/分模块 GPU、depth-3 网络
> 仍为 WIP），可以延后到 fast-forward 后继续。CRC-OK 目前不能确定是异常，用户明确不把它作为
> fast-forward 前必须项，但要求记录并在 fast-forward 后继续关注。已确认并修复的 CRC-OK 计数异常
> 是 `[ul_pipeline]` 等探针无样本；第 13 轮 `[ul_pipeline] samples=7374` 与 CRC-OK 完全相等。
> 第 3/6/7/9 轮的 CRC-KO 率差异处于不同 SINR/调制/RF 条件下（CPU 各轮自身也有 1.25%–3.80% 的
> KO 波动），尚无证据指向确定性 CRC 解码 bug；后续以同条件 A/B 继续核查。

### 7.1 问题索引

| ID | 类别 | 摘要 | 出现轮次 | 状态 |
|---|---|---|---|---|
| ISS-01 | 功能 / 契约 | lower PHY `host sample assembly` 失败，约 7.14% 符号被复制 | 1–11 | 已修复并经第 12 轮真实 UE 验证 |
| ISS-02 | 契约 / 性能 | fused GPU 下 CE 每 hop 3 次 host scalar 读取，`host device data crossings` 失败 | 8、9、14 | 已修复（`47e5ff0b42`）；第 15 轮真实 UE 验证 0 reads、contract MET |
| ISS-03 | 契约口径 | `cpu_gpu` 中 CE 仍为 CPU 的 arm，`ce device estimates` 判 FAILED | 2、3、5、6 | 已修复并经 cpu_gpu host-CE test-mode 验证 |
| ISS-04 | 功能 / 质量 | DFT Metal 轮 CRC-KO 率高于 CPU/控制臂 | 3 | 非阻断；fast-forward 后继续关注/A-B |
| ISS-05 | 性能 / 测量 | CE `metal_mmse` 轮 SINR/EPRE 异常，PUSCH `t` 约 1.1 ms | 4 | 待定位 |
| ISS-06 | 性能 | EQ/demapper Metal、fused GPU 的 GPU lane/PUSCH 延迟明显升高 | 5、8 | 待分析 |
| ISS-07 | 性能 / 质量 | LDPC Metal 的 wall/PUSCH 延迟明显升高，CRC-KO 偏高 | 6、7、9 | 非阻断；延迟 WIP，CRC-KO 后继续关注 |
| ISS-08 | 功能 / 计数 / 性能 | 全模块 `cpu_gpu` 轮 ping 丢包 3.42%、RTT 高；PUSCH hop 与 CRC 日志差 158 | 7 | 非阻断；fast-forward 后继续定位 |
| ISS-09 | 性能 | depth-3 `npu` 轮 PUSCH `t` 约 1.2 ms | 10 | 待性能分析；AI 性能以最终 CRC-KO 衡量 |
| ISS-10 | 可观测性 | 多个性能 probe 无样本；AI 逐 reception 统计未留档；部分 stdout/stderr 未保存 | 1–15 | 接收侧 probe/lane-grid/td_capture/continuity 与 wait-hop 计数已补、并经第 14/15 轮验证；AI 覆盖率计数不作为性能门槛（按用户决定） |

### ISS-01 lower PHY `host sample assembly` 失败

- **现象**：第 1–11 轮每一轮的 contract 都因 `host sample assembly` 失败，复制比例约 7.14%
  （约 1/14 个符号）。CPU 模式同样失败，因此不是某个 GPU offload 引入的问题。
- **数据**：各轮检测到的复制数/总符号数在 §2 各小节；最终日志口径例如第 11 轮为
  531,258/7,437,696，第 7 轮为 279,222/3,906,798（第一份 contract 输出为
  279,219/3,906,658）。
- **影响**：所有模式 contract 不干净；目前 ping 和 PUSCH CRC-OK 仍正常，未观察到直接的数据面
  丢失，但无法排除它影响上层统计/性能。若 contract 作为验收门，这是当前唯一的共性阻断项。
- **根因方向**：lower PHY 接收分块/符号边界对齐：radio 流起始不在 slot 边界时，接收块边界会切分
  一个 OFDM 符号，导致每个 slot 有一个符号被复制。
- **修复**：`a3a82b86df` 在接收侧建立 slot 相位，最多丢弃两个初始相位块，之后每个接收块都是
  完整 slot；新增 `ReceivePhaseBlocksAreDropped` 测试，`lower_phy_test` 672/672 通过。
- **真实 UE 复验（第 12 轮）**：4,516,568/4,516,568 symbols 原地读取、0 copied；
  `host sample assembly -> OK`；`contract MET (3 of 6 checks applicable)`。未出现相位对齐失败警告。
- **状态**：已关闭；真实 UE 复验通过。

### ISS-02 fused GPU 的 CE host-scalar crossings

- **现象**：fused GPU 的 `host device data crossings` 失败，CE 每 hop 仍有 3 次 host scalar
  读取（cfo、pilots power、sigma2），而 fused lane 的 contract 允许 0 次 host read/write。
- **数据**：第 8 轮 7,614 hops，22,842 reads（3.00 reads/hop）；第 9 轮 7,040 hops，
  21,120 reads（3.00 reads/hop）。在 `cpu_gpu`、`npu` 下该检查为 not applicable，但 CPU_gpu
  的 CE 轮同样能看到 3 次/hop 的读取（如第 7 轮 15,894 reads/5,298 device hops）。
- **影响**：fused lane 的 host-device 零 crossing 目标未达到；这是功能和契约问题，也可能贡献
  延迟。当前 ping/PUSCH 仍正常。
- **backup 对照（2026-12-30）**：备份分支 `d3ae697288` 的
  `port_channel_estimator_metal_mmse_impl.cpp` 已有相同的 `host_reads_device_scalars()`（环境变量
  未设置时返回 `true`）和同样的三处 host scalar 记录（`ce: cfo scalar (host read)`、
  `ce: pilots power scalar (host read)`、`ce: sigma2 scalar (host read)`）；`host device data
  crossings` 检查也在 backup 的 `phy_pipeline_crossings.h` 中。因此第 8/9 轮的 3 reads/hop
  不是本次 merge 的遗漏，而是 Apple 侧已有行为。
- **注释与默认值的不一致**：当前和 backup 的注释都写 `Zero (THE DEFAULT)`，但两处实现都是
  `(env == nullptr) || ...`，即未设置时开启。这是 merge 前就存在的不一致，不是本次引入。
- **快速修复调研（2026-12-30）**：不是一行开关。`host_reads_device_scalars` 默认开启是提交
  `6ed82cab3f` 为了修复 AI/CPU 消费路径得到零噪声方差（会导致部分 reception CRC 失败）而做的；
  之前把三处读取降为 0 的 S5 实验曾因 LLR 改变被门否决并回退。安全做法需要按 GPU-resident/无
  host consumer 模式条件化，并重新做 CE 三张离线网、contract 和测量/统计验证，不能只翻默认值。
  按用户指示（只有快速修复才在 fast-forward 前做），当时列为 fast-forward 后第一个工作项。
- **修复（`47e5ff0b42`，2026-12-30 fast-forward 后）**：给 CE factory 增加 host-consumer 需求开关；
  translator 对 fused lane 传 false（AI arm 与 CPU-equalizer 路径保持 true）；环境变量
  `OCUDU_CE_HOST_SCALARS` 保留显式 0/1 覆盖。无射频 `gpu` test-mode：`host device data crossings`
  0 reads / 0 writes，`contract MET`；`cpu_gpu` + CE Metal + CPU equalizer 仍为 3.00 reads/hop；
  设置 `OCUDU_CE_HOST_SCALARS=1` 也能恢复 3.00 reads/hop 的 A/B 参考臂。
- **真实 UE 复验（第 15 轮，`47e5ff0b42`）**：`host device data crossings: 0 host read(s) (0 bytes)
  and 0 host write(s) (0 bytes) over 8604 device hop(s)`，`contract MET (7 of 8 checks applicable)`，
  其余 applicable 检查全部 OK；`ce device estimates: 103238 device, 0 host`。第 14 轮（修复前）为
  3.00 reads/hop 且 contract 失败。ping 0.0274% loss、PUSCH 8,283/8,604 CRC-OK。
- **状态**：已关闭；真实 UE 与无射频 test-mode 均验证通过。

### ISS-03 `ce device estimates` 的 mode-level 判定

- **现象**：`cpu_gpu` 模式下，如果该 arm 没有把 CE offload（CE 仍为 CPU），
  `ce device estimates` 仍会 FAILED；第 2、3、5、6 轮均如此。
- **对照**：CPU 模式（第 1、11 轮）的 host CE 为 OK；CE 确为 GPU 的轮次（第 4、7、8、9 轮）
  也 OK；`npu` 轮该检查不适用。
- **影响**：这是契约口径造成的“非 offload arm 失败”，会让 contract 通过数把有意保留 CPU CE
  的设计选择计为失败；不是 PUSCH 数据面失败。
- **修复**：`846a5290d0` 新增 `phy_pipeline_ce_expectation`，应用发布有效的 CE
  backend；host 期望要求 host estimates、无 device estimates，device 期望要求至少一次 device
  estimate。CE 契约单测已扩展为 host/device 两种期望并通过。
- **验证（2026-12-30，无射频 test-mode）**：`--expert_phy.phy_pipeline cpu_gpu` 下解析为
  `mode=cpu_gpu`、`channel_estimator=cpu (auto)`；`ce device estimates: 0 device, 77352 host -> OK`，
  `radio sample continuity` 0 gaps，`contract MET (4 of 7 checks applicable)`。证据见
  `doc_chinese/work_tmp/ce_contract_cpu_gpu_20261230/`。
- **状态**：契约判定已修复并用 `cpu_gpu` host-CE 的无射频运行验证；真实 UE 的 `cpu_gpu`
  空模块控制臂尚未重跑，但该轮不新增契约风险。

### ISS-04 DFT Metal 的 CRC-KO 率异常

- **现象**：第 3 轮 DFT Metal 的 CRC-KO 率高于 CPU 和 `cpu_gpu` 控制臂，但 SINR 并不更低。
- **数据**：DFT Metal 7,579 OK / 195 KO = 2.51%（7,774 hops）；CPU 21,983 / 278 = 1.25%；
  `cpu_gpu` 控制臂 18,321 / 280 = 1.50%。DFT Metal 轮 SINR 中位数 19.5 dB（CPU 19.2 dB），
  `tcr` 均值 0.6645（CPU 0.7044、控制 0.6048），RF underflow 6 条；DFT `radio inputs` contract
  本身通过（531,209 transforms）。
- **影响**：可能是射频/链路条件差异，也可能是 DFT 输出/时序或测量问题；不能仅凭这几轮判定。
- **后续**：需要同一 UE/位置/链路条件下的 CPU 与 DFT Metal A/B，以及 DFT 输出/时延的单独核对。
- **状态**：待同条件 A/B。

### ISS-05 CE `metal_mmse` 的测量与延迟异常

- **现象**：第 4 轮 CE Metal 后，SINR/EPRE 和调制选择明显恶化，PUSCH 处理时间显著升高。
- **数据**：SINR 中位数 5.7 dB（此前 CPU/DFT/控制约 18–19 dB）；`epre=-infdB`；QPSK 7,213/9,249，
  64QAM 仅 80/9,249；PUSCH `t` 均值 1,113.1 us；CE `[mmse_time_sum]` 平均 total 597.9 us
  （gpu_path 596.7 us、gpu_wait 294.6 us）；CRC 9,041 OK / 208 KO；RF underflow 14 条。
  当轮 ping 仍正常（平均 RTT 65.6 ms），CE device contract 也 OK。
- **影响**：CE offload 的功能路径可用，但测量/SINR 和 PUSCH 延迟存在大幅差异；会直接影响调度
  和吞吐。尚不能区分是 RF 条件变化还是 CE Metal 的测量/性能问题。
- **后续**：先确认手机/RF 条件，再在同条件做 CPU CE 与 CE Metal A/B，并核对 CE 的 SINR/EPRE
  标量输出。
- **状态**：待定位。

### ISS-06 EQ/demapper Metal 与 fused GPU 的延迟

- **现象**：EQ/demapper Metal 及 fused GPU 的 PUSCH/lane 延迟明显高于 CPU 轮。
- **数据**：第 5 轮 EQ/demapper Metal：PUSCH `t` 均值 523.6 us；EQ/demap lane commit->completion
  mean 329.8 us，queue wait mean 303.6 us，device busy mean 26.2 us；当轮 ping 正常。第 8 轮
  fused GPU：PUSCH `t` 约 1,299.3 us，lane host stage->lane commit mean 1,057.9 us，
  `[mmse_time_sum]` mean total 552.0 us；`host device data crossings` 另见 ISS-02。
- **影响**：GPU 路径的功能和 CRC 检查通过，但高延迟可能影响实时性和吞吐；原因可能包含 GPU
  queue/Synchronization 或调度批量策略。
- **后续**：按模式做同条件 CPU 对照和更细的 GPU queue/device-time 分解。
- **状态**：待分析（性能后处理）。

### ISS-07 LDPC Metal 的延迟与 CRC

- **现象**：LDPC Metal 轮的 LDPC wall time、PUSCH 时间明显升高，CRC-KO 率也较 CPU 基线偏高。
- **数据**：第 6 轮 `ldpc_time_sum` mean wall 4,608.3 us（gpu 3,300.0 us），PUSCH `t` 均值
  3,969.6 us；PUSCH 7,215 OK / 357 KO（95.29%）。第 7 轮 LDPC mean wall 3,724.3 us；
  第 9 轮 fused GPU + DFT/LDPC Metal mean wall 3,496.3 us，PUSCH `t` 4,564 us，6,795 OK /
  245 KO（96.52%）。CPU 基线第 1 轮 PUSCH `t` 约 60 us、OK 率 98.75%。
- **影响**：LDPC GPU 路径明显更慢，并且这些轮次的 CRC-KO 更高；但第 7/9 轮还叠加了其他
  offload，且 RF 条件没有控制，不能直接归因。
- **后续**：比较同一链路上的 CPU LDPC 与 Metal LDPC；分解 LDPC GPU kernel 时间、并发度和
  CRC-KO 原因。
- **状态**：待分析。

### ISS-08 全模块 `cpu_gpu` 轮的丢包与 hop/CRC 计数差异

- **现象**：第 7 轮全模块 Metal + grid 的 ping 丢包和 RTT 明显恶化；contract 的 PUSCH hop 数
  与 CRC 日志数不一致。
- **数据**：ping 10,561 transmitted / 10,200 received，3.41824% loss，RTT 平均 188.944 ms、
  最大 886.431 ms（其余多轮丢包 < 0.2%）。contract 的 `ul slots by PUSCH hops` 为 5,456 hops；
  ocudu 日志中带 CRC 的 PUSCH 为 5,298 条（4,924 OK / 374 KO），另有 2 条 PUSCH 行无 CRC 字段，
  合计相差 158 条。`ul_gpu_lane` 有高 queue/wait 尾部（period p99 约 237.9 ms），LDPC wall
  mean 3,724.3 us；RF underflow 1 条。
- **影响**：可能是 offload/排队导致的 PUSCH 丢弃或处理超时，也可能是日志/计数口径差异；需要
  用 FAPI/MAC 计数与 PUSCH 分配记录交叉核对。
- **后续**：核对 PUSCH hop 计数来源、检查丢包与超时；在同条件下比较网格 on/off 和模块组合。
- **状态**：待定位。

### ISS-09 depth-3 `npu` 的 PUSCH 延迟

- **现象**：第 10 轮 depth-3 AI 功能正常，但 PUSCH 处理时间仍明显高于 CPU 基线。
- **数据**：`--phy_pipeline npu`，AI arm 启动为 `AI ARM ACTIVE over 4 model(s)`，覆盖
  Qm={2,4,6,8}，PURE/no fallback；PUSCH 7,114 OK / 198 KO（97.29%），PUSCH `t` 均值
  1,206.3 us（median 929.5 us、p95 3,583.5 us），ping 平均 RTT 68.6 ms；contract 唯一失败为
  ISS-01。没有看到 `AI ARM INACTIVE`；本轮未出现独立的 GPU LDPC 路径。
- **影响**：AI 功能路径可用，但实时性开销需要性能验收。当前 `npu` 为 PURE（无 fallback），
  策略性拒收默认关闭，正常 reception 一律计算；剩下的物理失败在 PURE 下直接体现为 CRC-KO，
  因此性能以最终 CRC-KO 及 ping/延迟衡量，不需要单独的 AI 覆盖率/拒绝率统计。
- **后续**：做 CPU/classic 对 NPU 的同条件延迟与 CRC-KO 对比；AI arm degradation counters 仅作为
  可选诊断。
- **状态**：待性能分析；性能入口为最终 CRC-KO；AI 覆盖率统计非必需。

### ISS-10 性能 probe 与日志留档缺口

- **现象**：性能 probe 没有按预期采样；启动/停止时的一些 stdout/stderr 信息未保存到持久日志。
- **数据**：第 1–12 轮的 `[ul_pipeline]` 都打印 `no CRC-OK samples recorded`；`[ul_time_frequency]`、
  `[ul_channel_estimation]`、`[ul_equalization_demod]`、`[ul_rx_wait]`、`[ul_rx_wait_hop]` 等
  在多数轮为 `no samples`。部分 Metal DFT 轮（如第 7 轮）的 `[ul_dft_wait]` 有样本，说明并非
  所有 probe 都完全关闭，但采样覆盖不稳定。保存的 `gnb.log` 不含启动 stdout/stderr 中的
  contract/AI 文本；第 10 轮日志也没有保存 AI 逐 reception 的接受/拒绝计数。按用户 2026-12-30
  口径，`npu` 的策略性拒收默认关闭（PURE + domain gate off + startup grace 0），性能以最终 CRC-KO
  衡量，因此该覆盖率统计不再是性能 pending。
- **`[ul_pipeline]` 的直接原因（已修复）**：该序列需要 lower PHY 接收路径在 slot 样本到达时调用
  `record_start()` 作为起点，再由 `record_end_crc_ok()` 作为终点配对；当时合并后的
  `lower_phy_baseband_processor.cpp` 没有调用 `record_start()`（接收侧 probe/timing 系列未移植，
  WP1b），所以即使完成端收到了 7,062 个 `crc=OK`，也没有可配对的起点样本，报告打印
  `no CRC-OK samples recorded`。这行不是 PHY/MAC 的解码统计，也不表示没有 CRC-OK TB。
- **第二个配对缺口（已修复）**：`pusch_decoder::configuration.slot` 未从 `pdu.slot` 赋值，导致
  LDPC decoder 的 `record_ldpc_start()` 全部记录成 slot 0，而完成端按真实 slot 记录；因此
  即使有 CRC-OK，`[ul_ldpc_decode]` 以及依赖 phase-segment 的 `[ul_time_frequency]`、
  `[ul_channel_estimation]`、`[ul_equalization_demod]` 也无法配对。`75710a50bd` 同时补回了
  `decoder_config.slot = pdu.slot`。
- **补移植（`75710a50bd`）**：恢复 lower PHY 接收侧 `record_start`、
  `record_thread_cpu_boundary`、`record_rx_wait`、`record_slot_samples_complete`、
  `record_slot_rx_wait`；恢复 `compat::lane_grid` 接收侧 feed 与 P0 报告注册；恢复
  `OCUDU_UL_DUMP_TD` 的 `td_capture`。
- **接收统计与连续性（`a95fafd42d`）**：恢复 `[ul_rx]`（blocks、samples、gaps、ts0、radio
  rx_error 分类）、`[ul_rx_timing]`（receive/loop/slip、overflow context、load）以及
  `radio sample continuity` contract 检查。因而 contract 总数从 6 增至 7；CPU/测试模式预期
  4 个 applicable（CE、CFO、host sample assembly、radio continuity）。
- **真实 UE 验证（第 13 轮，`a95fafd42d`）**：`[ul_pipeline] samples=7374`、`[ul_ldpc_decode]
  samples=7326`、phase 三段各 7,326、`[ul_rx_wait] samples=340160`、`[ul_rx_wait_hop]
  samples=4777`、`[ul_rx] blocks=340183 gaps=0`、`radio sample continuity -> OK`、`contract MET
  (4 of 7 checks applicable)`；`host sample assembly` 4,762,534/4,762,534。
- **无射频 test-mode 验证（`a95fafd42d`）**：运行 10 s，合成 PUSCH 流量，CRC 全 KO：
  - `[ul_rx_wait] samples=17014 mean=497.2us median=497.3us ...`，startup 样本被单独排除；
  - `[ul_rx_wait_hop] samples=5093 mean=497.2us`；
  - `[ul_rx] blocks=17026 ... gaps=0 ...`；`radio sample continuity: 0 gaps ... -> OK`，
    `contract MET (4 of 7 checks applicable)`；
  - `OCUDU_UL_LANE_GRID=1` 时 `[lane_grid]` 显示 `grid armed from 17026 hop(s)`；
  - `OCUDU_UL_DUMP_TD` 已写出 `_td.txt` 与 45 KB `_td.bin`（slot=227 等）；
  - `[ul_pipeline]` 仍打印 `no CRC-OK samples recorded`，这是因为该 test-mode 的 PUSCH 全部
    `crc=KO`，没有 CRC-OK 完成端；需用真实 UE 验证 `[ul_pipeline]`、`[ul_ldpc_decode]` 和
    phase 序列。
  - 证据在 `doc_chinese/work_tmp/real_ue_20261230_cpu_probe_restore/` 和
    `doc_chinese/work_tmp/wp1b_receive_probe_restore_20261230/`。
- **第 13 轮残余观测**：CPU 模式下 `[ul_dft_wait]` 无样本、`[ul_by_size] iq2llr_*` 为 `nan`、
  `[ul_gpu_lane]` 无 lane（paired/phase 的 `MISMATCH` 是 CPU 无 GPU lane 时的观测），均属模式
  预期。`[ul_rx_wait_hop]` 4,777 vs 7,374 个 CRC-OK 的差异已定位：probe 的 slot wait registry
  满 512 时按 slot key（模 SFN 周期）删除最小 key，跨 SFN 回绕时会丢掉新 wait 而保留上一周期的
  idle wait。`15482136f9` 已改为按插入序号淘汰并新增
  `slot_waits_evict_by_insertion_order_across_slot_wrap` 回归测试。
  `[ul_ldpc_decode]`/phase 7,326 少 48 条则是 HARQ 重传中 codeblock CRC 已 OK、跳过 LDPC 解码
  （`record_ldpc_start` 不调用）的预期差异；`[ul_pipeline]` 仍覆盖全部 CRC-OK。
- **第 14 轮真实 UE 复验（`69461a8881`）**：`[ul_rx_wait_hop] samples=9073` 与
  `[ul_gpu_pipeline] samples=9072 + stale=1` 相等，`[ul_gpu_lane] lanes=9105`；9,105 hops 中
  32 个跳过 LDPC 解码，正好解释 9,073 个解码起点；`[ul_pipeline] samples=8727 + stale=1` =
  8,728 CRC-OK。计数闭合。
- **第 15 轮真实 UE 复验（`47e5ff0b42`）**：`[ul_rx_wait_hop] samples=8497` 与
  `[ul_gpu_pipeline] samples=8494 + stale=3` 相等，`[ul_gpu_lane] lanes=8604`；
  `[ul_pipeline] samples=8280 + stale=3 = 8283` CRC-OK；`[ul_ldpc_decode] samples=8212`
  的差额与跳过解码数吻合。wait-hop 残余计数已关闭。
- **影响**：不影响 ping/PUSCH CRC 的功能结论；接收等待/连续性、lane-grid 和调试捕获已恢复；
  新 contract 检查改变了历史 6-check 计数口径。
- **后续**：`metrics_enabled`/baseband metrics 属于 upstream main 移除并迁移到 radio metric
  decorator 的配置，不是本次遗漏（按 WP1 计划采用 main 的设计）；保存完整 stdout/stderr。
  AI reception coverage 统计按用户 2026-12-30 口径不再作为性能 pending；`npu` PURE 的性能由最终
  CRC-KO 衡量。
- **状态**：核心接收侧 series 已由第 13 轮真实 UE 验证，`[ul_rx_wait_hop]` 的 map bug 已修并有
  回归测试；第 14/15 轮真实 UE 验证计数闭合。WP1b 残余计数问题已关闭；AI 覆盖率统计为非必需。

### 7.2 非本轮问题 / 备注

- `--phy_pipeline cpu_gpu` 空模块参数解析为全 CPU 是设计行为，不计为 bug。
- CPU FFT vDSP / vDSP-off 的 A/B 已完成（第 1–10 轮默认 vDSP，第 11 轮
  `OCUDU_DFT_BACKEND=generic` 实际为 FFTW），功能正常，不列入问题；性能比较仍受 RF/链路条件
  影响，留待后续。
- 第 4 轮 contract 1/4 的唯一失败是 host assembly（CE 检查通过，见 §2.4），即 ISS-01；
  第 11 轮的 1/3 失败同样只是 ISS-01，CE 检查通过；第 12 轮修复后 host assembly 已通过。
- 尚未覆盖的可选算法/参数变体（CE `metal_nn_mmse`/`helena`、LDPC 其它变体、depth-3
  model/reporting/grace 等）见 §4.2，属于测试覆盖缺口，不是已观察到的故障。
