# depth4 码结构神经解码可行性实验计划（v1.0）
## ——以文献 #8（5G/6G GNN）为首选候选，先在小码上判定"值不值得上 5G NR 长度"

> 日期：2026-12-11；状态：**规划（pre-registered gates）**；依据：`survey/depth4_pure_feedforward_ldpc_survey.md` §5、
> 文献 #8 摘要、Cammerer GNN（开放全文）、5G LDPC Linear Transformer / MMPD / ECCT / CrossMPT。
> 本文只规划**可行性实验**，不是 P0 的接入计划；P0 的 attach 仍走经典回退。

---

## 0. 目标、范围与结论先行

### 0.1 目标

在**不直接上 5G NR 长码**的前提下，用 2 个 5G NR LDPC 小码回答三个问题：

1. **性能**：一个 code-aware 神经解码器（首选文献 #8 的 GNN）能否在瀑布点**匹配或超过 BP-6**（生产级 6 次迭代），而不是只超过 1 次 BP？
2. **成本**：它的**推理延迟、参数量、内存**是多少？能否落进 500 µs–2 ms 的预算（P0 attach 的 slot 是 500 µs）？
3. **可扩展性**：在 BG2 Z=32 → BG1 Z=64 → BG1 Z=96 上，性能/成本是否还成立？如果小码都不过，5G NR 长度（N=6k–26k）不做。

### 0.2 范围

| 项 | 选择 |
|---|---|
| 首选架构 | **文献 #8**：5G/6G LDPC 的 GNN（Tanner 图 + MLP/GRU/LSTM 消息函数） |
| 备选架构 | Cammerer GNN（开放全文，可复现）；5G LDPC Linear Transformer；MMPD/CrossMPT（若代码可得） |
| 基线 | **BP-6**（Sionna）、经典 min-sum、BP-1（仅作对照，不作判据） |
| 码 | BG2 Z=32（N=1,600）、BG1 Z=64（N=4,224）；stretch：BG1 Z=96（N=6,336） |
| 信道 | 先 AWGN + BPSK/QPSK；后续再做 depth3 LLR 分布/OTA |
| 判据 | BLER 差距、延迟、参数量、训练成本；**pre-registered**，不看完结果再改 |

### 0.3 结论先行（计划层面的判断）

- **#8 不是"纯前向"**：它保留 Tanner 图、做 T 轮消息传递，是 **code-aware + iterative**；但它的复杂度是 **O(T·E·d)**（E=边数），
  比注意力的 O(N²) 更适合 5G NR 长度——这是选它而不是纯 MLP 的原因。
- **#8 的"性能更好"必须对 BP-6 验证**：只超过 1 次 BP 不算数（5G Linear Transformer 就是只超过 1 次 BP）。
- **时间成本未知是本次实验的核心未知量**：Phase 1 就先测 CPU/ANE 延迟，不等性能全跑完。
- 如果 G1/G2/G3 任一不过：**停止/转向**（5G Linear Transformer/MMPD 或"预测器+经典 BP"），不继续堆 5G NR 长度模型。

---

## 1. 为什么选文献 #8；以及"纯前向"的澄清

### 1.1 #8 是什么

IEEE 11460731（2026）：**Graph Neural Network Approaches to LDPC Decoding in 5G/6G Communications**。
摘要要点（公开片段）：

- 针对 5G/6G LDPC；用 **GNN 利用 Tanner 图结构**，把固定消息传递规则换成可训练神经层（**MLP、GRU、LSTM**）；
- 在 benchmark 和 **5G NR LDPC** 码上仿真；宣称在 AWGN（及衰落/非线性）下优于 BP/MS；
- **没有给出推理时延/手机成本**（摘要层面）。

### 1.2 它不是"纯前向 (a)"，但仍是当前最现实的候选

| 维度 | 纯前向 (a) | #8 GNN | 为什么选 #8 |
|---|---|---|---|
| 用 H？ | 不用 | **用**（Tanner 图） | 5G NR 码的奇偶约束不能从数据里"猜" |
| 迭代？ | 无 | **T 轮消息传递** | 与 BP 同阶但可学习；不是无迭代 |
| 复杂度 | O(N·H) 或 O(N²) | **O(T·E·d)** | E≈316Z/197Z，长码比注意力友好 |
| 5G NR 证据 | 无 | **有（论文声称）** | 至少对标 5G LDPC |
| 时间成本 | 未证 | **未知（本实验测）** | 正是要回答的问题 |

★ 结论：**先不追"纯前向"，先追"code-aware + 稀疏 + 可学习"的 GNN**；如果它在小码上都打不过 BP-6，
纯前向更不可能；如果它过了，再讨论"能否去掉/减少消息传递"。

### 1.3 全文获取（Phase 0 的第一件事）

★ **#8 全文已获取**：`ref_paper/Graph_Neural_Network_Approaches_to_LDPC_Decoding_in_5G_6G_Communications_2026_IEEE.pdf`。
Phase 0 直接从全文提取：T（迭代/层数）、d（隐藏维）、消息函数（MLP/GRU/LSTM）、节点更新、训练数据/SNR、
码型/Z、BP 基线迭代数、时延。

- 若全文中的某些细节仍缺失，用 **Cammerer GNN（arXiv 2207.14742，已下载）** 补同族实现，并明确标注差异；
- #8 的"时延未知"仍需在 Phase 1 实测（论文很可能只报 GPU 训练/复杂度）。

---

## 2. 研究问题与假设

| 编号 | 假设 | 判据/备注 |
|---|---|---|
| H1 | #8 GNN 在 BG2 Z=32、BG1 Z=64 的瀑布点匹配/超过 **BP-6** | 目标 BLER 1e-2（以及 1e-3，若样本够）；差距 ≤0.3 dB |
| H2 | 其推理延迟/参数可落进预算 | CPU 单线程 ≤500 µs（G1）/≤1 ms（G2）；参数 ≤5/10 MB |
| H3 | 一个模型能跨 SNR；跨 Z 需要 per-Z 模型，成本可接受 | 跨 SNR ≤0.2 dB；per-Z 模型数/大小记录 |
| H4 | 在 depth3 LLR 分布/OTA 上仍成立 | Phase 4 才做；AWGN 通过后再谈 |
| H0 | 以上任一不成立 | 停止/转向；不"再调一版" without recorded reason |

★ 预注册：**BP-6 是主基线**；BP-1 只用于说明"超过 1 次 BP 不算赢"。

---

## 3. 实验设计

### 3.1 码与速率匹配

| 码 | 全码字（含 2Z 打孔） | 传输码字 | K | 母码率 | H 边数（约） | 用途 |
|---|---|---|---|---|---|---|
| BG2 Z=32 | 52×32=1,664 | 50×32=1,600 | 10×32=320 | 1/5 | 197×32=6,304 | G1 主码 |
| BG1 Z=64 | 68×64=4,352 | 66×64=4,224 | 22×64=1,408 | 1/3 | 316×64=20,224 | G2 主码 |
| BG1 Z=96 | 68×96=6,528 | 66×96=6,336 | 22×96=2,112 | 1/3 | 316×96=30,336 | G3 stretch |

- **第一轮用母码**（不速率匹配），隔离"解码器"本身；前 2Z 打孔位作为擦除（LLR=0），filler 作为已知。
- **第二轮加 5G NR 速率匹配**（TS 38.212：E、rv=0、打孔/缩短/filler），用 Sionna 的 `LDPC5GEncoder/Decoder` 生成；
  GNN 输入为码字序（含擦除/已知），与我们的 depth4 装配约定一致。
- 码率/调制：先 BPSK/QPSK（LLR 简单）；后续再 16/64/256QAM（LLR 分布不同）。

### 3.2 数据

| 项 | 方案 |
|---|---|
| 训练 | **全零码字**（线性码的 syndrome 训练性质；避免过拟合码本），随机噪声；SNR 覆盖瀑布 ±2 dB |
| 验证/测试 | **随机码字** + 独立噪声；每个 SNR ≥100–500 帧错误 |
| 样本量 | 1M（首轮）/5M（若欠拟合）；固定 seed；训练/验证/测试分开 |
| 课程 | 先高 SNR/短码，再低 SNR/长码；记录是否必要 |
| 后续 | depth3 LLR 分布/OTA 参考库（Phase 4，不在首轮） |

### 3.3 模型

| 模型 | 角色 | 说明 |
|---|---|---|
| **#8 GNN** | 主候选 | 按全文实现；T/d/消息函数/节点更新照论文；若全文不可得，用 Cammerer 同族 |
| Cammerer GNN | 备选/基线 | arXiv 2207.14742；开放、可复现；与 #8 同族 |
| 5G Linear Transformer | 强参照 | GitHub `pollyjuice74/5G-Decoder`；n≤576 的公开结果；我们扩到 n=1,600/4,224 看内存 |
| MMPD / CrossMPT | 参照 | 若代码可得；MMPD 是 Mamba+Tanner，CrossMPT 是 cross-attention 消息传递 |
| BP-6 | **主基线** | Sionna `LDPC5GDecoder`，6 次迭代；生产口径 |
| 经典 min-sum | 成本基线 | 我们的 CPU/Metal 解码器；25–403 µs |
| 纯 MLP（无 H） | 负对照 | 预期短码外失败；只做 1 个点，证明"不能用纯 MLP" |

### 3.4 指标

| 类别 | 指标 |
|---|---|
| 性能 | BLER/BER vs SNR；目标 BLER 1e-2/1e-3 的 **dB 差距（GNN − BP-6）** |
| 成本 | CPU 单线程 p50/p99（batch=1）；Core ML/ANE（若可导出）；参数量；模型大小；峰值内存 |
| 训练 | GPU 小时、样本数、收敛轮数 |
| 泛化 | 跨 SNR（训练范围外 ±1–2 dB）；跨 Z（同模型/ per-Z）；跨码率；跨 LLR 分布 |
| 稳定性 | 多种子；训练/验证 gap；NaN/发散 |

### 3.5 实验矩阵（首轮）

| 维度 | 取值 |
|---|---|
| 码 | BG2 Z=32；BG1 Z=64；BG1 Z=96（仅 G3） |
| 模型 | #8 GNN（T=5/10/20；d=64/128/256）；Cammerer；5G Linear Transformer；BP-6；经典 |
| SNR | 瀑布附近 5–7 个点（由 BP-6 曲线先定） |
| 种子 | 3 个（主结果）；报告均值/最差 |
| 数据 | 1M 训练；100–500 帧错误/点 |

★ 首轮不做 256QAM/OTA/HARQ；先把"AWGN + 母码"这一层判清楚。

---

## 4. 分阶段计划与 pre-registered gates

| 阶段 | 时间 | 做什么 | Gate（不过就停/转向） |
|---|---|---|---|
| **P0 准备** | 2 天 | 拿 #8 全文；提取 T/d/消息函数/训练细节；Sionna + BP-6 曲线；数据生成器；代码骨架 | **G0**：全文/架构 spec 落地；BP-6 曲线可复现 |
| **P1 小码** | 1–2 周 | BG2 Z=32 上实现/训练 #8（或 Cammerer）；BLER vs BP-6；**先测延迟/参数** | **G1**：BLER 1e-2 差距 ≤0.3 dB；CPU p50 ≤500 µs；参数 ≤5 MB；训练 ≤24 GPU·h |
| **P2 中码** | 1 周 | BG1 Z=64；SNR/Z 泛化；加速率匹配 | **G2**：差距 ≤0.3 dB；p50 ≤1 ms；参数 ≤10 MB；跨 SNR ≤0.2 dB |
| **P3 stretch** | 1 周 | BG1 Z=96（N=6,336）；成本外推 | **G3**：差距 ≤0.3 dB；p50 ≤2 ms；参数 ≤20 MB |
| **P4 决策** | 3 天 | 报告；决定是否上 5G NR 长度/集成 | 通过：写"5G NR 长度模型 + Core ML/ANE 集成"计划；不通过：转向 5G Linear Transformer/MMPD 或"预测器+经典" |

★ Gate 是**预注册**的：不因为"再调一版可能更好"而改阈值；任何调整都要在文档里记录理由并重跑。

---

## 5. 成本模型：为什么"时间未知"要先测

### 5.1 理论量级

| 码 | 边数 E | T=10、d=64 的 MAC（约） | 备注 |
|---|---|---|---|
| BG2 Z=32 | 6,304 | 4.0M | 小码，CPU 可跑 |
| BG1 Z=64 | 20,224 | 12.9M | 中码 |
| BG1 Z=96 | 30,336 | 19.4M | 接近 5G NR 小 Z；仍是 O(E)，不是 O(N²) |

- 纯算术不是瓶颈（几十 M MAC）；**瓶颈可能是 op-dispatch/内存**（我们在 BP MIL 上实测 ~0.55 µs/op）。
- GNN 的实现方式决定成本：
  1. **稀疏 gather/scatter**（按边）：算术少，但 op 多、访存散；CPU 可能慢；
  2. **dense per-check 块**（像我们的 BP MIL）：op 少、张量大；ANE 友好但 padding 浪费；
  3. **混合**：按校验分块 + 组内 gather。
- Phase 1 必须同时测 **CPU 单线程**与（若可导出）**Core ML/ANE**；不能只报 GPU 训练时间。

### 5.2 预算

| 阶段 | 延迟预算（p50） | 说明 |
|---|---|---|
| G1 | ≤500 µs | P0 slot 目标；略超可复议，但要记录 |
| G2 | ≤1 ms | 中码；仍高于 slot，但先看趋势 |
| G3 | ≤2 ms | stretch；如果 6k 码已 2 ms，5G NR 长度的 26k 码不乐观 |

★ 如果 GNN 在 BG2 Z=32 就 >1 ms，**直接停**：它不是"更便宜"的路，继续上长码没有意义。

---

## 6. 风险与应对

| 风险 | 影响 | 应对 |
|---|---|---|
| #8 全文拿不到 | 无法精确复现 | Cammerer 同族复现 + 标注"非精确"；联系作者；不改判据 |
| "优于 BP"是对 BP-1/低迭代 | 结论虚高 | **主基线 BP-6**；BP-1 只作对照 |
| GNN 训练不稳定/过拟合 | 结果不可信 | 全零码字、多种子、早停、训练/验证 gap |
| 延迟高（op-dispatch） | 成本不达标 | 先测延迟；稀疏 vs dense 两种实现；G1 不过就停 |
| 跨 Z 需 per-Z 模型 | 模型数/内存翻倍 | 记录 per-Z 成本；若不可接受，考虑 code-agnostic（风险更高） |
| Core ML/ANE 不支持 GNN 算子 | 只能 CPU | 先做 CPU 可行性；ANE 作为加分项，不作为 G1 门槛 |
| depth3 LLR 分布不匹配 | AWGN 过、OTA 不过 | Phase 4 用 OTA 参考库；不提前承诺 |
| 时间/算力 | 拖延 | 小码 + 1 GPU；每阶段硬性 gate；不做 5G NR 长度 until G3 |

---

## 7. 交付物

1. **#8 架构 spec**（T/d/消息函数/训练细节/码型/基线）或"未获取全文"的说明；
2. 代码：数据生成、GNN/基线、训练、BLER/延迟评测（放 `lib/.../depth4/ai_train/` 或 `work_tmp/`，按成熟度）；
3. **BLER 曲线**：GNN vs BP-6 vs 经典 vs 5G Linear Transformer/MMPD；
4. **成本表**：CPU/ANE p50/p99、参数、内存、训练 GPU·h；
5. **Go/No-Go 报告**：逐 gate 的结论与证据；
6. **决策备忘录**：上/不上 5G NR 长度；若上，给出 5G NR 长度 + Core ML/ANE 集成计划；若不上，给出转向方案；
7. 更新 `survey/depth4_pure_feedforward_ldpc_survey.md` 与本计划的状态。

---

## 8. 与 depth4 / P0 的关系

- 本计划是 **P1 研究轨**，不是 P0；**P0 的 attach 仍用经典回退**（D34）。
- 通过 G3 之前，**不做** 5G NR 长度模型、不做 depth4 全模型集成；避免重复 D28–D34 的"先集成再发现太贵"。
- 若 GNN 通过：它就是"code-aware + 稀疏"的 depth4 候选，下一步才是 Core ML/ANE 导出与"一个模型/一次调用"的集成设计；
- 若不通过：转向 5G Linear Transformer/MMPD（仍有公开证据）或"预测器 + 经典 BP"（低风险）；纯前向 (a) 不作为首选。

---

## 9. 参考文献与本地 PDF

| 文献 | URL | 本地 |
|---|---|---|
| **#8** GNN for 5G/6G LDPC, IEEE 11460731 | https://ieeexplore.ieee.org/document/11460731 | ❌ 付费墙；Phase 0 需获取全文 |
| Cammerer et al., GNN for Channel Decoding, 2022 | https://arxiv.org/abs/2207.14742 | `Graph_Neural_Networks_for_Channel_Decoding_Cammerer_et_al_2022_arXiv.pdf` |
| 5G LDPC Linear Transformer, 2025 | https://arxiv.org/abs/2501.14102 | `5G_LDPC_Linear_Transformer_for_Channel_Decoding_Hernandez_Pinero_2025_arXiv.pdf` |
| MMPD, 2026 | https://arxiv.org/abs/2605.10681 | `Scalable_Mamba_Based_Message_Passing_Neural_Decoder_Gusev_et_al_2026_arXiv.pdf` |
| ECCT, 2022 | https://arxiv.org/abs/2203.14966 | `Error_Correction_Code_Transformer_Choukroun_Wolf_2022_NeurIPS.pdf` |
| CrossMPT, 2024 | https://arxiv.org/abs/2405.01033 | `CrossMPT_Cross_attention_Message_Passing_Transformer_Park_et_al_2024_arXiv.pdf` |
| Sionna, 2022 | https://arxiv.org/abs/2203.11854 | `Sionna_2022_Open-Source_Library_for_Physical_Layer_Research.pdf` |

★ 5G Linear Transformer 代码：https://github.com/pollyjuice74/5G-Decoder。

---

## 10. 变更记录

| 版本 | 日期 | 变更 |
|---|---|---|
| v1.0 | 2026-12-11 | 首版：以 #8 为首选，BG2 Z=32/BG1 Z=64/BG1 Z=96 三阶段，BP-6 主基线，G1–G3 预注册 gate |
