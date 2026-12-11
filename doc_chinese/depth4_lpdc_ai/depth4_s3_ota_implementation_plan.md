# S3-OTA：把 depth4 decode-only 模型接进 PUSCH 实链的实施方案（v1.0）

> 日期：2026-12-11；状态：**实施规划（待 M1 代码）**。
> 背景：S3 的 engine check 已通过（`depth4_engine_check`，20 向量 0 错，D32），decode-only 模型
> G=8/D=2 实测 p50 **1.33 ms**（D32/D33）。虽然时间成本贵，但项目决定**至少在空中实链中实现**，
> 提供一个可对照的"AI 解码"参考臂；不是最终 D4-B，不改变 P0 的经典回退。

---

## 0. 目标与边界

### 0.1 目标

把**已经验证正确的 decode-only MIL 模型**接进 PUSCH 解码路径，在空中实链（attach + ping + iperf）
上产生一组可对照的数据：

| 对照项 | 经典臂 | 模型臂（本方案） |
|---|---|---|
| LDPC 解码 | CPU/Metal 经典解码 | Core ML `depth4` decode-only |
| 模型输入 | — | 码字序 `soft [1,68,96]`（fp16） |
| 模型输出 | — | `bits [1,68,96]`（fp16） |
| TB CRC | 经典解码器算 | host 用模型 bits 算；失败回退经典 |
| 记录 | `ldpc_decoder_type="classic"` | `ldpc_decoder_type="depth4"`、覆盖率、回退率、p50/p99 |

### 0.2 不是最终 D4-B

- 本方案是 **decode-only**：模型只做 LDPC 解码段，不含 depth3 trunk、不含平面/`idx/sign/add` 装配；
- 模型仍是**独立的一次 Core ML 调用**，不是 D4-B 的"一个模型/一次调用"；
- 它的价值是**尽快拿到空中实链的对照数据**，证明"AI 解码段能在真实链路里跑"，而不是证明最终时延/集成。

### 0.3 支持包络（先做一格）

| 条件 | 取值 | 不满足 |
|---|---|---|
| BG | **BG1** | 经典 |
| Z | **96**（精确；模型 `[1,68,96]`） | 经典 |
| CB 数 | **1** | 经典 |
| `new_data` | true | 经典 |
| `rv` | 0 | 经典 |
| UCI | 无 HARQ-ACK、无 CSI Part1/2 | 经典 |
| `E ≤ N_cb` | true（无重复） | 经典 |
| TBS/CRC | 单 CB 的 CB CRC（crc16/crc24A，按 TBS） | 经典 |
| 启动宽限 | 前 30 s 全经典 | 经典 |

★ 先用**一个 MCS/分配**打通；不要一开始覆盖多 MCS/多 Z。

---

## 1. 接缝：放在 `pusch_decoder_impl::codeblock_decode`

### 1.1 为什么不是 `process_data` 最前面；最终接缝在 `pusch_codeblock_decoder::decode`

P0 文档 §2 的最终目标是"在 `decoder->new_data` 之前分支"以跳过 CPU 解码器的准备；
但 decode-only 模型需要 **rate-matched `rm_buffer`**（码字序软值），它是在
`pusch_codeblock_decoder::decode` 开头由 `rate_match(...)` 产生的
（`pusch_codeblock_decoder.cpp`）。把接缝放在这里比放在 `pusch_decoder_impl::codeblock_decode`
更干净：`cb_data`、`rm_buffer`、`metadata`、`crc` 都已经在手边，回退就是继续执行同一个
`ldpc_decoder::decode`，不会重复 `rate_match`。

所以 **参考臂的第一版接在 `rate_match` 之后、经典 `ldpc_decoder::decode` 之前**：

```
pusch_codeblock_decoder::decode(cb_data, rm_buffer, cb_llrs, new_data, crc_poly, ...)
  ├─ rate_match(rm_buffer, cb_llrs, new_data, metadata)     // 合并/解速率匹配
  ├─ ★ if (depth4_eligible(metadata, cb_data.size(), new_data, crc_poly)) {
  │       depth4_decode(cb_data, rm_buffer, metadata, crc)
  │         ├─ assemble soft[1,68,96]（host；前 2Z=0，2Z..68Z=rm_buffer）
  │         ├─ engine.predict_depth4 → out_bits[1,68,96]
  │         ├─ out_bits[0..msg_length] → cb_data
  │         ├─ host CRC（§3；crc->calculate(cb_data.first(nof_significant))==0）
  │         └─ 成功：last_depth4=true, return 0（经典 decode 不再执行）
  │       // 失败：落回经典 ldpc_decoder::decode（同一个 rm_buffer，不重复 rate_match）
  │   }
  ├─ crc = select_crc(crc_poly); ldpc_decoder::decode(...)  // 经典（回退）
  └─ ...
```

`pusch_decoder_impl` 只做两件事：
- `new_data` 里重置 `depth4_used`；
- 每次 `decode` 后，若 `nof_iters.has_value() && decoder_ptr->last_decode_used_depth4()`，
  置 `depth4_used=true`，并在 `join_and_notify` 里把 `stats.ldpc_decoder_type` 设为 **"depth4"**。

★ 这个接缝**不跳过** `new_data`/demux/demod，因此会多一次 CPU 解码器准备；对"参考臂"可接受，
且改动最小、回退最容易。等参考数据拿到后，再评估 P0 §2 的"真正跳过"版本。

### 1.1b 前端 switch：复用现有 gNB 配置（不新增开关）

T-F 网格 → LLR 这一段，代码里**已经有** depth3 与 CPU/classic 的切换，不需要新造环境变量：

| 开关 | 取值 | 含义 |
|---|---|---|
| `--phy_pipeline` | `cpu` / `cpu_gpu` / `gpu` / `npu` | PHY 模块（FFT/CE/EQ/demod）的 CPU/GPU 分配；`npu` = **整个 PHY 在 CPU + 网络在 ANE** |
| `--pusch_receiver_backend` | `auto` / `classic` / `ai` | T-F→LLR 用经典（CPU/按模块）还是 depth3 网络 |
| `--pusch_receiver_model` | `.mlmodelc` | depth3 模型；`ai` 未给时用 build 默认 |
| `OCUDU_DEPTH4_MODEL` | `.mlmodelc` | **decode-only** 模型；未设 = 解码走经典 |
| `OCUDU_DEPTH4_COMPUTE_UNITS` | `all` / `cpu_gpu` / `cpu_ne` / `cpu` | decode-only 模型的 Core ML 请求档位（与 `--phy_pipeline` 独立） |

★ 关键约束（代码已实现，见 `du_low_phy_pipeline.h`）：

- `--phy_pipeline npu` **隐含 `pusch_receiver_backend=ai`**（PHY 在 CPU、depth3 在 ANE）；此时再显式 `--pusch_receiver_backend classic` 是**冲突**，不是覆盖；
- `--phy_pipeline cpu` **禁止** depth3 AI 接收机（AI 是 offload）；但 **decode-only 模型不在这个矩阵里**——它是解码段的一次 Core ML 调用，可以用 `OCUDU_DEPTH4_MODEL` 单独打开；
- 因此"CPU 前端 + decode-only 模型"= `--phy_pipeline cpu --pusch_receiver_backend classic` + `OCUDU_DEPTH4_MODEL=...`，不需要新开关。

### 1.1c OTA 四条腿（建议按这个顺序）

| 腿 | 前端（T-F→LLR） | decode | 用途 |
|---|---|---|---|
| **A 基线** | `--phy_pipeline cpu --pusch_receiver_backend classic` | 经典 | 全 CPU 经典基线；整跳时延下界 |
| **B 目标折衷** | 同 A（CPU 前端） | **decode-only** + 失败回退经典 | 用户要的"CPU 前端省总时间 + AI 解码"参考臂 |
| **C 最终目标对照** | `--phy_pipeline npu`（depth3 在 ANE，PHY 在 CPU） | **decode-only** + 回退 | 最终目标的前端 + AI 解码；与 B 比总时间 |
| **D 可选** | `--phy_pipeline cpu_gpu`（按模块 GPU） | 经典 | 只用于确认"GPU 前端不一定更快" |

★ B 是本次 OTA 的主腿；C 是"最终目标"的对照；A 是基线；D 可选。
★ 每条腿都记录：前端实现、decode 后端、整跳 p50/p99、模型覆盖率/回退率、attach/iperf。

### 1.2 模型输入装配

`rm_buffer` 是 **码字序**、长度 `cb_length = 66Z`（BG1；从打孔后第 2 列算起）。
模型要 `[1,68,Z]` 全码字序：

```
soft_full[0 .. 2Z)      = 0          // 打孔擦除
soft_full[2Z .. 68Z)    = rm_buffer  // 66Z，码字序
```

- `rm_buffer` 是 `log_likelihood_ratio`（整数 LLR）；转 `__fp16`；
- 模型对整体正缩放不变（β=0，D31/T4），不需要精确的 scale；先 **1:1**，必要时再除 40；
- 前 2Z 是擦除；模型会通过校验恢复它们（这正是 LDPC 解码）。

### 1.3 模型输出 → TB bits

- 模型 `bits[0 .. 68Z)` 是硬判决（`soft < 0`）；
- 系统比特是前 `msg_length = 22Z` 个码字位（BG1；含前 2Z 打孔位，模型通过校验恢复）；
- `message[0 .. msg_length)` = `bits[0 .. msg_length)`；
- `nof_data_bits = msg_length - nof_crc_bits - nof_filler_bits`（`get_cblk_bit_breakdown`）；
- CRC 位在 `message[nof_data_bits .. nof_data_bits+nof_crc_bits)`；filler 在最后；
- CRC 计算照 `pusch_decoder_impl` 的 `block_crc`（crc16/crc24A），与经典一致。

### 1.4 回退

- 模型 CRC 失败（或模型调用失败）⇒ **直接落回** `decoder_ptr->decode(...)`；
- `rm_buffer` 已由 `rate_match` 合并/去匹配，经典解码可直接用；
- 回退计入 `classic_fallback`，**不**把该块标成模型成功；
- 模型路径**不写**经典解码器解出的软缓冲（HARQ 软合并限制，P0 已记录）；`rate_match` 已把接收 LLR
  合并进 `rm_buffer`，重传的接收侧合并不受影响，但没有"模型解码后的软值"可合并。

---

## 2. 引擎与构建

### 2.1 引擎

- 复用 `coreml_nn_engine` 的 `init_depth4`/`predict_depth4`（D32 已加）；
- 模型路径：环境变量 `OCUDU_DEPTH4_MODEL` 指向 `.mlmodelc`；未设置 ⇒ 整个路径禁用（经典）；
- compute units：`OCUDU_DEPTH4_COMPUTE_UNITS`（`all`/`cpu_gpu`/`cpu`），与 D32 一致；
- 引擎单例（`static` + `std::once_flag`），避免每个 CB 重新加载模型。

### 2.2 构建

- `pusch_decoder_impl` 在 `channel_processors`，引擎在 `channel_estimator/metal`；
  需要给 `pusch_decoder` 目标加 `ocudu_channel_estimator_metal` 链接（**仅 Apple**）；
- 用 `#ifdef __APPLE__` 包住 include/调用；非 Apple 平台走经典，零影响；
- 若链接方向造成循环依赖，把 depth4 调用抽到 `metal/` 下的一个小接口
  `depth4_divider`（header-only 接口 + Apple 实现），`pusch_decoder` 只依赖接口；
- 模型 `.mlmodelc` 不进 repo；用 env 指定，OTA 时放在 `/tmp` 或 `ai_assets`。

### 2.3 模型版本

| 模型 | 用途 | 备注 |
|---|---|---|
| MIL G=8、D=2、Z=96 | **首选参考臂** | 1.33 ms（D32）；已验证 20/20 |
| MIL G=8、D=1、Z=96 | 高吞吐/attach 备选 | 543 µs；BLER 可能不够，OTA 先试 D=2 |
| 经典 | 基线/回退 | 25–403 µs |

★ OTA 先固定 G=8/D=2；不要一边换 G/D 一边看 OTA 数据。

---

## 3. host CRC

单 CB 时 CB CRC = TB CRC（`pusch_decoder_impl.cpp:455-485`）。照抄：

1. `nof_crc_bits` = `cb_meta.cb_specific.nof_crc_bits`（0/16/24）；
2. `nof_data_bits` = `msg_length - nof_crc_bits - nof_filler_bits`；
3. 用 `block_crc->calculate(message.first(nof_data_bits))` 得到校验子；
4. 与 `message[nof_data_bits .. nof_data_bits+nof_crc_bits)` 的 CRC 位比较；
5. 一致 ⇒ `cb_crcs[cb_id]=true`；`join_and_notify` 的 `transport_block` 拷贝走原逻辑（单 CB）；
6. 不一致 ⇒ 回退经典；经典成功则用经典；经典也失败 ⇒ TB CRC KO，照原逻辑。

★ 这一段的位序/CRC 位位置必须用 **离线回放** 对照经典解码器验证，不能只靠读代码。

---

## 4. 记录与指标

| 指标 | 来源 |
|---|---|
| 模型覆盖率 | 模型尝试次数 / 受支持包数 |
| 模型成功率 | 模型 CRC OK / 模型尝试 |
| 经典回退率 | 回退次数 / 模型尝试 |
| 模型 p50/p99 | `predict_depth4` 的 `last_predict_us`（或包一层计时） |
| 整跳时延 | 现有 `ul_pipeline_probe`/`pusch_decoder_result`；按前端腿（A/B/C）分开 |
| 吞吐/attach | iperf、attach 日志 |
| 失败样本 | 保存 `soft`/bits/CRC 的失败块（可选，小文件） |

日志里必须能区分 `ldpc_decoder_type="depth4"` 与 `"classic"`；模型路径的 `cb_stats[cb_id]` 可记 0，
不要伪装成经典迭代数。

---

## 5. 测试阶梯

| 里程碑 | 做什么 | 通过判据 |
|---|---|---|
| **M1 离线单元** | 用已知 `rm_buffer`/`cb_meta`（从 dump 或合成）跑模型 + CRC；与经典 bits/CRC 对比 | 模型 bits/CRC 与经典一致（或 CRC 失败时回退正确） |
| **M2 回放** | `ul_chain_replay`/现有捕获，开 `OCUDU_DEPTH4_MODEL`；对比 TB CRC/块数 | 受支持块走模型；CRC 与经典一致；回退路径正确 |
| **M3 attach** | 空中实链 attach + ping；单 MCS/单分配 | attach 成功；日志有 depth4 覆盖/回退；无崩溃 |
| **M4 iperf** | 固定 MCS 的 iperf；经典臂 vs 模型臂 | 跑通、无归零；记录吞吐/时延/覆盖率/回退率 |
| **M5 报告** | 对照报告 | 数据齐全；明确"参考臂"不是最终 D4-B |

★ M1 不过，不上 OTA；M2 不过，不上 M3。

### 5.1 M1 结果（2026-12-11，已过）

工具：`depth4_crc_check <model.mlmodelc> <vectors.bin>`；向量由
`ai_train/make_depth4_crc_vectors.py` 生成（真实 BG1 Z=96 码字 + CB CRC16 + 噪声）。

| 模型 | 向量 | 结果 |
|---|---|---|
| **MIL G=8、D=4** | 16 个**无噪声**有效码字 | ✅ **PASS**：0 bit 不一致、0 CRC 失败 |
| MIL G=8、D=2 | 16 个无噪声有效码字 | ❌ 11/16 CRC 失败（D=2 本身不够，不是接缝错） |
| MIL G=8、D=4 | 16 个 σ=0.5 含噪码字 | 3/16 CRC 失败（模型 BLER；CRC 正确拒绝并回退） |
| MIL G=8、D=2 | 16 个 σ=0.5 含噪码字 | 3/16 CRC 失败 |

结论：
1. **接缝的 bit 布局与 CRC 已验证**（D=4 无噪声 16/16）；
2. **D=2 不适合作为 OTA 参考臂**：无噪声都 11/16 失败；OTA 应先用 **D=4**（4.03 ms）或 D=6；
3. 早先 `make_depth4_engine_vectors.py` 的 `(1 - 2 * cw)` 对 `uint8` 码字发生**溢出**（LLR 全正），
   所以 D32 的"20/20"只是"模型 vs NumPy 同输入一致"，**不是真实码字解码**；该 bug 已修，
   M1 才是真实码字验证。

### 5.2 M2 回放 pilot 结果（2026-12-11，已过）

见 `depth4_s3_ota_m2_replay_runbook.md`；工具 `ai_train/run_m2_replay.py`。

| 输入 | eligible | gate | 模型 CRC OK | 回退 | replay CRC OK | 交付比特 |
|---|---|---|---|---|---|---|
| 5000 尺子 | 5 | 5 | **5** | 0 | 5 | 10 440 |
| 全腿 1121a（limit 20） | 2 | 2 | **2** | 0 | 2 | 4 176 |

- **D=8：7/7**；同一批 5 个尺子单元用 **D=4：0/5**（速率匹配块 E=2592、3744 个擦除；D=4 不够）；
- 覆盖很窄（5/5000、2/50 000），因为第一版只支持 Z=96/BG1/TBS 261；
- 接缝新增：**filler 位按已知 0 写强正 LLR**（经典解码器有 `nof_filler_bits`，模型只能从 soft 知道）；
- 下一步 M3 attach / M4 iperf；D=8 的 ~8 ms 是参考臂的已知代价。

### 5.3 M4-Z96 实链：接缝/回退 PASS，模型覆盖要换 `cpu` 重测（2026-12-11）

`m3_depth4_b_m4_z96_long_20261211_165132`：46 次 gate/预测里 **42 次全零退化 → 经典回退**，4 次进 CRC 且 4/4 OK；
数据面 55.7k GTP-U UL/DL 正常。dump 证据链（D68）：NumPy 与 TF 导出图对同一 `soft` 全对（42/42 CRC 0），
Core ML `cpu` 42/42 一致，Core ML `all`（ANE/GPU fp16）42/42 全零。

结论：**M4 的"模型在链上"只证明了接缝、回退和 4 个块；覆盖率 PASS 需要 `OCUDU_DEPTH4_COMPUTE_UNITS=cpu` 重跑**。
脚本默认已改 `cpu`（日志头 `# depth4 units:`），`all` 仅作性能对照；Z=96 单块 `cpu` p50 4.98 ms。

### 5.3 M3 接入/数据（脚本就绪，空口待跑）

工具 `tools/fly_m3_depth4.sh`；runbook `depth4_s3_ota_m3_runbook.md`。
- B 腿（先跑）：`--phy_pipeline cpu --pusch_receiver_backend classic` + `OCUDU_DEPTH4_MODEL`；
  前 30 s 经典（`OCUDU_DEPTH4_STARTUP_GRACE_S=30`）覆盖 attach，之后模型路径打开；
- C 腿：`--phy_pipeline npu --pusch_receiver_model <depth3 bundle>` + 同一个 depth4 decode；
- 脚本做 stray-gNB 检查、默认重建 gNB、一次 SIGINT、摘要（attach 标记/depth4 覆盖/无线/`[ul_pipeline]`）；
- gNB `--dryrun` 已在 B200 配置上通过；**空口 attach/数据待跑**（需要电台/核心/手机）；
- M3 的 depth4 覆盖预计为 0（`pinned_mcs04` 的 TBS 小，attach 是 3-PRB Msg3）；覆盖留给 M4 的更高 MCS；
- 首跑诊断（D38）：attach/PDU 成功，ping 失败在 RLF/CSI（`SE_PHR -27 dB`）；**M3 默认 config 改为
  `pinned_mcs04_tx80_rx75.yml`**（MCS4 + 采集稳定的 tx 80/rx 75）；脚本支持 `LEG_CONFIG`（采集同名，
  优先于 `CFG`）；tx/p0 先不动，避免 UL 跷跷板。

---

## 6. 风险

| 风险 | 影响 | 应对 |
|---|---|---|
| CRC 位序/`nof_data_bits` 理解错 | 模型误判/回退 | M1 用经典解码器 bits 对照；不靠读代码 |
| `rm_buffer` 列偏移（2Z） | 模型输入错、全回退 | 用 dump 的 `soft_input` 对照；前 2Z 置零；离线验证 |
| LLR scale | 硬判决不变（β=0），但 fp16 极端值 | 1:1 先试；必要时除 40；记录 |
| 模型 1.33 ms | slot 超时/吞吐下降 | 参考臂可接受；记录 p50/p99；D=1 备选 |
| 引擎/链接依赖 | 编译失败/循环依赖 | 抽接口；`#ifdef __APPLE__`；非 Apple 经典 |
| HARQ 软缓冲 | 重传可靠性下降 | 只跑 `new_data`/`rv=0`；记录"模型处理后重传"块数 |
| UCI/多 CB/其他 Z | 误用模型 | 门控严格；不满足走经典 |
| 模型 `.mlmodelc` 未加载 | 全经典 | 启动日志明确；覆盖率 0 可见 |

---

## 7. 交付物

1. 代码：`pusch_decoder_impl` 的 depth4 分支（Apple 守卫）、引擎单例、装配/CRC/回退；
2. 单元/回放测试：M1/M2 的输入/期望/结果；
3. OTA 腿：M3/M4 的命令、日志、CSV；
4. 对照报告：经典 vs 模型（覆盖率、成功率、回退率、p50/p99、吞吐、attach）；
5. 文档更新：D35（S3-OTA 参考臂结果）、P0 §5 S4/S5 状态。

---

## 8. 与 P0/最终 D4-B 的关系

- 本方案是 **P0 的参考臂**，不是 P0 的"模型在环"最终目标；P0 的 attach 仍以经典回退为安全网；
- 它证明"depth4 的解码段能在真实链路里跑"，但**不证明** D4-B 的"一个模型/一次调用"和 500 µs；
- 若参考臂数据有价值（模型成功率/回退率/吞吐可接受），再评估：
  1. 把 trunk + 装配 + decode 合成 D4-B（S4-1..S4-3）；
  2. 或把 decode 段换成更省的表示（GNN/线性 Transformer，见 GNN 可行性计划）；
- 参考臂的失败样本（模型 CRC 失败块）是后续改进的直接输入。

---

## 9. 变更记录

| 版本 | 日期 | 变更 |
|---|---|---|
| v1.0 | 2026-12-11 | 首版：decode-only 模型接进 `codeblock_decode`；Z=96/BG1/单 CB/new_data/rv=0；M1–M5 测试阶梯 |
