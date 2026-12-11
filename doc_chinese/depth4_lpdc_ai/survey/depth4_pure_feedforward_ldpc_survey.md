# 纯前向 / 无 BP 的 LDPC 解码：公开文献补充调研（v1.0）

> 独立于 `depth4_lpdc_ai_neural_ldpc_decoding_survey.md` 的补充调研：只回答一个问题——
> **"不用 BP、纯前向推理"的 LDPC 解码器，在 5G NR 码长（N≈6k–26k）上有没有可靠的成功证据？**
> 检索日期：2026-12-10；检索范围：arXiv、NeurIPS、IEEE Xplore、Elsevier、HAL、JICCE；PDF 已下载到
> `doc_chinese/depth4_lpdc_ai/ref_paper/`（见 §7）。
>
> ★ 本调研的"成功"判据很严：**在 5G NR 码长上匹配生产 BP（≥6 次迭代）的 BLER，且推理成本可接受**。
> 只超过 **1 次 BP**、或只在 N≤1,000 上有效，都不算回答我们的问题。

---

## 0. 结论先行

1. **纯 MLP / 全码本模型**只能学到 **~20 bit** 的码；5G NR 的 N≈6k–26k 远超这个范围（[Model-Free BICM 2026] 的综述段）。
2. **能扩展到约 1,000 bit 的神经解码器，全部保留码结构或消息传递**：ECCT（PCM 掩码 self-attention）、
   CrossMPT（masked cross-attention 消息传递）、MMPD（Tanner 图 + Mamba）、GNN（Tanner 图）、ECCM（Mamba+Transformer）。
   **没有一篇是"无码结构、纯前向"的 5G NR 解码器。**
3. **最接近 5G NR 的 5G LDPC Linear Transformer**（arXiv 2501.14102）只测到 **n≤576**，且**只超过 1 次 BP**；
   作者明确说更大的 PCM 因 GPU 内存无法测试。这不是生产 BP（6+ 次）的替代证据。
4. **长码上注意力类解码器仍可能不如 BP-5**：MMPD 论文指出 ECCT/CrossMPT 在 (384,320)/(529,440) 上远低于 BP-5；
   MMPD 自己也只是"接近 BP-50"，而且它仍是消息传递。
5. **成本**：这些论文报 GPU 复杂度/内存，不报手机/ANE 延迟；O(N²) 注意力在 N=6k 不可行；O(N) 线性注意力可行，
   但模型/训练/数据仍大；**没有任何一篇给出"手机上 ~100 µs 纯前向 5G NR LDPC"的证据**。

---

## 1. 术语与判据

| 术语 | 含义 |
|---|---|
| **model-based** | 展开/增强 BP 或 MS，保留 Tanner 图与迭代（Nachmani、Lugosch、NOMS 等） |
| **model-free** | 用任意网络直接学解码；可再分 **code-agnostic**（不用 H）与 **code-aware**（用 H 作掩码/图） |
| **pure feed-forward** | 没有 BP 迭代、没有消息传递；一次（或固定 L 层）前向出结果 |
| **code-aware** | 把 PCM 的稀疏结构作为掩码/图/注意力偏置，而不是让网络从数据里猜码 |
| **long code** | 本文指 N≥1,000；5G NR 的 N≈6,336（BG1 Z=96）到 26,112（BG1 Z=384） |

★ 关键区分：**"没有 BP"不等于"没有结构"**。ECCT/CrossMPT/MMPD 都不是 BP，但都用了 H 或 Tanner 图；
它们不是"纯 MLP"，也不是"一次前向"（CrossMPT/MMPD 都有 N 层迭代）。

---

## 2. 文献清单

| # | 工作（本地 PDF） | 架构 | 码型 / 码长 | 对比基线 | 论文声称 | 局限（我们的读法） |
|---|---|---|---|---|---|---|
| 1 | **ECCT** `Error_Correction_Code_Transformer_Choukroun_Wolf_2022_NeurIPS.pdf` | PCM 掩码 self-attention（O(N²)） | 短码为主；LDPC(96,48) 示例；声称 arbitrary block lengths | 已有神经解码器 | 大幅优于已有神经解码器；用 PCM 掩码注入码结构 | 注意力内存 O(N²)；实际测试码长短；不是纯前向、不是 5G NR 长度 |
| 2 | **CrossMPT** `CrossMPT_Cross_attention_Message_Passing_Transformer_Park_et_al_2024_arXiv.pdf` | 幅度/校验子双流 + masked cross-attention，**迭代消息传递** | LDPC（MacKay/CCSDS）等 | BP-50（部分 BP-100） | 部分 LDPC 上优于 BP-100；比 ECCT 省内存/时间 | 仍是消息传递；长码上后续工作（MMPD）指出其不如 BP-5；码长 ≤~1k |
| 3 | **MMPD** `Scalable_Mamba_Based_Message_Passing_Neural_Decoder_Gusev_et_al_2026_arXiv.pdf` | Mamba + Tanner 图边聚合，**无注意力但仍是消息传递** | (1056,880) LDPC | BP-50、CrossMPT、ECCT | 比 CrossMPT 好 0.45 dB；内存少 1.5×；接近 BP-50 | 仍是消息传递；码长 1,056，远低于 5G NR；不是纯前向 |
| 4 | **5G LDPC Linear Transformer** `5G_LDPC_Linear_Transformer_for_Channel_Decoding_Hernandez_Pinero_2025_arXiv.pdf` | PCM 掩码 + 线性注意力（O(N)） | **5G NR LDPC**：n=20–150、(100,186)、(192,448)、(256,576) | **1 次 BP** | 匹配常规 Transformer；**超过 1 次 BP**；时间有竞争力 | **只到 n≤576**；只跟 1 次 BP 比，不是生产 6 次；更大 PCM 因 GPU 内存未测；训练 ~6 h/PCM |
| 5 | **ECCM** `Hybrid_Mamba_Transformer_Decoder_for_Error_Correcting_Codes_Cohen_Nachmani_2025_arXiv.pdf` | Mamba + Transformer 混合 | BCH/LDPC/Polar/MacKay | BP、AR BP、ECCT、AECCT、CrossMPT | 在长码上优于 ECCT/CrossMPT | 仍是码结构/迭代；不是纯前向；码长仍有限 |
| 6 | **TransCoder** `TransCoder_A_Transformer_Based_Neural_Enhancement_Framework_for_Channel_Codes_Kurmukova_Gunduz_2025_arXiv.pdf` | block-attention 增强，**不替代**经典解码器 | LDPC/BCH/Polar/Turbo | 经典解码器、AECCT、CrossMPT | 提升现有 ECC 的 BLER | 不是独立解码器；依赖经典解码器；不是纯前向 |
| 7 | **Model-Free BICM**（IEEE 11790352，未下载） | SBND；MLP/RNN/transformer | 短码 + BICM | 经典/神经 | 短码上有效；给出延迟对比 | 综述段明确：MLP 全码本只到 **~20 bit**；不是 5G NR 长度 |
| 8 | **GNN for 5G/6G LDPC**（IEEE 11460731，本地 PDF） | GNN + MLP/GRU/LSTM 消息传递 | 5G NR LDPC | BP/MS | 声称在 5G NR LDPC 上优于 BP | 仍是图消息传递；不是纯前向；成本/码长细节需看全文 |
| 9 | **5G-NR 卷积 LDPC**（Elsevier 2025，未下载） | 卷积/神经 BP，绑定 Tanner 图 | 5G-NR PB-QC LDPC，Nakagami-m | BP | 衰落信道下更稳 | 仍是 BP 类/图结构；不是纯前向 |
| 10 | **博士论文** `Contribution_to_Neural_Decoding_of_Linear_Block_Codes_Ahmad_2025_PhD_Thesis.pdf` | 校验子神经解码 + BP 增强 | 线性分组码 | BP | 系统综述 SBND/MRBP | 主要在短/中码；不是 5G NR 纯前向 |
| 11 | **JICCE GNN** `Intelligent_LDPC_Decoding_Using_Graph_Neural_Networks_for_Beyond_5G_2025_JICCE.pdf` | GNN 消息传递 | LDPC（B5G） | BP | 大 SNR 范围更好 | 仍是图消息传递；不是纯前向 |
| 12 | **Lacuna 综述**（web，无 PDF） | — | 5G 数千比特 | — | 指出 one-hot/全码本的指数墙；趋势是"结构感知"（线性注意力/Mamba/展开/增强） | 不是论文；作为领域判断的旁证 |

---

## 3. 可靠结论

1. **纯 MLP/全码本只适合极短码**：~20 bit（Model-Free BICM 的综述段）；ECCT/Transformer 也只到几百 bit。
   5G NR 的 N≈6k–26k 不在这个范围。
2. **可扩展的神经解码器全部是 code-aware 和/或 iterative**：ECCT（PCM 掩码）、CrossMPT（cross-attention 消息传递）、
   MMPD（Tanner 图 + Mamba）、GNN（Tanner 图）、ECCM（Mamba+Transformer）。**没有"纯前向、无结构"的 5G NR 成功案例。**
3. **注意力 O(N²) 是长码的硬墙**；线性注意力/Mamba 把复杂度降到 O(N)，但**已展示的码长仍 ≤~1,056**：
   5G Linear Transformer ≤576，MMPD 1,056。距 5G NR 的 6k–26k 还有 6–25×。
4. **长码上注意力类解码器可能不如 BP-5**：MMPD 论文明确说 ECCT/CrossMPT 在 (384,320)/(529,440) 上远低于 BP-5；
   MMPD 自己"接近 BP-50"，但仍是消息传递。**"超过 1 次 BP"不是生产级证据**。
5. **5G LDPC Linear Transformer 是最接近我们问题的公开工作**，但它的结论只到 n≤576 + 1 次 BP；
   作者说更大 PCM 因 GPU 内存无法测试。它**不能**支持"纯前向 5G NR 解码器已可行"的判断。
6. **成本证据缺失**：论文报 GPU 训练/推理复杂度，不报手机/ANE 延迟；O(N²) 在 N=6k 不可行；
   O(N) 线性注意力可行但模型/训练/数据大；**没有一篇给出手机 ~100 µs 的纯前向 5G NR LDPC**。
7. **领域趋势是"结构 + 线性时间"**：Lacuna 综述把方向总结为线性注意力/Mamba、TransCoder 式增强、深度展开、课程学习；
   不是黑盒 MLP。

---

## 4. 对 depth4 的启示

| 选项 | 文献支持 | 成本/风险 | 判断 |
|---|---|---|---|
| **纯前向 (a)**（无 H、无 BP、MLP/CNN） | 无 5G NR 长度证据；仅短码 | 模型/数据/训练大；延迟可能低但未证 | **高风险研究赌注**，不宜作为降本/接入方案 |
| **码结构 + 线性时间**（PCM 掩码 + 线性注意力/Mamba） | 5G Linear Transformer/MMPD/ECCM 有初步证据，但码长 ≤1k | 仍是多层/迭代；模型/训练大；无手机数据 | **唯一有公开证据的"前向化"方向**；需先小码验证 |
| **预测器 + 经典 BP**（方案 3） | 无需学码；经典 BP 可靠 | 模型小；价值待证 | 低风险、低成本；P1 先验证 KO 转化 |
| **经典回退** | 生产可用 | 25 µs 级 | 当前"手机接入"最稳 |

★ 关键判断：**"纯前向"并不自动等于"更便宜"**。它的延迟可能因"大 matmul、少 op"而更低（ANE 友好），
但模型大小/训练数据/精度风险更高；文献里没有 5G NR 长度的证据。**不能拿"1 次 BP 的 Transformer"当生产 BP 的替代。**

---

## 5. 如果要做，最小可行实验

1. **码**：BG2 Z=32（N=1,600，K=320）或 BG1 Z=64（N=4,224，K=1,408）；
2. **架构**：先复现 **5G LDPC Linear Transformer**（PCM 掩码 + 线性注意力）或 **MMPD**（Tanner 图 + Mamba），
   不做纯 MLP（文献已证明短码以外不可行）；
3. **基线**：BP-5/BP-6（生产级）与经典 min-sum，不只用 1 次 BP；
4. **指标**：瀑布点 BLER、参数/模型大小、CPU/ANE 延迟、训练数据量；
5. **kill 判据**：小码都打不过 BP-5/6 ⇒ 5G NR 长度更不可能，停止；小码可行 ⇒ 再评估 per-Z 模型与训练成本；
6. **工具**：Sionna（5G Linear Transformer 用 Sionna 复现）；数据用现有 LLR/码字语料。

★ **详细计划（以文献 #8 的 5G/6G GNN 为首选候选）**：
见 `../depth4_feedforward_ldpc_feasibility_plan.md`（v1.0, 2026-12-11）。
它把本节的建议展开为 BG2 Z=32 → BG1 Z=64 → BG1 Z=96 三阶段、BP-6 主基线、G1–G3 预注册 gate，
并明确"#8 不是纯前向，而是 code-aware + O(T·E·d) 的消息传递；先测时间成本"。

---

## 6. 与现有 survey 的关系

- 既有 `depth4_lpdc_ai_neural_ldpc_decoding_survey.md`（v1.2）回答"方法家族 × schedule × 码长"的全局问题；
- 本文件是**补充**：只聚焦"纯前向/无 BP/长码可扩展性"，并给出新增文献与本地 PDF；
- 两份文件不重复：既有 survey 的 §5 仍以 BP 展开/NOMS 为主线；本文件把"纯前向"作为独立问题审查。

---

## 7. 参考文献与本地 PDF

| 文献 | URL | 本地 PDF |
|---|---|---|
| ECCT, Choukroun & Wolf, NeurIPS 2022 | https://proceedings.neurips.cc/paper_files/paper/2022/hash/fcd3909db30887ce1da519c4468db668-Abstract-Conference.html | `Error_Correction_Code_Transformer_Choukroun_Wolf_2022_NeurIPS.pdf`（2 页短版；旧文件 `Choukroun_2022_Error_Correction_Code_Transformer.pdf` 同内容） |
| CrossMPT, Park et al., 2024 | https://arxiv.org/abs/2405.01033 | `CrossMPT_Cross_attention_Message_Passing_Transformer_Park_et_al_2024_arXiv.pdf`（旧文件 `CrossMPT_Cross_attention_Message-Passing_Transformer.pdf` 同内容） |
| MMPD, Gusev et al., 2026 | https://arxiv.org/abs/2605.10681 | `Scalable_Mamba_Based_Message_Passing_Neural_Decoder_Gusev_et_al_2026_arXiv.pdf` |
| 5G LDPC Linear Transformer, Hernandez & Pinero, 2025 | https://arxiv.org/abs/2501.14102 | `5G_LDPC_Linear_Transformer_for_Channel_Decoding_Hernandez_Pinero_2025_arXiv.pdf` |
| ECCM, Cohen & Nachmani, 2025 | https://arxiv.org/abs/2505.17834 | `Hybrid_Mamba_Transformer_Decoder_for_Error_Correcting_Codes_Cohen_Nachmani_2025_arXiv.pdf` |
| TransCoder, Kurmukova & Gündüz, 2025 | https://arxiv.org/abs/2511.22539 | `TransCoder_A_Transformer_Based_Neural_Enhancement_Framework_for_Channel_Codes_Kurmukova_Gunduz_2025_arXiv.pdf` |
| Model-Free Neural Decoding for BICM, 2026 | https://ieeexplore.ieee.org/document/11790352 | 未下载（IEEE 付费墙）；仅 URL |
| GNN Approaches to LDPC in 5G/6G, 2026 | https://ieeexplore.ieee.org/document/11460731 | `Graph_Neural_Network_Approaches_to_LDPC_Decoding_in_5G_6G_Communications_2026_IEEE.pdf` |
| Efficient convolutional LDPC for 5G-NR, 2025 | https://www.sciencedirect.com/science/article/abs/pii/S1874490725003556 | 未下载（Elsevier 付费墙）；仅 URL |
| PhD thesis, Ahmad, 2025 | https://theses.hal.science/tel-05422608v1/file/2025IMTA0515_Ismail_Ahmad.pdf | `Contribution_to_Neural_Decoding_of_Linear_Block_Codes_Ahmad_2025_PhD_Thesis.pdf` |
| JICCE GNN, 2025 | https://www.jicce.org/journal/download_pdf.php?doi=10.56977/jicce.2025.23.4.227 | `Intelligent_LDPC_Decoding_Using_Graph_Neural_Networks_for_Beyond_5G_2025_JICCE.pdf` |
| Cammerer et al., GNN for Channel Decoding, 2022 | https://arxiv.org/abs/2207.14742 | `Graph_Neural_Networks_for_Channel_Decoding_Cammerer_et_al_2022_arXiv.pdf` |
| Lacuna 综述, 2026 | https://lacuna.tiptreesystems.com/direction/scaling-neural-decoders-for-long-block-length-codes/rdr_653f051831c245d4a4ec0b8032c44776 | 无 PDF（web） |

★ **付费墙说明**：Model-Free BICM、GNN 5G/6G、5G-NR 卷积三篇只有 URL，未下载 PDF；本调研只用了它们的摘要/公开片段，
结论已标注"论文声称/我们的读法"。若需要全文，请在机构网络/VPN 下补下。

---

## 8. 变更记录

| 版本 | 日期 | 变更 |
|---|---|---|
| v1.0 | 2026-12-10 | 首版：新增 6 篇 PDF（MMPD/5G Linear Transformer/ECCM/TransCoder/博士论文/JICCE）；ECCT/CrossMPT 按新命名补了副本；
给出"纯前向在 5G NR 长度无可靠证据"的结论与小码实验建议 |
