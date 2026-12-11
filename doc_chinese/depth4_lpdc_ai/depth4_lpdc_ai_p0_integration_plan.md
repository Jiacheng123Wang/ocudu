# depth4 P0 实施计划：**把 CPU 端的 LDPC 解码集成进 depth4 网络，并在 ANE 上跑通**

> **定位**：本文件是 P0（集成第一飞）的**工作文档**——步骤、接缝、判据、命令。
> 设计依据：`depth4_lpdc_ai_network_design_v2_draft.md`（v2.2）与 `depth4_lpdc_ai_design_and_implementation.md`（D25/D26）。
> **P0 的目标不是性能、不是时延**：是"网络在链路上跑、手机能接入、数据通路打通"。
>
> 版本 **v1.0** ｜ 日期 **2026-12-08** ｜ 状态：**待执行**
>
> **引用约定**：`D<n>` = 过程日志条目；`NL§` = v2.2 网络设计节号；`d3§` = depth3 设计文档节号；
> `READER§` = `ai_pipeline_reader_guide.md`；`LV§` = `architecture_levers_beyond_width.md`。

---

## 0. 目标与判据

### 0.1 一句话

**把 `pusch_decoder`（CPU LDPC 解码）在 UL-SCH 这条路上替换成 depth4 模型的一次预测**：
平面 → 主干 → LLR 头 → **装配（一次 gather）** → **D 轮 × G 组消息传递（ANE）** → 硬判 → TB 比特 → host CRC → FAPI。
**一个模型、一次调用、不增加穿越。**

### 0.2 判据（P0 全过才算打通）

| 关 | 判据 | 证据 |
|---|---|---|
| **P0-a 图** | **G=46 一次全扫**（固定经典参数）与经典 1 次迭代的**符号一致率 ≥99.5%**；**G=8、D=5–6** 的 syndrome-zero 不低于经典 6 次的 −1 pp（诊断项） | `depth4_engine_check` 报告 |
| **P0-b 装配** | `ldpc_decode_dump` 的 rm_buffer 经 `idx/sign/add` + gather 后，与**第 0 次迭代的码字序软值**逐比特一致（int8 与 fp16 两档） | 单元测试 |
| **P0-c 单模型** | 一个 `.mlmodelc` 加载；`[depth4] decoded=N`，N>0；**预测次数 = 接收次数**（无第二次 `predict`） | 日志 |
| **P0-d 接入** | UE attach 成功、PDU 会话建立、ping 通 | 腿日志 |
| **P0-e 数据** | iperf 跑通、无归零、无 RF underflow（`--log.all_level warning`） | 腿日志 + 吞吐 |
| **P0-f 记录** | 模型 p50/p99（按 Z/CB）、整跳、**模型覆盖率**、CRC 失败率、经典回退率 | CSV/JSON |

★ P0 **允许**：① 只对**受支持包络**走模型（其余走经典）；② 模型 CRC 失败时**回退经典解码**（§7）。
两条都必须在日志里可数，且 P1 有预登记的去除计划。

★ **S3b 模型正确性已由 MIL 直写关闭（D31，2026-12-10）**：TF 前端路径废弃；engine check 待 S3-3。
P0-a/c/f 的 engine 证据现在可以开始拿；P0-d/e 仍可用经典回退先跑（标"回退接入"）。

★ **实链正确性腿必须 `OCUDU_DEPTH4_COMPUTE_UNITS=cpu`（D68，2026-12-11）**：`all` 让 Core ML 选到 fp16 的
ANE/GPU 路径，同一批 42 个真实 Z=96 块 **42/42 全零输出**；`cpu` 42/42 与 NumPy 一致（274 176 bit 差 61 bit）。
M3 脚本默认已改 `cpu`，`all` 只作性能对照。ANE 放置是 P1 的显式目标（E1/F1），不能再用"默认跑绿"代替测量。

### 0.3 不在 P0 范围

性能（KO→OK）、D 调优、int8/QAT、多 ANE、窄带桶优化、UCI 头、多 CB、HARQ 软合并。

---

### 0.4 原理：LDPC 解码为什么能"不训练"就变成推理网络

> 这一节回答一个必须说清的问题：**P0 凭什么不训练就能解码？** 答案是：
> 我们**没有训练一个网络去学会解码**，而是**把 BP 迭代原样展开成一张计算图**；
> 图的拓扑是码的 Tanner 图（常量），可学参数只有几个归一化/偏置/阻尼。
> 把它们设成经典解码器的值，这张图**就是**经典解码器。

### (a) 转换的四件事

| 步 | 做法 | 学不学 |
|---|---|---|
| **码结构 → 固定图** | 5G NR BG1：46×68 基图、316 条边、每条边一个 mod Z 移位；边表/移位/打孔/filler 位置是**常量索引** | **不学**（码的定义） |
| **一次 BP 更新 → 一个子步** | 一组校验上的 `v2c = soft[v] − c2v`；`c2v' = α·max(min_{e'≠e}|v2c| − β, 0)·sign`；`soft += λ·Σ(c2v' − c2v)`（组内用当前 soft） | 只有 `α/β/λ` 可学 |
| **D 轮 = D 次全扫** | 每轮按 G 组顺序覆盖所有校验（grouped-layered，§0.4(g)）；组间传递边上的 `c2v`（D20.3）。G=46 时一轮 = 经典一次迭代 | D、G 是超参 |
| **硬判** | `bit = (soft ≤ 0)`，确定性读出 | **不学** |

### (b) 初始权重 = 经典常数（所以能解码）

| 参数 | 经典值 | 出处 |
|---|---|---|
| `α`（归一化因子） | **0.8** | CPU 解码器的 `scaling_factor`（`ldpc_decoder_impl.h:192`） |
| `β`（offset） | **0** | CPU 解码器是归一化 min-sum，无 offset（0.5 是 Metal NMS 的默认） |
| `λ`（阻尼） | **1** | 无阻尼 |
| `s_in`（输入标定） | 由尺度契约定（§3.3） | 把 LLR 头的 tanh 域映射到解码器域 |

- 填入这些值，G=46 时 **D 轮 = D 次经典归一化 min-sum**，一个功能完整的解码器；G<46 时是部分串行。
- `D22` 实测：一层在固定经典参数时与经典解码器一次迭代**符号一致率 99.63%**。
- ★ "不训练"的准确说法是"**保真度初始化**"：网络一开始**就是**经典解码器，**不是随机网络**（随机初始化不会解码——D21 早期那些"能跑出数字但发散"的 run 就是这类）。

### (c) 固定 vs 学习

| 部分 | 来源 | 训练 |
|---|---|---|
| Tanner 图、移位、打孔/filler | 3GPP 码定义 | 永不 |
| `α/β/λ` | 经典值初始化 | **P1** 微调（学"比经典更好的归一化/偏置/阻尼"） |
| 可选 LUT、逐 RE 可靠性 | 额外容量 | P1（若需要） |
| depth3 主干 | 已训练（`CeB36_e120d`） | P0 冻结，P1 可联合微调 |
| 硬判、CRC | 确定性 | 不学（CRC 在 host） |

### (d) 训练买什么（为什么还值得做）

1. **比经典更好**：按度数/层学 `α/β`、LUT、逐 RE 可靠性——这是 NOMS 一族的目标；文献增益通常不大，所以 **P1 的判据是 KO 转化，不是"能不能解码"**。
2. **联合**：解码段在计算图里，梯度可以穿过它回到主干（IDD / 解码反馈）——这是 D4-B 相对"depth+CPU 解码器"的结构性增量，**必须训练**才能拿到。
3. **架构**：解码放进同一个模型、一次调用，省掉第二次设备穿越（404 µs）——**这一条不需要训练**，P0 就能拿到。

### (e) 三个常见理解的修正

| 常见理解 | 判断 | 准确的说法 |
|---|---|---|
| "depth4 = depth3 + 一个额外的 LDPC 解码**网络**" | 对一半 | 是**同一张图的一段**，不是第二个模型/第二次调用；接线来自码结构 |
| "还是需要训练的" | 对，但只对 P1 | 训练是**为了比经典更好**，不是为了"能解码"；P0 用经典常数就能跑通 |
| "网络要从数据里学会解码" | 不准确 | 解码能力来自**注入的码结构 + 展开的 BP**；若真要从零学"LLR→比特"的通用映射，26k 码长不可行 |

### (f) 为什么 P0 故意不训练

- 若 P0 失败，原因只可能在**管道**（装配索引、尺度、CRC、接缝、ANE 放置），不可能是"网络没训好"；
- 若先训练再集成，一个失败会同时有"模型不好"和"集成有 bug"两种解释，排查成本高一个数量级；
- P0 跑通后，P1 的 **(D,G) 扫描**与训练是在**已知正确**的管道上做，增量可归因。

### (g) 调度：不是 flooding，是 **grouped-layered**（D27）

- **文献**：Hocevar（SiPS 2004）、Zhang & Fossorier（Asilomar 2002）、Sharon et al.（IEEE Trans. IT 2007）：
  layered/串行调度约 **2× 收敛速度**，有限迭代下通常优于 flooding；精确 BP 下不动点相同。
- **我们自己的实测更硬**（`metal_ldpc/PLAN.md` §4.11，洪泛 vs 分层，同一 NMS 家族）：
  **mi 从 10 扫到 50 也对不齐 layered mi=6**（BG2 Z64 R1/2 @0dB：0/2000 vs 1986/2000；E2E 90.5% vs 99%），
  差 ~2 dB，是**调度结构性**的，不是"迭代不够"。
- **决定**：解码段 = **D 轮 × G 组**（G=1 是 flooding、**否决**；G=46 是全 layered、边界太多；**G=4–8 候选**），
  组内用"当前 soft"（Gauss-Seidel）。P0 从 **G=8、D=5–6** 起（G=46 只用于保真度对照）；P1 扫 (D,G) 选性能。
- **保真度的定义要跟着改**：只有 **G=46 的一次全扫**才与经典一次迭代逐位对齐；G<46 只保证常数初始化正确，
  保真度按**收敛行为**（syndrome-zero vs 经典）比，不按单轮逐位比。

★ **一句话：P0 证明"这张图是解码器、并且接得进链路"；P1 才证明"它比经典解码器更好"。**

---

---

## 1. 现状：CPU 端 LDPC 解码路径（代码事实）

```
pusch_processor_impl::process_data
  ├─ decoder->new_data(data, rm_buffer, notifier, cfg)            [pusch_processor_impl.cpp:679]
  ├─ demultiplex(decoder_buffer, harq_ack, csi1, demux_cfg)        [同上 :702]
  ├─ depth3.demodulate(demodulator_buffer, ...)                   [同上 :909]
  │     └─ 量化 + 解扰 + on_new_block（写 LLR）                    [depth3_receiver_impl.cpp:2061-2117]
  └─ 之后：pusch_decoder_impl
        ├─ segment → 每 CB rate_match                            [pusch_decoder_impl.cpp:280-320]
        ├─ ldpc_decoder::decode(output, rm_buffer, crc, cfg)     [ldpc_decoder.h:58-59]
        └─ CB CRC / TB CRC（单 CB 用 CB CRC；多 CB 用 crc24A）    [pusch_decoder_impl.cpp:455-485]
  → on_sch_data(pusch_decoder_result)                             [notifier_adaptor.h:276]
```

| 事实 | 位置 | 对 P0 的意义 |
|---|---|---|
| 解码器输入是**软缓冲**（rm 序，E 长），内部做 rate dematch | `ldpc_decoder.h:58`、`pusch_codeblock_decoder.cpp:26-42` | 装配的参照物就是它（`ldpc_decode_dump` 记录） |
| 解交织是**转置** `out[K·j+i]=in[i·Qm+j]` | `ldpc_rate_dematcher_impl.cpp:196-206` | 装配公式（§3.3） |
| 码字缓冲长 `N = 66Z`/`50Z`，从**打孔后**第 2 列算起 | 同上 `:76-78` | `Z = block_length/66`，Z 必须精确 |
| TB CRC：单 CB 用 CB CRC；多 CB 用 crc24A 比对最后一 CB 里的 24 bit | `pusch_decoder_impl.cpp:455-485`、`concatenate_codeblocks()` | host 侧 CRC 照抄 |
| TB 数据写进 `pdu.codeword->data` | `pusch_processor_impl.cpp:679` | 模型比特也写这里 |

---

## 2. 目标路径与门控包络

### 2.1 新接缝（不改 PHY 其它部分）

★ **branch 放在 `process_data` 的最前面**（在 `decoder->new_data` 之前）：只有这样才真的**跳过 CPU 解码器的准备**
（rm_buffer、分段、notifier 绑定），而不是"准备完再不用"。

```
process_data
  ├─ if (depth4_eligible(pdu, cfg))            ← 门控（§2.2）
  │     ├─ depth4_config cfg4{ bg, Z, N, K, tbs, mod, nof_cb=1, rv=0, data, ... }
  │     ├─ arm.demodulate_decode(cfg4, grid, est_results, demod_config, data, result)
  │     │     ├─ assemble plane（现成 pusch_depth3_input_plane）
  │     │     ├─ build idx/sign/add（host，§3.3）
  │     │     ├─ engine.predict_depth4(in, out)     ← 一次预测
  │     │     ├─ hard bits → TB payload；host CRC（§2.3）
  │     │     └─ 填 pusch_decoder_result
  │     ├─ notifier_adaptor.get_sch_data_notifier().on_sch_data(result)
  │     └─ return                              ← 跳过 new_data/demux/pusch_decoder
  └─ else：现有路径原封不动
```

`pusch_decoder_result` 的填法：`tb_crc_ok`（host CRC）、`nof_codeblocks_total=1`、
`mac_pdu_bytes=tbs/8`、`ldpc_decoder_type="depth4"`、`ldpc_decode_elapsed=predict 时间`；
`ldpc_decoder_stats` 可不填（或记 D 轮数），避免下游把它当成"经典迭代数"。

### 2.2 门控包络（P0 只支持这一格）

| 条件 | 取值 | 不满足时 |
|---|---|---|
| TB 的 CB 数 | **1**（单 CB） | 走经典（多 CB 放 P0-2） |
| `new_data` | true | 走经典（重传需要 HARQ 软合并） |
| `rv` | 0 | 走经典 |
| UCI | `nof_harq_ack == 0 && csi_part1 == 0` | 走经典（UCI 需要软比特） |
| `Nref` | 0 或 ≥ N | 走经典（限缓冲） |
| 平面宽度桶 | 受支持集（P0 先 `w108`） | 走经典 |
| **精确 Z** | 受支持集（P0 先 1–3 个值） | 走经典 |
| 调制 | 受支持集（与 bundle 声明一致） | 走经典 |
| **启动宽限** | 前 **30 s**（可配）全走经典 | 覆盖 attach 窗口（复用 depth3 的 `startup_grace` 机制） |

★ **为什么单 CB**：单 CB 时 TB CRC 就是该 CB 的 CRC（`pusch_decoder_impl.cpp:464-478`），host 侧只需
`crc16`（TBS ≤3824）或 `crc24A` 对整段算一次、判 0，不需要 CB 分段/重组。2–3 PRB × 256QAM（TBS≈2 024）与 Msg3 都是单 CB——
**P0 的目标格正好是单 CB**。
★ **为什么 rv=0 / new_data**：模型不做 HARQ 软合并；重传走经典（它本来就会合并）。

★ **为什么先 `w108`**：窄分配是 KO 的目标格；且一个宽度桶 + 1–3 个 Z 就能覆盖 P0 的观察窗口。

★★ **P0 的已知限制（必须记录，不许装作没有）**：模型路径**不写 HARQ 软缓冲**。
所以"首传由模型处理、CRC 失败、重传走经典"的块，重传时**没有第一次的软信息可合并**——它的可靠性低于全程经典。
P0 接受这一点（只要求链路通）；P1 的正解是"模型把合并后的软缓冲当作输入"（那时 rv 也变成必需输入，见 `d3§13.37e`）。
日志必须能数出"模型处理后重传"的块数。

### 2.3 host 侧 CRC（照抄 `pusch_decoder_impl`）

| CB 数 | CRC | 做法（与 `ldpc_decoder_impl.cpp:190` 同一约定） |
|---|---|---|
| 1，TBS ≤ 3824 | `crc16` | 对**去掉 filler** 的 K 位算 CRC，**结果 == 0 即通过** |
| 1，TBS > 3824 | `crc24A` | 同上，24 bit |
| >1 | 24B（每 CB）+ 24A（TB） | **P0 不做**（走经典） |

★ 注意约定：`crc_calculator::calculate(bits)` 是**对含 CRC 位的整段**算，合法码字得 **0**——
不是"算数据、比末尾 CRC"。这与 `pusch_codeblock_decoder.cpp` 的非早停路径和 `ldpc_decoder_impl.cpp:190` 完全一致。

★ 复用 `crc_calculator` 工厂（`crc_set.crc16/crc24A`）与 `select_crc()` 的判据（`pusch_decoder_impl.cpp:30-40`）。
★ 模型输出的 `tb_bits` 必须包含 CRC 位（它是系统位的一部分）；host 只做"算 + 比"。

---

## 3. 网络与 ANE

### 3.1 图（一份模型的形状）

```
x        [1, w, 14, 16] fp16      （平面）
  └─ trunk（CeB36_e120d：36 块 dense + dskip-entry + SE）
       └─ llr head → [1, w, 112] fp16（tanh，加扰域）
            └─ gather(idx) → [N] fp16
                 × sign → + add
                      └─ D 轮 × G 组：
                           每组 g：[ V→C（用当前 soft 减 c2v_g）→ C→V（按度数的 offset/scale）→ 软值替换 ]
                           ├─ soft     [N] fp16
                           └─ tb_bits  [K] fp16（0/1，硬判）
```

- **层内/调度**：见 NL§4.1；参数 35D（D=5–6 时 ~176–211 个，与 G 无关）；**调度是 grouped-layered，不是 flooding**（§0.4(g)/D27）。
- **导出实现**：V→C 的 gather 用**常量边索引**；校验归约用 **padding `[M, max_deg, Z]` + 掩码 + `reduce_min/sum`**；
  循环移位用**常量索引 gather**（按 Z 生成 `perm_in/perm_out`）；**没有 segment 算子**（I10）。
- **唯一的运行时索引**：开局那一次 `gather(idx)`。它的放置就是 E0。

### 3.2 ★ Z 必须精确：一份权重、按 (宽度, Z) 导出多份图

QC-LDPC 的移位是 **mod Z**，Z 变了就是另一个码。**不能**用 Z=384 的图去解 Z=96 的码字（详见 D25(d)）。

| 事实 | 处置 |
|---|---|
| 权重与 Z 无关（按度数的表 + λ） | **一套权重**、按 Z 导出（与 depth3 的 8 个桶同构） |
| 图的常量（边、移位、N、K）与 Z、BG 有关 | 每个 Z（和 BG）一份 `.mlmodelc` |
| 模型数 = 包络里 (宽度桶, Z) 对的个数 | P0 先 1–3 对；其余路由经典 |
| 规模化 | **E0-b**：测 Core ML flexible shape 能否让 Z 成为运行时维度 |

★ **P0 的第一件事之一**：用一段真实捕获（`OCUDU_UL_DUMP` + dump 索引）统计 **(平面宽度桶, Z, CB 数)** 的分布，
选出覆盖 ≥95% 接收的 1–3 对；这就是 P0 的受支持集。

### 3.3 装配参数包 `idx/sign/add`

```
c = 0 … N−1                         （打孔后码字位置；N = 66Z）
n = c div Z + 2 ,  z = c mod Z
k = c（c < nof_info_bits）/ c − nof_filler（c ≥ nof_systematic_bits）
RE = k mod K ,  b = k div K         （K = E/Qm = n_RE）
pos = f(RE)·112 + t(RE)·8 + b       （LLR 头 [f, t·8+b] 扁平位置）
L[c] = s_in · LLR_head[pos] · sign[c] + add[c]
```

- `s_in` 是**常数**（把 LLR 头的 tanh 尺度映射到解码器/bench 的 LLR 尺度，由 P0-b 定；不是可学参数也能跑 P0）。
- `add` 在 **LLR 单位**：打孔 0、filler +1e4、正常 0（+1e4 在 fp16 内，且对 BP 等价于"已知"）。
- ★ **`Z` 必须用与 `pusch_decoder` 同一套分段逻辑算出来**（`compute_nof_codeblocks` + `get_cblk_bit_breakdown`），
  门控与装配共用它，**不许各算一套**。

| 张量 | 形状 | 类型 | 生成 | 缓存 |
|---|---|---|---|---|
| `idx` | `[N]` | **int32** | host，按 (分配, TBS, rv, Qm, 宽度桶) | 按配置缓存 |
| `sign` | `[N]` | **fp16**（±1；不用 int8，避开 MLMultiArray 类型问题） | 每接收（Gold，`c_init = rnti·2^15 + n_id`） | 不缓存 |
| `add` | `[N]` | **fp16** | 打孔 0 / filler +1e4 / 正常 0 | 按配置缓存 |

- `pos` 的计算**不在图内**（避免 ANE 的整数整除/取模不确定性）。
- 解扰**在乘 `sign` 这一步**完成，不在输出比特上做事后处理。
- 尺度契约：模型内 LLR 是 tanh ∈ (−1,1)；解码段的输入标定 `s_in` 由 P0-b 的逐比特测试定（不是 0.75 拍脑袋）。
  `α=0.8`、`β=0`（CPU 解码器是归一化 min-sum，无 offset；Metal NMS 的 0.5 不是我们要替换的那个）也必须在**同一尺度**下才有意义。

### 3.4 导出（Python 侧）

| 项 | 做法 |
|---|---|
| 图构建 | 新文件 `lib/phy/upper/ai_signal_processors/depth4/ai_train/depth4_decode.py`：`LdpcLayer`（从 `work_tmp/m1/m1.py` 移植）+ `assemble` + `hard_decision`；主干与训练工具从 depth3 的 `ai_train` 复用 |
| 导出 | 复用 `export_deployment()` 的 coremltools 路径：fp16 / iOS17 / `mlprogram`；**4 输入 2 输出** |
| 输入名 | `plane`, `idx`, `sign`, `add` |
| 输出名 | `soft`, `tb_bits` |
| 元数据 | `depth4_bg/Z/N/K/D/width`、`depth4_layout=spatial` |
| 侧车 | `s_llr`、`a_noise`、`b_noise`（沿用 depth3） |
| 检查 | 导出后打印算子直方图；**不允许**出现 `unsorted_segment*`、动态 shape、`int8` 张量 |

### 3.5 引擎（Objective-C++ 侧）

`ocudu_coreml_nn_engine` 加两个方法（与 `init_depth3/predict_depth3` 同构）：

| 方法 | 行为 |
|---|---|
| `init_depth4(path)` | 加载；校验 4 输入（`plane/idx/sign/add`）与 2 输出（`soft/tb_bits`）；读元数据；**强制 `cpu_ne`** |
| `predict_depth4(in, out)` | 4 个 `MLMultiArray`（零拷贝）：plane fp16、idx int32、sign/add fp16；2 个 output backings；**一次** `predictionFromFeatures`；worker 线程 + job 结构（与 `job_is_depth3` 并列） |

- **一次调用**：整个图在一次 `predictionFromFeatures` 里；**禁止**在 arm 里再调一次 `predict`。
- **放置**：`OCUDU_DEPTH3_COMPUTE_UNITS=cpu_ne` 照旧（`all` 曾落到 GPU，`READER§7.1`）。
- **计时**：`last_predict_us`；另记每 (Z, CB) 的 p50/p99。

### 3.6 E0/E1：gather 的放置与每层代价

| 步 | 做什么 | 判据 |
|---|---|---|
| E0-1 | 一个最小 Core ML 图：`plane[1,108,14,16]` + `idx[N]` int32 → gather → 输出 | 模型能编译、能跑 |
| E0-2 | 用现有 probe 读 `MLComputePlan` 的**算子放置** | gather 在 **ANE**（F1）或 **CPU**（F2） |
| E0-3 | 测单次 gather 与 8 层空壳图的 p50 | gather ≤20 µs；空壳图 p50 记录（NL§5.2 表） |
| **E0-b** | flexible shape：Z 作为运行时维度 | 能 ⇒ 每宽度桶一份图；不能 ⇒ 按 Z 编译 |
| **E1** | **空壳 BP 图**（G=1/4/8/46 × D=2/4/6/8，权重随机）的算子数与 p50 | 算子数 ≤300；p50 按 (Z, CB, G, D) 记录；**p50 vs G×D 的斜率** = 每子步是否溢出（§3.7） |

★ **F1/F2/F3 的定义**见 NL§3.5；**F2 仍是"一个模型、一次调用"**，只是 gather/BP 由 Core ML 放到 CPU，
代价是一次模型内搬运（0.1–0.2 MB），**不是** 404 µs 的第二次调用。

### 3.7 层间同步：和 Metal LDPC 解码器的区别（**不会有同样的等待**，但有同构的残留成本）

**Metal 解码器为什么慢**（第一代实测）：每次迭代是**一次 kernel 派发**，layered 调度约 **46 dispatch/迭代**，
6 次迭代 ⇒ **2 760 dispatch/TB**；每次派发要 global barrier + 全局内存往返。
证据：同一码块"迭代 10.00 次 vs 3.67 次"而**时间只差 8%** ⇒ 时间花在派发/同步，不在算术；
最终 Metal **641–974 µs** vs CPU **4.8–29.3 µs**。

**G×D 子步图不同在哪**：

| | Metal layered 解码器 | G×D 子步图（Core ML / ANE） |
|---|---|---|
| 调用粒度 | 每迭代/每层一次 kernel | **整张图一次 `predictionFromFeatures`** |
| 同步 | grid barrier / 派发边界 | **无显式 barrier**；按数据依赖调度 |
| 边界数 | **2 760 / TB**（6 迭代，46/迭代） | **G×D 子步 × ~6–8 算子 ≈ 250–380 / TB**（G=8,D=5–6），少 7–11× |
| 边界代价 | 派发 + global memory 往返 | 算子开销（~µs 级，待测）+ 可能的激活搬运 |
| 并行 | 受 occupancy + sync 限制 | 整张量算子，ANE 流水 |

⇒ **没有"每层一次 kernel + grid barrier"的那种等待**：图的子步之间是**数据依赖**（组 g 的结果本来就需要组 g 的输入），
由 ANE 的调度器处理；调用者只在整张图结束时等一次。

**"边界"到底贵在哪**：一个边界 = 组 g → 组 g+1 的**数据依赖**（组 g+1 要读更新后的 `soft`）。它不是一条 barrier 指令，
但有三项代价：① **串行化**（组 g+1 的 V→C 不能与组 g 的 C→V 重叠）；② **每子步 6–8 个算子的固定开销**；
③ **可能的 `soft` 读回/写回**（`[68,Z]` 每个边界一次）。边界数 = **G×D**。

**G 的代价（D=6、Z=384 的估算；算术量不随 G 变，变的是算子数与串行化）**：

| G | 子步/轮 | D=6 的子步 | ~算子数 | 估算时延（1–3 µs/算子） | 收敛 |
|---|---|---|---|---|---|
| **1**（flooding） | 1 | 6 | ~60 | 0.06–0.2 ms | 已实测：比 layered **差 ~2 dB**（mi=50 也补不回） |
| 2 | 2 | 12 | ~90 | 0.1–0.3 ms | **未知**（"两相"最便宜的串行化） |
| 4 | 4 | 24 | ~170 | 0.2–0.5 ms | **未知** |
| 8 | 8 | 48 | ~340 | 0.3–1.0 ms | **未知**（P0 候选） |
| 16 | 16 | 96 | ~670 | 0.7–2.0 ms | **未知** |
| **46**（全 layered） | 46 | 276 | **~1 900** | **1.9–5.7 ms** | 基准：追平经典 layered |

★ 对照 Metal：分层解码器 6 轮约 **290 dispatch**（2+6×48），实测 **641–974 µs** ⇒ **~2.2–3.4 µs/dispatch**。
G=46 的 276 个子步与它的 dispatch 数量是**同一量级**——Metal 的"派发税"在图上会以"算子税"的形式回来。
**这就是"G=46 边界太多"的具体含义：不是算术贵，是 1 900 个算子的固定开销 + 276 个串行点。**

★ **G=4–8 的性能折衷**：G<46 是**部分 Gauss-Seidel**（组内一次更新、组间串行）。收敛增益随 G 单调，
但**中间点没有测过**：我们只知道两端（G=1 差 ~2 dB、G=46 是基准）。G=4–8 能拿回 2 dB 里的多少，
**只能测**；而且**分组方式/行序是免费旋钮**（连续行 vs 高码率行优先 vs 跨轮正反序），坏的分组会浪费 G。
D 可以部分补偿（G=8,D=8 vs G=46,D=4 的曲线可能交叉），所以 **(G,D) 的 BLER 曲线与 (G,D) 的时延曲线要画在同一张图上**。

**但不要以为免费——三件残留成本，第三件才是与 Metal 同构的风险**：

| # | 残留成本 | 量级 | 谁测 |
|---|---|---|---|
| 1 | **串行依赖**：G×D 子步是链，不能并行 | 子步临界路径 × G×D | E1 |
| 2 | **每子步算子开销**：gather/归约/广播/加，~6–8 个算子 | ~200–380 算子 × (1–3) µs ≈ 0.2–1.1 ms（估） | E1 |
| 3 | **激活搬运/溢出**：边张量 `[316,Z]` 0.08–0.24 MB/子步；若 ANE 片上放不下，每子步一次 DRAM 往返 | 8–38 MB/次 × G/8 ⇒ 0.1–0.6 ms（按 60 GB/s） | E1 |

★ **第 3 件就是 Metal 的"global memory 同步"在图上的对应物**：不是 barrier，而是**每层把状态写回/读回内存**。
ANE 的工作集有悬崖（depth3 高层 §6 记录的 2–4.7 MB），所以它**不是不可能发生**——E1 的空壳图必须按 (Z, CB) 测，
看 p50 是随 D 线性（每层都溢出）还是亚线性（片上复用）。

**还有一个更现实的"同步"风险：图被切分。**
如果 `gather(idx)`（或某个归约）被 Core ML 判给 CPU，整张图会变成 **ANE | CPU | ANE** 的分区，
每个切分点有**一次张量搬运 + 一次等待**。但那是 **2 个切分点**，不是 D 个 barrier——这就是 F2 与"两个模型"的本质区别。
E0 的 `MLComputePlan` 就是看这个：**图的切分点数量 > 2 才需要担心**。

**缓解手段**（按性价比）：
1. **grouped-layered，G=4–8**：G=1（flooding）已被实测否决（§0.4(g)），G=46 边界太多；G=4–8 是"收敛 vs 边界"的折中；
2. **算子融合**：`α/β` 表折进常量/乘加（depth3 的 FoldedScaleConv 教训），少一个 elementwise 就少一次边界；
3. **CB 批**：op 数不随 CB 数增长，多 CB 摊薄每层开销（P0 单 CB，P1 用）；
4. **fp16（后续 int8）**：激活体积减半/减到 1/4；
5. **D 与 G 一起由 P1 的性能选**：边界数 = G×D；先加 G（layered 每轮更值钱）再减 D，不是拍出来的。

★ **一句话**：**不会有 Metal 那种"每层 kernel + grid barrier"的等待；它被换成了"G×D 个串行子步 × 每子步算子/搬运开销"。**
后者是**可测的**（E0 看切分、E1 看每层 p50），而且边界数少一个数量级；如果第 3 件成本随 D 线性上升，那就是图上版的"同步税"，
E1 会直接把它显示成"p50 vs D"的斜率。

---

## 4. 装配单元测试（不训练、不 ANE）

**目的**：在碰 ANE 之前，证明 §3.3 的索引公式是对的。

| 测试 | 参照 | 判据 |
|---|---|---|
| T1 索引 | `ldpc_decode_dump` 的**解码器输入**（rm_buffer，E 长）＋ 一次 dump 的 `iterations=0` 码字序软值 | `idx` + gather 后逐比特一致 |
| T2 符号 | 已知 `(rnti, n_id)` 的 Gold 序列 | `sign` 与经典解扰序列逐比特一致 |
| T3 打孔/filler | 带 UCI 打孔与 filler 的样本（`d3§28` 的两族：44 打孔 / 17 缩短） | 打孔位 = 0、filler = 大正数、位置正确 |
| T4 尺度 | dump 的 int8 LLR 与模型头的 `tanh` | 映射到同一坐标系后误差 ≤1 个量化步；`s_in` 由它定 |

- 位置：`lib/phy/upper/ai_signal_processors/depth3/test/`（与现有 `test_shipped_bundle_contract.py` 并列）。
- 命令示例：`python3 test/test_depth4_assembly.py --dump <dir> --bg 1 --z <Z>`。
- ★ T1 必须**先 int8、再 fp16**：int8 是 dump 的域，fp16 是部署的域；两档都过才算对。

---

## 5. 分步实施（S0–S7）

> 每步都有**退出判据**；不过就停在这一步，不进下一步。

### S0. 冻结基线（0.5 天）

| 项 | 命令/产物 |
|---|---|
| 二进制 | `sha256sum` 记录；`ul_chain_replay` 版本 |
| 现役模型 | `ai_assets/depth3_ceb36_e120d_1128` 的 bundle sha |
| 配置 | 30 kHz、1 ANE、`--expert_phy.phy_pipeline npu`、`PURE`、`--log.all_level warning` |
| 基线腿 | 一条 60 s 经典腿：attach + ping + 吞吐 + 时延 |

**判据**：基线腿干净（attach/ping/吞吐），后面所有对比以它为准。

### S1. E0 + 捕获统计（0.5–1 天）

| 步 | 做什么 | 判据 |
|---|---|---|
| S1-1 | **E0**（§3.6）：gather 的放置与单次代价 | 决定 F1/F2/F3 |
| S1-2 | 用一段真实捕获统计 **(平面宽度桶, Z, CB)** 分布 | 选出覆盖 ≥95% 接收的 1–3 对（§3.2 的受支持集） |

### S2. 离线 bench：装配 + **grouped-layered** + 保真度（1–1.5 天，不碰 ANE）

| 步 | 做什么 | 判据 |
|---|---|---|
| S2-0 | 跑通 `doc_chinese/depth4_lpdc_ai/work_tmp/m1/m1.py` 的 Keras 形状推断（D24 的三个修法） | per-degree、200 轮能跑 |
| S2-1 | **把 `m1.py` 的层扩成 grouped-layered**：G 个静态校验组、组内 Gather/segment 归约、组间顺序；先跑 **G=46**（全 layered）再 **G=8** | G=46 与 G=8 都跑通；参数量与 G 无关（~35D） |
| S2-2 | 用 `ldpc_decode_dump` 做 §4 的 T1–T4 | 全过 |
| S2-3 | **保真度**：G=46 一次全扫（固定经典参数 α=0.8/β=0/λ=1）vs 经典 1 次迭代 | 符号一致率 **≥99.5%** |
| S2-4 | **G 扫描**（G=1/4/8/46 × D=2/4/6/8）在参考库上出 syndrome-zero / BLER | 曲线交给 P1；P0 只取 **G=8、D=5–6** 进模型 |
| S2-5 | G=8、D=5–6 的 syndrome-zero vs 经典 6 次 | 不低于 **−1 pp**（诊断项） |

### S3. 导出与引擎跑通（1–1.5 天）

| 步 | 做什么 | 判据 | 状态（2026-12-10） |
|---|---|---|---|
| **S3a 导出图** | `depth4_export.py` 建**导出图**（padding check 域 + 常量 gather 把 QC 移位折进读地址 + one-hot matmul 做两处 scatter；不用 segment/scatter）；`.mlpackage` → `xcrun coremlcompiler` → `.mlmodelc` | 编译成功；算子直方图无 segment/动态 shape；**导出图 vs NumPy 逐比特**（8 个 (G,D)） | ✅ **过**：8 个 (G,D) 与 NumPy 一致；8 校验小图 Core ML fp32 一致 |
| **S3b 整图 Core ML** | **MIL 直写**（`depth4_mil.py`，绕开 TF 前端）；`depth4_engine_check` 喂真实平面 + `idx/sign/add`，G/D 作参数；**整图 46 校验** | **hard bits / TB CRC 与 bench 同输入一致**；soft 在 **fp16 容差**内（不是逐比特） | ✅ **模型正确性（D31）**：fp32 8 个 (G,D) 与 NumPy 一致、bits exact；fp16 10 个噪声码字与 fp32 bits 相同、syndrome 0；**engine check 仍待 S3-3** |
| S3-3 测速/放置 | p50/p99（按 **Z、CB、G、D**）与算子放置 | **S3b 过了才有意义**；之后才开始记可用数字 | **decode-only（D32–D34）**：engine check 20 向量 0 错；降本后 D=1 最好 **543 µs**（G=8）、D=2 **1.33 ms**、D=4 **4.03 ms** ⇒ **500 µs 不可达，手机接入的模型在环有风险**；放置探针不可用；tier 对比提示 **CPU-bound**，不能声称 ANE |

**判据**：同输入下 **Keras/NumPy 图 == Core ML 图**（hard bits / TB CRC；soft 在 fp16 容差内），否则不许上链。
★ **S3b open 的影响（见 D30）**：P0-a/c/f 的 engine 证据不可得；P0-d/e 可以用**经典回退**先跑通，但报告必须写"**回退接入**"，不是"模型在环"。
★ **G=46 只做保真度对照，不进 P0 的部署图**（边界太多，§3.7）。

### S4. C++ 接缝（1.5–2 天）

> ★ **decode-only 参考臂的实链方案**（先做最小接缝、不跳过 new_data/demux/demod）见
> `depth4_s3_ota_implementation_plan.md`（v1.0, 2026-12-11）；它把 S3 模型接到 `codeblock_decode`
> 的 `rate_match` 之后、经典 `decode` 之前，M1–M5 逐级验证后再上 OTA。

| 步 | 文件 | 做什么 |
|---|---|---|
| S4-1 | `pusch_depth3_receiver.h` | 加 `demodulate_decode()` + `depth4_result`（或新接口 `pusch_depth4_receiver`） |
| S4-2 | `pusch_depth3_receiver_impl.cpp` | 装配 → 建 kit → `predict_depth4` → 硬判 → TB CRC → 填 result；**不做第二次预测** |
| S4-3 | `pusch_processor_impl.cpp` | §2.1 的 branch + 门控；跳过 `new_data/demux/pusch_decoder`；`on_sch_data` |
| S4-4 | `ocudu_coreml_nn_engine.h/.mm` | `init_depth4/predict_depth4`（§3.5） |
| S4-5 | `pusch_depth3_model_map.h` | 模型选择键从 Qm 扩到 (Qm, 宽度, Z) |

**判据**：`ul_chain_replay` 的 depth4 模式，对一段包含受支持包的捕获：**TB CRC 与经典逐块一致**（受支持的包）；
不支持的包走经典、结果与基线一致。

### S5. 第一飞：attach（0.5 天）

- 门控 + **启动宽限 30 s** 把 attach 窗口全部路由经典 ⇒ attach 不受模型影响。
- **判据**：UE attach、PDU 会话、ping 通；`[depth4] decoded=N`（N 可能为 0 或很小，允许）；
  若 N=0，先确认门控没有把全部包挡掉（打印被挡原因计数）。

### S6. 数据通路（0.5–1 天）

- iperf（或等价）满流量；`--log.all_level warning`；记录 RF underflow。
- **判据**：吞吐 ≥ 基线的 90%（P0 只要求"通"，不要求 ≥100%）；无归零；模型覆盖率 > 0。

### S7. 记录与回滚演练（0.5 天）

| 项 | 产物 |
|---|---|
| 时延 | `[depth4] predict_us` 的 p50/p99，按 (Z, CB) |
| 覆盖率 | 模型解码数 / 总接收数 / 被门控挡掉的分类计数 |
| CRC | 模型 CRC-OK 率、回退率、与经典的一致率 |
| 回滚 | 一个配置项切回"现役 depth3 + 经典解码"，复跑 S5 的 attach 腿 |

---

## 6. 证据与日志（P0 的"真的跑了"）

| # | 证据 | 强度 |
|---|---|---|
| 1 | `[depth4] decoded=N fails=M`（每接收一行汇总） | ★★★ |
| 2 | `[depth4] gated reason=...`（被挡原因分类计数） | ★★★（防止"全部被挡，看着干净"） |
| 3 | `[depth4] predict_us p50/p99` | ★★ |
| 4 | TB CRC 与经典的逐块一致率（受支持集） | ★★★ |
| 5 | **反向证据**：任何 `fallback`/`failed` 行都证明这一块不是 AI 结果 | ★★ |

★ 沿用 depth3 的教训：**不看"没有 DEGRADED 行"**（日志是 1/1000 采样的），**看计数**（`READER§8/§9`）。

---

## 7. 降级、回退、回滚

| 场景 | 行为 |
|---|---|
| 门控不满足 | 走经典（计数 + 分类） |
| 模型加载失败 | arm 的 `is_bound=false`，全走经典；启动期报错 |
| 预测失败 / 超时 | 该接收走经典（若软比特可用）；否则写零 + 计数 |
| **P0 的经典回退** | 模型 CRC 失败 ⇒ 用模型 `soft` 重排成 rm 序，喂经典解码器；**P1-f 去掉** |
| 回滚 | 配置切回 `depth3` 后端 + 经典解码（现役 bundle 仍在 `ai_assets/`） |

★ 回退**不增加设备调用**：经典解码在 CPU，模型 `soft` 已经在 host 内存里。

---

## 8. 风险（按概率×影响排序）

| # | 风险 | 早期信号 | 处置 |
|---|---|---|---|
| 1 | **gather 落 CPU 且慢** | E0-3 p50 > 50 µs | F2 记录；F3 包络；缩窄分配；**不回两模型** |
| 2 | **Z 变体太多** | 捕获里 (宽度,Z) 对 > 8 | P0 只支持覆盖 95% 的 1–3 对；其余经典 |
| 3 | **尺度契约错**（`s_in`/`β`） | T4 不过；syndrome 很高 | 先用 T4 钉死；不要跳过 |
| 4 | **装配错**（offset/filler/打孔/解扰） | T1–T3 不过 | 回 §3.3 推导；用 `d3§28` 的两族样本 |
| 5 | **调度**：flooding 已否决；G<46 的收敛损失 | P0-a 低于 −1 pp | 加 G（4→8→16）；仍不行再减 D；**不许回到 G=1** |
| 6 | **attach 被拖坏** | attach 失败 | 门控把 Msg3/UCI/rv≠0 全路由经典；确认被挡分类 |
| 7 | **TB CRC 写错** | P0-c 与经典不一致 | 照抄 `pusch_decoder_impl` 的 CRC 选择与比对 |
| 8 | **导出静默丢层**（depth3 的旧坑） | 参数量/张量数与源模型不符 | 导出后校验张量数 + 逐比特对比（S3-2） |
| 9 | **HARQ 不回写软缓冲**（P0 的已知限制） | 首传模型、重传经典的块掉吞吐 | 记录这类块数；P1 让模型吃合并软缓冲 |
| 10 | **激活溢出 / 图被切分**（§3.7 的"同步税"） | E1 的 p50 vs D 呈线性；plan 里切分点 > 2 | 融合算子、缩 D、截断、fp16；F3 包络 |
| 11 | **G 要 46 才追平 layered**（D27(f)） | G=8 的 BLER 明显不够；G=46 的 ops 超 E1 预算 | 先加 G 到 16/46 看曲线；若代价不可接受 ⇒ **F2（同一 predict 内 CPU）** 或"解码留给经典、depth4 转联合反馈" |

---

## 9. 附录

### A. 代码索引（P0 会碰到的）

| 文件 | 用途 |
|---|---|
| `lib/phy/upper/channel_processors/pusch/pusch_processor_impl.cpp` | 主流程；branch 点（:679 解码器、:702 demux、:909 demodulate） |
| `lib/phy/upper/channel_processors/pusch/pusch_depth3_receiver.h` | 接缝接口；加 `demodulate_decode` |
| `lib/phy/upper/channel_processors/pusch/pusch_depth3_receiver_impl.cpp` | 装配、预测、量化/解扰（:2061-2117）、桶选择（:1121-1140） |
| `lib/phy/upper/channel_processors/pusch/pusch_depth3_input_plane.{h,cpp}` | 平面（12 通道、`MIN_PRB=1`） |
| `lib/phy/upper/channel_processors/pusch/pusch_decoder_impl.cpp` | TB CRC 逻辑（:455-485）、`select_crc`（:31-40） |
| `lib/phy/upper/channel_coding/ldpc/ldpc_rate_dematcher_impl.cpp` | 解交织/循环缓冲（:29-206） |
| `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_coreml_nn_engine.{h,mm}` | 引擎；`init_depth3`（.mm:510）、`predict_depth3`（.mm:814） |
| `doc_chinese/depth4_lpdc_ai/work_tmp/m1/m1.py` | 层实现与保真度/自检的参照（P0 的 `depth4_decode.py` 从它移植） |
| `lib/phy/upper/ai_signal_processors/depth4/` | P0 的新代码落点（当前只有 README） |
| `lib/phy/upper/ai_signal_processors/depth3/ai_train/` | 主干、训练、导出、数据集（`train_depth3.py`、`depth3.py`、`make_bucket_bundle.sh`） |

### B. 模型 I/O 规格（P0，单 CB）

| 名称 | 形状 | 类型 | 说明 |
|---|---|---|---|
| `plane` | `[1, w, 14, 16]` | fp16 | depth3 平面 |
| `idx` | `[N]` | int32 | 装配索引 |
| `sign` | `[N]` | fp16 | 解扰 ±1 |
| `add` | `[N]` | fp16 | 打孔/filler 常量项 |
| `soft` | `[N]` | fp16 | 码字序软值 |
| `tb_bits` | `[K]` | fp16 | 硬判（0/1） |

### C. 一个可行的 P0 受支持集（示例，按捕获改）

| 桶 | 宽度 | Z | 典型场景 |
|---|---|---|---|
| `w108` | 108 | 96 | 2–3 PRB × 256QAM（TBS≈2 024，crc16） |
| `w108` | 108 | 64 | 2 PRB × 64QAM |
| `w180` | 180 | 128 | 4–5 PRB × 256QAM |

★ 这三个只是示例；**实际集合由 S1-2 的捕获统计决定**（覆盖 ≥95% 的接收）。
★ P0 的调度配置：**G=8、D=5–6**（全扫的 G=46 只用于保真度对照）。

### D. 常用命令（以现有工具为准）

```bash
# 捕获（含 LDPC dump：解码器输入 + 每迭代软值 + syndrome）
OCUDU_UL_DUMP=/tmp/leg OCUDU_LDPC_DUMP=/tmp/leg/ldpc OCUDU_LDPC_DUMP_ITERS=1 \
  ./build/apps/gnb/gnb -c <config> --expert_phy.phy_pipeline npu --log.all_level warning

# 回放（离线，先验证接缝与 CRC）
./build/lib/phy/upper/channel_processors/metal/test/ul_chain_replay --dump /tmp/leg ...

# 引擎自检（新工具，仿 depth3_engine_check）
./build/.../depth4_engine_check --model <bundle>.mlmodelc --dump /tmp/leg --z <Z>
```

### E. 与 P1 的交接

P0 结束后必须留下：受支持集统计、gather 放置结论、逐比特一致报告、模型覆盖率、CRC 一致率、**(Z,CB,G,D) 时延 CSV**。
**P1 的 (D,G) 扫描与 KO 转化直接在这套设施上做**，不另起一套（S2-4 的 G 扫描曲线就是它的起点）。
