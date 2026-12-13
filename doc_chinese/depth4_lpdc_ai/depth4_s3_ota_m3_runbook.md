# depth4 S3-OTA M3 runbook（v1.0）：先让手机接入、能跑数据

> 日期：2026-12-11；状态：**B 腿 attach/数据已通，C 腿数据也通；M4-Z96 的模型覆盖率要用 `cpu` 重跑**
> （`all` 的 fp16 路径会把 42/42 个真实块算成全零，见 §5.1x 与 D68）。
> B 腿 = CPU 前端 + depth4 decode（`--phy_pipeline cpu --pusch_receiver_backend classic`）；
> C 腿 = depth3 网络前端 + depth4 decode（`--phy_pipeline npu --pusch_receiver_model <depth3 bundle>`）。

---

## 0. 一分钟版

```bash
# 0) 构建带 depth4 seam 的 gNB（脚本默认会构建；SKIP_BUILD=1 可跳过）
cmake --build build --target gnb -j8

# 1) B 腿：CPU 前端 + D=8 模型；前 30 s 经典（attach 窗口），之后模型路径打开
OCUDU_DEPTH4_MODEL=/tmp/depth4_engine/g8d8/depth4_g8_d8.mlmodelc \
  bash doc_chinese/depth4_lpdc_ai/tools/fly_m3_depth4.sh m3_b_leg 180
```

运行后：
1. **立刻给手机上电/切飞行模式**，看日志里的 `InitialUL` / `RRC Setup Procedure` / `SRB1`；
2. 30 s 宽限结束后，从手机跑 `ping` 和 `iperf3`（数据测试）；
3. 180 s 到点脚本发一次 SIGINT，打印摘要（attach 标记、depth4 覆盖、无线连续性、`[ul_pipeline]`），日志在 `~/ai_depth3/flight_logs/`。

> **depth4 正确性腿必须用 `OCUDU_DEPTH4_COMPUTE_UNITS=cpu`**（脚本现在默认 `cpu`，日志头 `# depth4 units:`）。
> `all`/`cpu_gpu` 走 fp16 的 ANE/GPU 路径，2026-12-11 实测同 42 个真实块全零输出（D68）；`all` 只用于性能对照。

---

## 1. 目标与判据

M3 只回答一件事：**在 depth4 二进制/模型已就位的链路上，手机能不能接入、能不能跑数据**。它不是模型覆盖率测量。

| 判据 | 通过条件 |
|---|---|
| attach | 日志出现 `InitialUL`、`RRC Setup Procedure`、`RRC Reconfiguration Procedure`、`SRB1`（`SRB2` 视网络配置） |
| 数据 | 手机拿到 IP，`ping` 通；`iperf3` 有上行/下行吞吐（M3 先看通，M4 再看量） |
| 链路 | `radio sample continuity: 0 gaps`；`reception FAILED|degrad` 行为 0（或可解释） |
| depth4 | `depth4: decode-only model bound` 出现；gate/模型调用/CRC/回退行被记录（**可以为 0**，见 §5） |
| 收尾 | 日志里有 `[ul_pipeline]` 摘要（说明是正常 SIGINT，不是 SIGKILL） |

---

## 2. 前置

| 项 | 说明 |
|---|---|
| 电台/核心/手机 | B200 + 核心网（AMF `192.168.31.211`）+ 测试 SIM（PLMN `00101`）；手机在 gNB 启动后上电 |
| gNB 配置 | 默认 **`configs/pinned_mcs04_tx80_rx75.yml`**（MCS 4；采集用的 `tx_gain 80`、`rx_gain 75`，见 §5.2）；`LEG_CONFIG=`（采集脚本同名）或 `CFG=` 可换，两者都设时 `LEG_CONFIG` 优先 |
| 模型 | **D=8** `.mlmodelc`（D=4 在速率匹配块上 0/5，见 M2 runbook） |
| 二进制 | `build/apps/gnb/gnb`，必须带 depth4 seam；脚本默认重建 |
| 权限 | `sudo` 可免密（gNB 要拿电台）；`script(1)` 在 PATH |
| 端口/核心 | gNB 的 `cu_cp.amf.addrs` / `bind_addrs` 与现场一致；不在本脚本内改 |

---

## 3. B 腿（先跑这条）

```bash
export OCUDU_DEPTH4_MODEL=/tmp/depth4_engine/g8d8/depth4_g8_d8.mlmodelc
bash doc_chinese/depth4_lpdc_ai/tools/fly_m3_depth4.sh m3_b_leg 180
```

脚本做的事：
- 检查模型/配置/二进制；拒绝在**残留 gNB** 上启动（`pgrep -f "$GNB -c"`）；
- 默认 `cmake --build build --target gnb`；`SKIP_BUILD=1` 跳过；
- 设 `OCUDU_DEPTH4_COMPUTE_UNITS=all`、`OCUDU_DEPTH4_STARTUP_GRACE_S=30`、`OCUDU_DEPTH4_DEBUG=1`；
- 以 `script -q /dev/null sudo env ... gnb -c <cfg> --expert_phy.phy_pipeline cpu --expert_phy.pusch_receiver_backend classic --log.all_level info` 启动；
- 到点发**一次 SIGINT**（绝不 SIGKILL），然后打印摘要。

`DRYRUN=1` 只跑 gNB 的 `--dryrun`（参数检查，不开电台）：

```bash
OCUDU_DEPTH4_MODEL=... DRYRUN=1 SKIP_BUILD=1 \
  bash doc_chinese/depth4_lpdc_ai/tools/fly_m3_depth4.sh m3_dryrun 10
```

---

## 4. 手机接入与数据

1. **gNB 起来后再给手机上电**（或切一次飞行模式），让 attach 落在前 30 s 的经典窗口里；
2. 看日志（`tail -f <log>`）：
   - `InitialUL` / `RRC Setup Procedure` / `RRC Reconfiguration Procedure` / `SRB1`；
   - gNB 的 `depth-3 receiver arm: classic`（B 腿）；
3. 手机拿到 IP 后先 `ping`（例如 `ping -c 20 8.8.8.8` 或核心网网关），再 `iperf3 -c <server> -t 20`；
4. 到点（或按一次 Ctrl-C）停止；等脚本打印摘要。**只按一次**；第二次会杀掉 gNB、没有 `[ul_pipeline]` 摘要。

---

## 5. 日志里看什么

| 行 | 含义 |
|---|---|
| `depth4: decode-only model bound from '<model>'` | 模型已加载；没有这行 → `OCUDU_DEPTH4_MODEL` 没传进 sudo |
| `depth4 gate: model=1 new_data=1 bg=... rv=... full=... rm=... Nref=... msg=... crc=...` | 每个 CB 的 gate；attach 的 3-PRB Msg3/小 TB 通常是 **BG2/其它 Z**，`gate` 不命中是正常的 |
| `depth4 helper: nof_bits=... filler=... significant=... ones=... crc=1` | 模型路径 CRC 通过（`last_depth4=true`） |
| `depth4 helper: ... crc=0` | 模型 CRC 失败 → 经典回退（安全网） |
| `depth4: attempts=... successes=...` | 每 100 次/首次的覆盖计数 |
| `radio sample continuity: 0 gaps ...` | 无线没丢样 |
| `[ul_pipeline]` | 正常关机的 PHY 摘要 |

★ **M3 的 depth4 覆盖很可能是 0**：`pinned_mcs04` 的 TBS 很小，attach 的 Msg3 只有 3 PRB，基本不进 Z=96/BG1/TBS 261 的包络。
这**不是 M3 失败**：M3 证明"带 depth4 的链路上手机能接入、能跑数据"，模型覆盖留给 M4（换更高的 pinned MCS/更大 TBS）。

### 5.1 M3 首跑（2026-12-11）与诊断

首跑：B 腿、`pinned_mcs04`、D=8 模型、180 s。**attach + PDU 会话成功，ping 失败**；根因不是 depth4。

| 证据（`/tmp/gnb.log`） | 结论 |
|---|---|
| `NG Setup Procedure` 成功，`PDUSessionResourceSetupRequest/Response`，`RRC Reconfiguration Procedure` 成功 | 手机确实接入了，且建立了 PDU 会话 |
| `SRB1`/`DRB1` 配置，`PDCP DRB1 UL`，`GTPU UL TX`（teid `0x00fc0f`/`0x005595`） | 上行用户面通到 UPF |
| `GTPU DL RX SDU` 4×1378 B（03:33:37） | 下行 GTP-U 至少通了一次；随后 `Tunnel removed` |
| **`RLF detected. Cause: 100 consecutive undecoded CSIs`**（03:34:18）；`SE_PHR ph=[-27..-26]dB` | **UE 在最大功率仍不满足 UL 目标**；gNB 的 PUCCH/CSI 连续 100 次解不出，触发 RLF，4 s 后释放 UE |
| 48 次 `UE Create`、24 次 `F1 UE context created` | 手机在 attach/RLF 之间反复重入（3-PRB Msg3 也多次 HARQ 超时） |
| `depth4 gate: ... full=900/14400/12672/13728 ...`（BG2/BG1），**没有 `full=6336`** | depth4 模型路径一次都没命中（Z≠96）；**ping 失败与模型无关** |

诊断：
1. **主因是 UL 覆盖/PUCCH**：`ph=-27 dB` 表示手机已在最大功率（还差 27 dB），PUCCH/CSI 解不出 → RLF → UE 释放；
   手机可能离天线太远/路径损耗太大；先把手机移近，或核 `pinned_mcs04` 的 `p0_nominal_with_grant`/`rx_gain`。
2. **下行**：`GTPU DL RX` 出现过（4×1378 B），说明核心/UPF 到 gNB 的 N3 至少通；但 ping 的 DL 回包没有稳定出现，
   且 UE 被 RLF 释放；需要在核心侧看 UPF 的 N3/路由/NAT，以及 ping 的目标（先 ping 网关，再 ping 8.8.8.8）。
3. **UE churn**：3-PRB Msg3 反复 HARQ 超时，手机重入；先解决 UL 覆盖，再谈数据。
4. **depth4 未命中**：attach/data 的 TB 是 BG2（full 900/14400）或 BG1 Z=192/208（full 12672/13728），
   不是 Z=96；M4 要用 5 PRB/64QAM/TBS 261 的 pinned MCS 才能进包络。

脚本修正：首跑的摘要读的是**console 日志**，而 CU-CP/NGAP/RRC/PDU/GTP-U 在配置的 `log.filename`
（`/tmp/gnb.log`）里，所以摘要把 attach 显示成 0。现在脚本给 gNB 传 `--log.filename "$LOG.gnb"`，
摘要同时读 console（depth4 的 fprintf 调试、PHY）和 gNB 文件日志（attach/NG/PDU/GTP-U/RLF/PH）。

### 5.1b 第二次（tx80/rx75）：UL 已好；release 来自 SMF 的 PDU 会话释放

第二次（`m3_b_leg2`，`pinned_mcs04_tx80_rx75.yml`，2026-12-11 11:52）结果：

| 证据（gNB 文件日志） | 结论 |
|---|---|
| `PUSCH: ... tbs=528 crc=OK sinr=20.4dB`；`SE_PHR ph=[3..25)dB` | **80/75 把 UL 修好了**；手机不再在最大功率 |
| 新 UE（rnti 0x4603）没有 `RLF detected`；`PDUSessionResourceSetupResponse` 03:54:45.496 | attach + PDU 会话建立成功；首跑的 RLF 消失 |
| 03:54:51.573 `RRC Reconfiguration Procedure`；03:54:51.606 **`PDUSessionResourceReleaseResponse`** | **gNB 是在响应 PDU 会话释放**，不是自己 RLF |
| AMF 11:54:51.671 `Receive Update SM context(N2-RELEASED)`（来自 **SMF**）；11:54:51.793 `N1-RELEASED`；`Release SM Context` | **SMF → AMF → gNB** 的 PDU 会话释放；UE 仍注册，PDU 会话/DRB 被释放 |

⇒ 这次不是 gNB/UL 的问题，而是**核心侧 SMF 发起的 PDU 会话释放**（会话建立约 6 s 后）。ping 失败是因为
PDU 会话已经没了；手机会重新注册/重建会话（AMF 日志的开头就是下一次 `InitialUEMessage`）。

需要查 **211 上的 SMF/UPF**：

```bash
ssh <user>@192.168.31.211
grep -nE "PDU Session|N2 release|N4|Release|cause" /var/log/open5gs/smf.log | tail -50
tail -50 /var/log/open5gs/upf.log
```

看 SMF 为什么发 `N2-RELEASED`：是手机主动释放、SMF 的策略/计时器，还是 N4/UPF 关联或 N3 路由问题。
gNB 侧没有可修的；`depth4` 也不是原因（所有 gate 仍是 `full=13728` 等，Z≠96，模型 0 命中）。

★ 另外 `ul_ldpc_decode` 有一次 `max=135041us`（p99 55ms，median 34us）的离群值；模型路径 0 命中，
所以是经典链/主机或 USB 的偶发 stall，和这次 PDU 会话释放不是同一件事，但值得在 M4 时一起记录。

### 5.1c SMF/UPF 证据（2026-12-11 12:00 补）

- **你 tail 的 `smf.log` 是旧的**：最后一条 12/07 12:06，12/11 11:54 的会话不在里面。当前 SMF 的 active log
  在别处（`ps`/`lsof`/`journalctl`/`logger.file.path`/被 rotate）。
- **UPF 日志是活的**，它把会话寿命说清楚了：

| 时间 | UPF 事件 |
|---|---|
| 11:53:14.515 | `[Removed]`（11:34 建立的 10.45.0.3 旧会话） |
| 11:53:15.868 → 11:53:16.159 | `[Added]` 10.45.0.4 → 0.29 s 后 `[Removed]` |
| **11:54:45.528 → 11:54:51.634** | `[Added]` **10.45.0.5** → **6.1 s** 后 `[Removed]` |

⇒ **SMF 删了 N4 会话**，然后给 AMF 发 `N2-RELEASED`；AMF 再通知 gNB（gNB 的
`PDUSessionResourceReleaseResponse` 只是响应）；**gNB/AMF 都是跟随者，SMF 是源头**。

- **历史 SMF 日志已经给出很可能的模式**：
  `OLD Session Will Release [SUPI:imsi-001010123456789, PDU Session identity:1]` 和
  `PDU Session had already been ACTIVATED`。同一个 SUPI + PDU session id 1 重新建立时，SMF 会清理旧会话；
  12/11 的 6.1 s 释放很可能就是同一模式（手机重入/PDU id 复用）。
- **先找 active SMF log**：

```bash
ps -ef | grep -E "open5gs-(smf|upf|amf)"
sudo lsof -p <smf-pid> | grep -i log
ls -lt ./install/var/log/open5gs/
# 然后 grep 11:54:4x / 11:54:5x，看 OLD Session / N2 release / N4 的原因
```

- **先清旧会话再测**：重启 SMF（清掉内存里的旧 session），手机切飞行模式/重新注册，等 AMF/UE 旧上下文消失，
  再 attach；如果 `OLD Session Will Release`/重复激活仍出现，就是 Open5GS 的旧会话/PDU id 复用问题，需要重启或升级。

### 5.1d M3 B 腿 PASS：ping 通了（2026-12-11 12:18 跑，TX80/RX75）

| 证据（`m3_b_leg2_20261211_121850.log.gnb`） | 值 |
|---|---|
| config | **`configs/pinned_mcs27.yml`**（MCS27，256QAM；`tx_gain 80` / `rx_gain 75`） |
| 最终 UE | `ue=1 rnti=0x4602`；`PDUSessionResourceSetupResponse` 04:19:24.251 |
| DRB1 | PDCP UL `RX SDU` **17 428**；PDCP DL `TX PDU` **17 683**（51 B） |
| GTP-U | UL `TX PDU` **8 734**；DL `RX SDU` **8 603** |
| 功控 | `SE_PHR ph=[25..28)dB`（不再 -27 dB） |
| ping | **通**（手机侧确认；上表就是用户面在跑） |

- 首个 UE（`ue=0 rnti=0x4601`）在 04:19:24.641 **RLF**（`100 consecutive undecoded CSIs`），4 s→1 s 计时
  后释放；手机重入后的 `ue=1` 稳定跑数据。**M3 B 腿（attach + data + ping）PASS**；
- **depth4 仍然 0 命中**：所有 gate 是 `full=13728/15840/14784/12672`（Z=208/240/224/192），没有 `full=6336`；
  M3 只验证"带 depth4 的 B 腿能接入、能跑数据"，模型覆盖是 M4 的事；
- 12:17 那次失败是 `sudo: a password is required`（`script` 里的 sudo 需要现场输密码）；12:18 输入后正常。
  下次跑如果 sudo 时间戳过期，终端会提示 `Password:`，输入即可；或提前确认 sudo 可用。

**M4 建议**：
1. 先用当前的 **`pinned_mcs27`（80/75）** 跑 iperf，拿 B 腿吞吐/稳定性（depth4 仍是 0，作为对照）；
2. 再用 **5 PRB / 64QAM / TBS 261** 的配置（`pinned_mcs18` 一带，按现场 RB 数调）让 `full_length=6336`
   命中 Z=96，记录 depth4 的 gate/模型 CRC/回退/时延；
3. 再跑 C 腿（`--phy_pipeline npu` + depth3 bundle）对照；D=8 的 ~8 ms 和 `ul_ldpc_decode` 的
   135 ms 离群值一起记录。

### 5.1e M4 B 腿 iperf（2026-12-11 12:26，`pinned_mcs27` 80/75）

运行：`m3_b_leg2_20261211_122654`，config **`pinned_mcs27.yml`**（MCS27/256QAM，tx80/rx75），
commit `7dbf970893`；最终 UE `ue=2 rnti=0x4603`，`SE_PHR +23..25 dB`；PDU 会话稳定
（`PDUSessionResourceReleaseResponse=0`）；首轮 UE 有 1 次 RLF/4 次 release，重入后稳定。

| 方向 | GTP-U 字节 | 包数 | 约吞吐（354 s） |
|---|---|---|---|
| UL | **434.5 MB** | 307 175 | **≈9.8 Mbps** |
| DL | **8.2 MB** | 154 920 | **≈0.19 Mbps** |

- **上行 9.8 Mbps、下行 0.19 Mbps**：上行好，**下行明显弱**；`pinned_mcs27` 是 256QAM，下行受
  手机 CQI/CSI、PDSCH 调度或 DL 功率影响，M4 要单独看下行。
- depth4 仍然 **0 命中**：gate 是 `full=13728`（Z=208），没有 `full=6336`；模型覆盖要等 Z=96 的配置。
- **gNB 这次跑得久是因为把停止时间加长了（现场确认），随后手动强制退出；不是脚本 `pkill` 权限问题。**
  强制退出跳过了正常关机，所以这次**没有** `[ul_pipeline]`/`ul_ldpc_decode` 摘要；UL/DL 数据来自
  GTP-U 计数。脚本的 `sudo -v` + `sudo pkill -INT` 仍是**防御性**修正（gNB 是 root，普通 `pkill` 发不过去），
  长 iperf 腿用 `LOG_LEVEL=warning` 压掉逐包日志；`depth4 gate` 调试已限制在 Z=96 候选。

### 5.1f 上一腿 stdout 摘要（B 腿 iperf，depth4 0 命中）

| 指标 | 值 |
|---|---|
| `ul_pipeline`（171 190 hops） | mean 657.7µs；median **642**；p95 775；p99 **821**；p99.9 **885**；max 4769 |
| 1 ms 内 | 中位 64%；p99.9 88.5%；`>=1ms` 28；`>=4ms` 2 |
| `ul_ldpc_decode`（169 458） | mean 79.1µs；median **73**；p99 **168**；**max 132 353µs（132 ms）** |
| `stale`（span>8ms，UL HARQ RTT） | **5** 个；mean 20.7ms；max 53.1ms |
| `ul_by_size` | 170 649/171 195 是 ≥768B（iperf 大 TB）；pipe 中位 642µs |
| `ul_mac_pdu_size` | mean 2527B；p99 4097B |
| `ul_time_frequency` | mean 511.7；median 488.5；p99 620；max 16.1ms |
| `ul_rx_wait` | mean 34.3；p99 176；max 14.6ms（startup 100ms 已排除） |

结论：B 腿 CPU 前端的 iperf 上行主链路稳（中位 642µs、p99.9 885µs）；`132 ms` 是 `ul_ldpc_decode`
的离群值（p99 只有 168µs），和 5 个 stale、16.1ms 的 TF、12.9ms 的均衡、14.6ms 的 rx_wait 同属长尾事件，
不是模型（depth4 0 命中）。

### 5.1g C 腿 iperf：depth3 前端起来了，但数据没通（2026-12-11 13:01）

运行 `m3_depth4_c_m4_c_iperf_20261211_130152`，config `pinned_mcs27`，depth3 bundle `SeAllocV6_e120swa`，
`OCUDU_DEPTH3_FALLBACK=none`（PURE），`OCUDU_DEPTH3_TIMING=1`。

- 控制台确认 AI 臂生效：`backend=ai`、`cpu_ne`（CPU+ANE）、`PURE`、4 个 Qm、full-band bundle；
- **但 `.gnb` 8 KB、PDCP/GTPU/SE_PHR 全 0、RLF 2**：**C 腿没有拿到用户面数据**；iperf 没通到 gNB。
- 关键错误：`SeAllocV6_e120swa` 没有 `buckets/base_w*.mlmodelc`，控制台说
  "no narrow-band buckets bound (8 paths tried): every reception uses the full-band bundle"。
  3-PRB 的 Msg3/窄带接收走 full-band 模型，PURE 下 classical 不参与，attach 很可能因此失败/被擦除。
- B 腿同一 config/同一 iperf 是 9.8 Mbps；C 腿 0 ⇒ 不是手机/核心，是 **C 腿 depth3 前端的窄带路径**。

**下一步**：
1. 先确认 C 腿能否 attach：日志里 `InitialUL`/`RRC Setup`/`SRB1`；若没有，先解决 3-PRB Msg3；
2. 用带窄带 buckets 的 bundle（`CeB36_e120d` 等），或显式 `OCUDU_DEPTH3_BUCKETS=...`；
3. 若只是要 C 腿的 iperf 对照、暂时不追窄带，可把 `OCUDU_DEPTH3_FALLBACK` 从 `none` 改成默认，
   让经典链兜住 attach，先把 iperf 跑通，再切回 PURE 测 AI 臂；
4. 任一步都要看 `depth3 timing`/`ul_pipeline`，和 B 腿同口径对比。

### 5.1h C 腿跑完：RRC 起来了但无 PDU/数据；depth3 612-wide 预测 2.3–2.6 ms，UL pipeline 3.3 ms

`m3_depth4_c_m4_c_iperf_20261211_130152`（13:01–13:04，正常退出）：

| 指标 | C 腿 | B 腿（同 config/iperf） |
|---|---|---|
| `RRC Setup Procedure` | 2 | — |
| `PDUSessionResourceSetup*` / `GTPU` / `PDCP DRB1` / `SE_PHR` | **全 0** | 有（9.8 Mbps） |
| `RLF detected` | **2** | 1（首轮） |
| `ul_pipeline` median / p99 / p99.9 | **3353 / 4589 / 5917 µs** | 642 / 821 / 885 µs |
| `ul_pipeline` `>=4ms` | **24 643** | 2 |
| `stale`（span>8ms） | **12**；mean 12.3ms；max 50.3ms | 5 |
| `ul_ldpc_decode` median / p99 / max | 76 / 159 / **126 406 µs** | 73 / 168 / 132 353 µs |
| `depth3-timing` | 612×27 500 / 54 000 forwards；**mean predict 2281 / 2651 µs** | — |

结论：
- **C 腿 attach 只到 RRC，没有 PDU 会话/用户面**；iperf 没通。RRC Setup 2 后 RLF，和“`SeAllocV6_e120swa` 缺窄带 buckets、
  3-PRB Msg3 走 full-band、PURE 不兜底”一致；
- **C 腿的 depth3 前端本身很慢**：612-wide full-band 预测 2.3–2.6 ms，UL pipeline 中位 3.3 ms（B 腿 642 µs，约 5.2×），
  `>=4ms` 24 643 个，stale 12；1 ms slot 下这个前端不可能带 iperf；
- `126 ms` 的 `ul_ldpc_decode` 仍是经典/主机长尾（和 B 腿同类），不是 depth3。

下一步：先换带窄带 buckets 的 bundle（`CeB36_e120d`）或让 `OCUDU_DEPTH3_FALLBACK` 默认兜住 attach，
把 C 腿的用户面跑通；再评估 612-wide depth3 的 2.3–2.6 ms 是否需要 bucketed/更快的模型。**当前 C 腿不能作为 iperf 对照**。

### 5.1i C 腿重跑：iperf3 手机收到 201 MB / 9.69 Mbps；`LOG_LEVEL=warning` 让摘要误报 0

`m3_depth4_c_m4_c_iperf_20261211_131206`（13:12–13:15，正常退出）：

- 手机侧 iperf3（reverse，客户端接收）：4 条流 46.7/51.8/56.8/45.5 MB，
  **SUM 201 MB / 9.69 Mbps（receiver）**；`sender 0`、`interrupt` 是反向测试的正常结果；
- gNB 摘要里的 `PDUSession*`/`GTPU`/`PDCP`/`SE_PHR` 全是 0，是因为这次用了 **`LOG_LEVEL=warning`**：
  这些 attach/PDU/PDCP 行是 **info**，被压掉了；**不是没有数据**。手机收到 201 MB 就是用户面在跑；
- C 腿的 `ul_pipeline`（55 739）：mean 3408 µs、median **3377**、p95 4501、p99 **4675**；
  `stale` **14**（mean 19.5 ms、max **124.3 ms**）；`ul_ldpc_decode` 54 369：median 98 µs、p99 232、
  max 121 690 µs；`depth3-timing` 612-wide **mean predict 2273 / 2652 µs**。

结论：
- **C 腿用户面跑通了**（201 MB/9.69 Mbps，DL）；之前“0 数据”的判断是 `LOG_LEVEL=warning` 造成的假象；
- **C 腿 depth3 前端仍慢**：UL pipeline 3.4 ms（B 腿 642 µs，约 5.3×），612-wide 预测 2.3–2.6 ms；1 ms slot 下
  这个前端只能跑低吞吐；
- 要和 B 腿做正式对比，下一次用 **`LOG_LEVEL=info`**（或只把 PDCP/MAC 降到 warning）让摘要能数 PDU/attach；
- C 腿的 201 MB/9.69 Mbps 是 **DL**；B 腿的 434.5 MB/9.8 Mbps 是 **UL**，方向不同，不能直接相加比较。

### 5.1j TB 覆盖：先"让测试命中当前包络"，再"按真实分布扩模型"

这几次（B/C 腿、iperf）depth4 0 命中的原因不是 seam，而是 **TB 形状不在 Z=96/BG1/TBS 261 的包络里**：

- 现场 gate 的 `full=` 是 **13728/15840/14784/12672**（BG1，Z=208/240/224/192）和 BG2（Z=18/288）；
  Z=96 的 `full=6336` 一次都没出现；
- 因此模型没有跑；iperf 的 9.69/9.8 Mbps 全是经典链。

**两条轨，先 A 后 B**：

**A. 测试侧：让 TB 主动命中当前包络（M4-Z96）**
- 用 `pinned_mcs18` 一带（64QAM、约 5 PRB、TBS≈261、rate≈0.8）让 `full_length=6336`；
- 同一个 iperf，正常停止，看 `depth4 gate: ... full=6336`、`depth4 helper: ... crc=1/0`、模型冷启动/稳态时延；
- 这是"实链上 depth4 真的解码"的唯一证据；在此之前扩 TB 没有意义。

**B. 模型侧：按真实 TB 分布扩包络（P0-2/P1）**
- 先从 B/C 腿的 gate 行统计 **Z/BG 直方图**（现场是 BG1 Z=192/208/224/240，BG2 Z=18/288 为主）；
- 只扩 **Top 3–4 个 Z/BG**，每个 Z 一个图（QC 移位 mod Z，权重可共享但图必须按 Z 编译）；
- 每个 Z 要：训练/校准数据、Core ML 图、编译、asset、回退；不要一次铺 51 个 Z；
- attach 的 BG2 小 TB（3-PRB Msg3）单独一档，C 腿的 attach 才能用模型；
- 每次扩完都用 M4-Z96 同口径验证（gate/CRC/回退/时延/吞吐）。

**test matrix（建议）**：

| 档 | TB/Z | 用途 |
|---|---|---|
| M4-Z96 | BG1 Z=96、TBS 261、E≤N_cb、rv=0 | 实链 depth4 解码、时延、B/C 对比 |
| M4-attach | BG2 Z=18/288（3-PRB Msg3/SRB） | C 腿 attach 是否可用模型 |
| M4-live | BG1 Z=192/208/224/240（25 PRB/256QAM） | 真实 iperf；模型扩包络后的目标 |
| M4-multiCB | 多 CB/大 TBS | 后续；当前 P0 只单 CB |
| M4-rv | rv=0；rv≠0（HARQ） | 当前模型只 new_data/rv=0，rv≠0 走经典 |

结论：**应该扩大 TB 覆盖面，但分两步**——先把测试打到 Z=96 证明实链解码，再按实际 Z/BG 分布扩模型（Top 3–4），
不要先在测试里堆任意 TB。

### 5.1k MCS18 跑完：Z=96 的 gate 命中了，但这腿没有用户面数据（2026-12-11 13:54）

`m4_z96_20261211_135436`，config **`pinned_mcs18.yml`**，B 腿：

- **`depth4 gate` 出现了 2 行 `full=6336 rm=2592 msg=2112 crc=69665`**
  ⇒ TB 形状终于进了 **Z=96/BG1/BG2?（bg=1）** 的包络，gate 判定候选；
- 但 **没有 `depth4 helper` 行**，且 `.gnb` 只有 6 KB、`PDUSession*`/`PDCP`/`GTPU`/`SE_PHR` 全 0、RLF 0
  ⇒ **这腿没有 attach/PDU/用户面**；2 次 gate 可能只是 RRC 信令的 CB，模型路径没有走到 helper；
- PHY 本身正常：`ul_pipeline` 20 308，median **615 µs**、p99 768；`ul_ldpc_decode` median 52 µs、p99 103、
  max 134 892 µs；`stale` 1（max 55.9 ms）。

结论：**Z=96 包络已经能命中**，这是 M4-Z96 需要的第一步；但这次没有数据（手机/attach/iperf 没跑起来），
所以还没看到 `depth4 helper`/模型 CRC。下一次需要：手机 attach、PDU 会话、iperf，再观察 gate→helper→CRC。

### 5.1l 代码逻辑检查：gate 的 2 行是"候选"不是"通过"；已加决策/提前返回诊断

用户确认这腿 iperf/ping 是通的；`.gnb` 6 KB、`PDUSession*/PDCP/GTPU` 0 是 **`LOG_LEVEL=warning`** 压掉了 info，
不是没有数据。代码逻辑检查结果：

1. **`depth4_eligible` 的 gate 行原本打印在检查之前**：`full=6336 rm=2592 msg=2112 crc=69665` 只是输入，
   后面任何一项（最可能是 **startup grace 30s**）返回 false，helper 就不会出现；MCS18 的 2 行就是这种"候选"。
2. **`depth4_decode_bits` 的提前返回没有日志**（`depth4_ready`/`crc`/`rm_buffer.size()`），
   所以"gate 后没调用"和"调用了但提前返回"分不清。
3. gate 的各项检查本身正确：bg=1、rv=0、full=6336、rm=2592≤6336、Nref=25344≥6336、msg=2112=full/3、CRC16；
   **startup grace 从第一次调用开始计 30 s**，attach 的 Z=96 CB 很可能就落在里面。

已修：
- gate 行改为打印 **决策**：`eligible=0/1 reason=...`（model_not_ready/not_new_data/bg/rv/full_length/rm_length/
  nref/msg_length/crc/startup_grace），仍只对 Z=96 打印；
- `depth4_decode_bits` 增加 `enter` 和 `early_return` 日志（z/rm/crc/ready/expected）。

**下一次 M4-Z96**（要重建 gnb、让数据在 grace 之后，或测试时直接 `GRACE=0`）：

```bash
cmake --build build --target gnb -j8
LOG_LEVEL=info OCUDU_DEPTH4_DEBUG=1 OCUDU_DEPTH4_STARTUP_GRACE_S=0 \
LEG_CONFIG=configs/pinned_mcs18.yml \
OCUDU_DEPTH4_MODEL=/tmp/depth4_engine/g8d8/depth4_g8_d8.mlmodelc \
  bash doc_chinese/depth4_lpdc_ai/tools/fly_m3_depth4.sh m4_z96b 180
```

看 `depth4 gate ... eligible=1`、`depth4 helper: enter ...`、`depth4 helper: nof_bits ... crc=1/0`；
`LOG_LEVEL=info` 让摘要能数 PDU/GTP-U（长 iperf 日志大，可用 `LOG_LEVEL=warning` 只丢 PDCP/MAC 的 info 版本）。

### 5.1m M4-Z96 重跑：数据通了，但实际 PUSCH 是 6 PRB/TBS 512 → Z=24，不是 Z=96

`m4_z96b_20261211_153720`（`pinned_mcs18`，grace=0，commit `a12012c15e`）：

- **数据通**：`PDUSessionResourceSetupResponse` 1；PDCP DRB1 UL 12 240 / DL 11 797；GTP-U UL 12 240 /
  DL 11 797；`SE_PHR` 5 579；`.gnb` 31.9 MB（`LOG_LEVEL=info`）；
- **gate/helper 0 行**；`.gnb` 里只有 `depth4: decode-only model bound`；
- 实际 PUSCH 行：**`prb=[1,7)`（6 PRB）、64QAM、tcr=0.8027、tbs=512、rv=0** ⇒ CB 长度≈528/536，
  **Z≈24，full_length≈1584**，不是 6336；所以 gate 的 Z=96 分支一次都没进；
- PHY 正常：`ul_pipeline` 5 938，median **558 µs**、p99 731；`ul_ldpc_decode` median 19、p99 76、
  max 134 897 µs；`stale` 1（max 55.8 ms）。

结论：M4-Z96 还没真正跑到——**`pinned_mcs18` 的 6 PRB + TBS 512 产生的是 Z≈24**，不是 Z=96。
要命中 `full=6336`，需要 **5 PRB 左右且 TBS≈261 B**（5000 尺子里那 5 个 64QAM/3–6 PRB/rate≈0.6–0.82 的单元）。

下一步：把 `alloc_nof_rb`/PRB 收到 5（或直接按 5000 尺子的 261 B 单元回放/找对应 MCS/PRB），
让 PUSCH 的 `tbs` 落在 261 B、CB 长度 2112（Z=96），再看 `depth4 gate ... eligible=1` → helper → CRC。

### 5.1n PRB=17（MCS18）检查：方向反了，17 PRB 不会到 Z=96

`m4_z96b` 的 `.gnb` 里 PUSCH 分布（5 938 hop）：

| 配置 | 次数 | tbs |
|---|---|---|
| **prb=[1,7)（6 PRB）、64QAM、tcr=0.8027** | **5 435** | **512** |
| prb=[0,51)（51 PRB）、64QAM、0.8027 | 149 | 4 482 |
| 其它 51/45/26/38/44 PRB | 少量 | 2 178–4 352 |

- 当前主导是 **6 PRB/TBS 512**，不是 17；如果现场确实把 PRB 设到 17，MCS18/64QAM/0.8 下
  TBS ≈ 1 450 bit，CB≈1 472，**Z≈66**，仍然不是 Z=96（CB=2 112）；
- **方向反了**：要 Z=96（K=2 112）需要 TBS≈2 088–2 096 bit；17 PRB/64QAM/0.8 只有 ~1 450，
  17 PRB/256QAM/0.93 也只有 ~1 930；**17 PRB 太小**；
- 正确方向是 **小 PRB + 低码率**：6 PRB/64QAM/tcr≈0.6（MCS 16/17 一带）≈ **TBS 261**，
  或 5 PRB/64QAM/tcr≈0.72；5000 尺子的 261 B 单元就是 3–6 PRB、64QAM、rate 0.6–0.82；
- 先看 `.gnb` 的 `PUSCH: ... prb= ... tcr= ... tbs= ...`，目标 **tbs≈261 B、CB=2 112（Z=96）**。

结论：**PRB=17 + MCS18 到不了 Z=96**；把 PRB 收小、把码率降到 ~0.6（MCS 16/17）才有 TBS 261。

### 5.1o **M4-Z96 PASS：depth4 在实链上第一次解码成功（CRC OK）**

现场日志：

```
depth4 gate: model=1 new_data=1 bg=1 rv=0 full=6336 rm=2592 Nref=25344 msg=2112 crc=69665 eligible=1 reason=ok
depth4 helper: enter z=96 rm=6336 crc=0x988c67d50 ready=1
depth4 helper: z=96 rm=6336 predicted=1
depth4 helper: nof_bits=2112 filler=8 significant=2104 ones=870 crc=1
```

逐行读：

| 行 | 含义 |
|---|---|
| `eligible=1 reason=ok` | gate 的全部检查通过（bg1/rv0/full6336/rm2592≤6336/Nref25344/msg2112/CRC16/grace 已过） |
| `enter ... ready=1` | `depth4_decode_bits` 真正被调用，模型已加载；`rm=6336` 是完整的码字顺序 soft buffer |
| `predicted=1` | Core ML 模型调用成功（D=8，Z=96） |
| `nof_bits=2112 filler=8 significant=2104 ones=870 crc=1` | 模型输出 2112 bit，filler 8，CRC 覆盖 2104 bit；**CRC 通过** |

⇒ 这是 **depth4 在实链 PUSCH 上第一次完整解码成功**：gate → 模型 → bits → CB CRC 全通；
`last_depth4=true`，`pusch_decoder_impl` 会把 `stats.ldpc_decoder_type` 标成 `"depth4"`，经典 LDPC 不再执行。

**这是 M4-Z96 的关键里程碑**。下一步：
1. 跑一整腿（TBS 261 的流量 + iperf/ping），确认 `ldpc_decoder_type="depth4"` 的块数、覆盖率、
   模型时延（D=8 冷/稳态）、`ul_pipeline`、以及 TB 级 CRC；
2. 和 B 腿的经典链同口径对比（同一 TBS 261 流量）；
3. 再上 C 腿（depth3 前端 + depth4 decode）；
4. 之后才是扩 Z（BG1 Z=192/208/224/240，BG2 Z=18/288）的模型工作。

### 5.1p PRB 到底能不能设：单次分配不能，小区 UL 带宽可以

- **单次 PUSCH 的 `alloc_nof_rb`/`prb=[a,b)` 是 UL 调度器的输出**，不能直接设；它由 UE 的 BSR/CQI、
  MCS pin、p0、以及小区带宽决定；采集 sidecar 里的 `alloc_nof_rb` 是调度结果，不是输入。
- **能设的是小区 UL 带宽/BWP**：`cell_cfg.channel_bandwidth_MHz: 20`（51 PRB）；调度器在这个带宽内
  决定每次给多少 PRB。
- **`pinned_mcs27.yml` 本身就是 AMC 自由**（文件头写“MCS 由 AMC 自由选择”），MCS 和 PRB 都由调度器决定；
  所以你看到 17 PRB/MCS27 是调度结果，不是配置。
- 想让它给 23–24 PRB（Z=96），不能直接设；只能间接：让 BSR 更大（连续 iperf）、或换更小的小区带宽/
  更低的 MCS 让同样的 TBS 落在 24 PRB 内；或者换 **6 PRB + MCS16/17** 让 TBS≈261（Z=96）。
- 最终仍以 `.gnb` 的 `PUSCH: ... prb= ... tcr= ... tbs= ...` 为准，目标 `full=6336`。

### 5.1q 自由 AMC 的 Z=96：真实解码、模型失败、rv≠0、全零块

- **真实解码**：`ones=888–968`、`crc=1`，多个 AMC grant（QPSK/16QAM/64QAM/256QAM、2–51 PRB）；
- **模型失败**：`ones=892 crc=0` ⇒ 经典 LDPC 回退（安全网）；
- **rv≠0**：`eligible=0 reason=not_new_data` ⇒ 经典，符合 P0；
- **`ones=0 crc=1`**：全零 CB 的 CRC 恒为 0，不能证明解码正确；可能是空/填充 TB，也可能是模型退化。
  判据是 **TB 级 CRC**。

已加**全零输出保护**：模型输出全零且输入 `rm_buffer` 有负 LLR（发送过 1）时拒绝、回退经典；
全零填充 CB（输入非负）仍接受。这样不会把退化的全零结果当成成功。

下一步：整腿统计 `ldpc_decoder_type="depth4"` 的真实块/`crc=0`/全零/回退；查全零块的 TB CRC；
B 腿经典同口径对比；C 腿；扩 Z。

### 5.1r M4-Z96 自由 AMC 整腿：PASS（124/126 CRC OK，2 回退）

`m4_z96b_20261211_160900`（380 s）：

| 指标 | 值 |
|---|---|
| gate / 模型调用 | 129 / 126（3 个 rv≠0 走经典） |
| 模型 CRC OK | **124** |
| 模型 CRC 回退 | **2** |
| 成功率 | **124/126 ≈ 98.4%** |
| `depth4: attempts` | 100 次时 successes=99 |

- 124 OK 含真实解码（`ones≈858–968`）和全零块；全零块需 TB CRC 区分，下一版全零保护会拒“非零输入+全零输出”；
- 2 个回退是 `crc=0`，经典接住；
- `ul_pipeline` median 586 µs/p99 764；stale 126；RLF 5（最后 "MAC max consecutive HARQ NACKs/DTX"）、
  UE release 7；`SE_PHR` 最后 -5..-4 dB（手机边缘）；radio 0 gaps。

**M4-Z96 PASS**。下一步：全零块/TB CRC、B 腿经典同口径、C 腿、扩 Z；RLF 5 单独看。

另：摘要脚本的 `GTPU UL TX`/`DL RX` 固定串匹配不到 `.gnb` 的 `[GTPU] ... TX PDU`，已改 pattern；
PDCP 18 657/18 567 说明数据是通的。

> 注：该腿跑在 `all` 上，126 次预测 **0 退化**，所以 124/126 是真数字；但 `all` 的单元选择不可见，
> 2026-12-11 晚些时候的同配置腿 42/46 全零（§5.1x/D68）。此后正确性腿统一 `cpu`，这条只作为历史参考。

### 5.1s 380 s 自动停止失效：sudo 时间戳过期；已加刷新

- 现场：传了 380 s，gNB 没自动退出，Ctrl+C 结束；Ctrl+C 是 SIGINT，**正常关机摘要有效**（D61 的 124/126 仍成立）；
- 原因：停止是后台 `(sleep 380; sudo pkill -INT)`；默认 sudo 时间戳 5 min，380 s > 5 min，后台 sudo 无法弹
  密码提示 ⇒ 静默失败；启动时的 `sudo -v` 只覆盖那一刻；
- 已修：脚本加每 240 s 的 `sudo -v` 刷新（`SUDO_REFRESH_PID`），结束摘要前 kill；`SECS` 到点应能正常 SIGINT 关机。

### 5.1t 默认取消自动停止：人工 Ctrl+C，等足够多的 depth4 解码

- `fly_m3_depth4.sh` 第二参数默认 **0 = 不自动停止**；`SECS > 0` 才定时 `sudo pkill -INT`；
- 手动 Ctrl+C 走 `trap` 的 `sudo pkill -INT`，正常 SIGINT 关机，打印 `[ul_pipeline]` 摘要；
- 240 s `sudo -v` 刷新保留，长跑时 Ctrl+C 的 `sudo pkill` 不会因 sudo 时间戳过期而失败；
- 用法：`bash fly_m3_depth4.sh m4_z96_long`（无秒数），看到足够的 `depth4 helper ... crc=1` 后 Ctrl-C。

### 5.1v depth4 dump + NumPy 分析

- 触发条件：模型全零输出 + 输入有负 LLR（退化），或模型 CRC 失败；
- 内容：header + int8 `rm_buffer`(6336) + fp16 `soft`(68×96) + fp16 `out_bits` + uint8 `cb_data`(2112)；
- 开关：`OCUDU_DEPTH4_DUMP_DIR`；M3 脚本自动设成 `$LOG.dump`；
- 分析：`python3 lib/phy/upper/ai_signal_processors/depth4/ai_train/analyze_depth4_dump.py <dump>`，
  用 NumPy G=8/D=8 复算，对比模型 bits/CRC；判读见 D66。
- 整批回放：`make_depth4_dump_vectors.py <dump dir> --out /tmp/depth4_engine/dumps.bin`，再用
  `depth4_engine_check <model> /tmp/depth4_engine/dumps.bin` 在 `cpu`/`all` 下对比（D68 就是这么定位的）。

### 5.1w dump 默认路径

- 不设 `OCUDU_DEPTH4_DUMP_DIR` 时默认 **`/tmp/depth4_dump`**（代码自己 mkdir）；
- M3 脚本仍设成 `$LOG.dump`，便于和该腿日志放一起；
- env 存在时以 env 为准。

### 5.1x 长腿的真相：42/46 是"退化→经典回退"，不是 4/4（2026-12-11）

`m3_depth4_b_m4_z96_long_20261211_165132`（9 min，人工 Ctrl+C）：

| 指标 | 值 |
|---|---|
| gate 候选 / 模型预测 | 46 / **46** |
| 全零退化 → 经典回退 | **42** |
| 进 CRC / CRC OK / CRC 失败 | 4 / **4** / 0 |
| dump | 42 |
| 数据面 | GTP-U UL 55 736 / DL 55 581；PDCP UL 55 736 / DL 55 581 |
| 收尾 | `ue=1 rnti=0x4602`，`SE_PHR [13..14) dB`，RLF 2（前一个 UE），radio 0 gaps |
| `ul_pipeline` | median 584 µs / p99 815，stale 47 |

旧摘要报 "4 calls / 4 CRC ok / 0 fallback"，因为 `model calls` 只数 `nof_bits` 行，而退化在它之前 return；
已改成八项计数（`gate lines` / `model predictions` / `predict failed` / `degenerate` / `model calls (CRC checked)` /
`model CRC ok` / `model CRC fallback` / `dumps written`）。看到 **degenerate 不为 0** 就说明这条腿的模型覆盖不算数。

根因（细节见 D68）：**Core ML 的 fp16 ANE/GPU 路径**把 42 个真实块算成 `soft_out`/`bits` 全 0。
同一批 `soft`：NumPy 42/42 CRC 0；TF 导出图逐 bit 一致；Core ML `cpu` 42/42 一致，`all` 42/42 全零。
`all` 有时落在正确路径（`m4_z96b_20261211_160900` 的 126 次预测 0 退化），但 Core ML 不回报它选了哪个单元，
所以"`all` 跑绿"不能证明 fp16 路径可用。

下一步：**用默认 `cpu` 重跑同一条腿**，预期 46/46 预测进 CRC；覆盖 PASS 后再谈 ANE 修法（fp32 导出/常量收敛/拆图）
和性能（Z=96 单块 `cpu` p50 4.98 ms、`all` p50 6.82 ms）。

### 5.1y `cpu` 首次实链：0 退化、9/12；warning 级日志把 attach 计数压成 0（2026-12-11 18:46）

| 指标 | 值 |
|---|---|
| gate / 预测 | 13 / 12（1 个 rv=2） |
| 退化 | **0**（16:51 腿 42/46） |
| CRC 进/OK/失败 | 12 / 9 / 3 |
| dump | 3 个 `crcfail`（NumPy 复算也 CRC 不过 → 模型 BLER，不是路径问题） |
| `ul_pipeline` | median 586 / p99 767 / max 7025 µs；≥4 ms 的样本 12 个 = 12 次模型调用 |
| RF real-time failures | 428（历史腿 370/864，抖动指标） |

- attach：`0x4601` 第一次 ConRes 超时（msg4 没在 64 ms 内排上）→ RRC Setup 超时；`0x4602` 之后出现
  （18:54 起的 UL HARQ 日志），第二次 attach 成功；PDU/GTP-U/PDCP 是 info 行，被压掉看不到。
- 数据面（用户确认）：手机拿到 IP，核心网 → 手机 `ping -i 0.005 -s 1280`（payload `5a3cdab45`）正常回包。
- **这条腿实际生效的是 warning 级**（整个 .gnb 除启动 banner 外没有一条 `[I]`），所以 attach/数据行全 0 是
  "没记录"，不是"没发生"（同 D49）；命令里没写 `LOG_LEVEL`，多半是 shell 里还 export 着上一腿的值。
- 已改：CU/NGAP/RRC/F1AP/GTP-U/PDCP/SDAP 固定 `MARKER_LEVEL=info`，`LOG_LEVEL` 只管 PHY；头里记录两级；
  摘要加 NOTE；新增 `RF real-time failures` 与 `reception FAILED` 分开计数。
- 12 个 Z=96 块 / 20 min（16:51 腿 46 / 9 min）说明流量很轻，大概率没跑 iperf。

### 5.1z iperf 0 命中：20 MHz 的 51 PRB 在包络外；用 5 MHz/MCS5 把几何拉回 Z=96（2026-12-11 22:10）

- 20 MHz + iperf：UL grant 51 PRB，64/256QAM ⇒ 每 CB `rm` 36k–49k（模型上限 6336）、TB 2–4 CB、Z≈240–384；
  gate 在 `full_length` 拒绝，**且旧日志只在 Z=96 时打印**，所以看不到任何几何信息。
- 新二进制每 500 个包络外 CB 打一条 `depth4 gate: other bg=1 z=.. full=.. rm=.. msg=.. reason=..`；
  下一条腿先看这条线的 Z 分布。
- 5 MHz 不可用：**30 kHz SCS 的最小带宽是 10 MHz**（dryrun 直接拒）；10 MHz（24 PRB）下 QPSK 的 TBS 档位
  跨过 Z=96 窗口（Z≈88 或 128），所以改带宽这条路不通。
- 真正的杠杆是业务速率：`rm` 随 grant 的 PRB 数走，只要 UL 缓冲小、grant 窄，Z 就回到 96。
  **限速 UDP 上行** `iperf3 -c <CN> -u -b 250k -t 60`：2000 bit 的 TB 每 5 ms 一个，约 125 TB/s × 5 ms = 62% 的核；
  400k 就是 100%，压满，不要从那里起步。
- 持续业务要配 `OCUDU_DEPTH4_SAMPLE=N`（默认 1）：Z=96 一次调用约 5 ms，1 ms 时隙装不下每 TB；
  `SAMPLE=20` 表示每 20 个合格块用一次模型，其余经典，用来量覆盖率而不是吞吐。
- bind 行现在带 `(compute units: ..., sample: ...)`，配合日志头 `# log levels: all=... markers=...`，一条腿自证。

### 5.1aa depth4 默认关；`reason=full_length` 说明模型被绑定了（2026-12-13）

- 只有 `OCUDU_DEPTH4_MODEL` 非空才会加载模型；否则 gate 第一条就是 `reason=model_not_ready`，全走经典。
- gate 行本身要 `OCUDU_DEPTH4_DEBUG`（env 存在即开，`=0` 也算）。
- 因此 `reason=full_length`（而不是 `model_not_ready`）**证明那条腿绑定了模型** → 环境里有残留的
  `OCUDU_DEPTH4_MODEL`。模型会占内存，并每 2 s 做一次 keepalive 推理（cpu 约 5 ms/次）。
- 新日志：模型没开时有 `depth4: model path OFF (OCUDU_DEPTH4_MODEL unset); every CB stays classical`。
- 纯经典采集前：`env | grep OCUDU_DEPTH4` 应为空；跑起来也可 `ps eww <pid> | tr ' ' '\n' | grep OCUDU_DEPTH4`。

### 5.2 增益调整（2026-12-11）

| 项 | 首跑（60/50） | 后来试的（60/60） | **M3 默认（采集稳定值）** |
|---|---|---|---|
| config | `configs/pinned_mcs04.yml` | `configs/pinned_mcs04_rx60.yml` | **`configs/pinned_mcs04_tx80_rx75.yml`** |
| `tx_gain` | 60 | 60 | **80** |
| `rx_gain` | 50 | 60 | **75** |
| `p0_nominal_with_grant` | -76 | -76 | **-76** |
| MCS | 4 | 4 | **4** |

- 采集腿（`pinned_mcs02`/`gnb_rf_b200_tdd_n78_20mhz_llr_collect_p0default`）用 **tx 80 / rx 75**，
  是长期稳定的组合；`pinned_mcs04` 带的是交付配置的 60/50。首跑证明 60/50 下手机在最大功率
  （`SE_PHR -27 dB`）仍听不到 PUCCH/CSI，所以 M3 默认直接回到采集的 80/75。
- `p0` 不动（调低只会让手机更省功率、gNB 收得更弱）；`tx` 先跟采集一致，不和 `rx` 同时调，
  否则无法归因。
- 观察 `epre/rsrp`：若 epre 变正/B200 过载，`rx_gain` 回 70；若手机仍 -23 dB 以下，再移近。

```bash
# M3 默认（pinned_mcs04_tx80_rx75.yml：MCS4 + tx80/rx75）
OCUDU_DEPTH4_MODEL=/tmp/depth4_engine/g8d8/depth4_g8_d8.mlmodelc \
  bash doc_chinese/depth4_lpdc_ai/tools/fly_m3_depth4.sh m3_b_leg2 180

# 想换 config（采集脚本同名变量；与 CFG 同时设置时 LEG_CONFIG 优先）
LEG_CONFIG=configs/pinned_mcs04_rx60.yml \
OCUDU_DEPTH4_MODEL=/tmp/depth4_engine/g8d8/depth4_g8_d8.mlmodelc \
  bash doc_chinese/depth4_lpdc_ai/tools/fly_m3_depth4.sh m3_b_rx60 180
```

---

## 6. C 腿（depth3 前端 + depth4 decode）

```bash
LEG=c DEPTH3_BUNDLE=$HOME/ai_depth3/gate_ai_models/bundles/<bundle>/<bundle>.mlmodelc \
OCUDU_DEPTH4_MODEL=/tmp/depth4_engine/g8d8/depth4_g8_d8.mlmodelc \
  bash doc_chinese/depth4_lpdc_ai/tools/fly_m3_depth4.sh m3_c_leg 180
```

- C 腿是 `--phy_pipeline npu --pusch_receiver_model <depth3 bundle>`；depth3 前端在 ANE，depth4 decode 仍在 CPU 侧；
- **先跑 B 腿**：attach 的窄带小 TB 是 depth3 最弱的地方（3-PRB Msg3 曾被拒收），B 腿先证明"经典前端 + depth4"能接入；
- C 腿的 attach 若失败，回退 B 腿/`OCUDU_DEPTH3_FALLBACK`，不要用 C 腿的 attach 结果否定 depth4 decode。

---

## 6.5 `Error: exceeded maximum number of timed out receive calls.` 是什么

- 来自 UHD RX 流：单次 `recv` 超时 0.2 s，连续 10 次（2 s 无样本）放弃一个 block 并打印一行；一长串 = RX 流停了很久。
- 先查设备/USB/占用（`uhd_find_devices`、别的进程是否占着 B200），再看 `[ul_rx]` 的 `rx_no_data`、`recv_max_us`、`loop_max_us`。
- 代码侧已修（D72）：放弃的块现在标 `no_data`，会被 lower PHY **丢掉**而不是当有效样本送进上行；不再污染
  `last_rx_timestamp` 和 TX slack 时钟映射；行里带 stream id 与累计次数。
- 这行出现期间的采集块不要当有效语料（缓冲里不是空口样本）。

## 7. 坑

| 坑 | 症状 | 避免 |
|---|---|---|
| 旧 gNB 没有 depth4 seam | 日志没有 `depth4` 行 | 脚本默认重建；`SKIP_BUILD=1` 前先确认 |
| 模型路径没进 sudo | `model=0` / 没有 `model bound` | 脚本用 `sudo env OCUDU_DEPTH4_MODEL=...`；不要只 export |
| 宽限把 attach 交给模型 | attach 失败/不稳 | 保持 `OCUDU_DEPTH4_STARTUP_GRACE_S=30`；M3 的 attach 用经典 |
| 残留 gNB | 起不来/电台被占 | 脚本的 stray 检查；`pkill -INT -f "build/apps/gnb/gnb"` |
| 两次 Ctrl-C | 没有 `[ul_pipeline]` 摘要 | 只按一次，等 `Stopping...` |
| 并发回放/并发 gNB | 假 SINR、结果翻转 | 一次一个 leg |
| 用 M3 判断模型覆盖 | 覆盖 0 被当成失败 | M3 只看 attach/数据；覆盖用 M4 的更高 MCS |
| 手机太晚开 | attach 落到模型窗口 | gNB 起来后立刻上电；或把宽限设更大（记录） |

---

## 8. 下一步 M4（iperf 对比）

- 同一脚本，B 腿 vs C 腿；`CFG=configs/pinned_mcs18.yml`（或 `pinned_mcs16` 等 64QAM 档）让 TBS 落进
  Z=96/BG1/TBS 261 的包络，记录 depth4 覆盖率/回退率/整跳时延/iperf 吞吐；
- M4 的判据：交付比特/吞吐 vs 经典；模型覆盖/回退；D=8 的 ~8 ms 代价；P0 的经典回退仍是安全网。
