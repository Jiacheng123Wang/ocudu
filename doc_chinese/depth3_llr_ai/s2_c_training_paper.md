# Training the depth-3 neural receiver: recipes **S2** and **C**

**A specification, the training protocol, and the measured delivery of two 0.24 M-parameter PUSCH receivers**

版本 v1.0 · 2026-12-14 · OCUDU depth-3 LLR-AI 工作流（第二代）
代码基线：`lib/phy/upper/ai_signal_processors/depth3/ai_train/train_depth3.py` @ `9ef8dac2d5`
（引入 `--se-squeeze alloc2` 的提交）· Keras 3 / TensorFlow 2.21 · 导出为 Core ML fp16（ANE）

---

## Abstract

We specify and host two training recipes for the **depth-3 neural receiver**, a fully convolutional
network that takes the 5G NR PUSCH resource grid and returns per-bit LLRs plus a post-equalization
noise estimate. Both recipes share an 18-block, 32-channel trunk with dense 3×3 convolutions and a
dense cross-block connection that exposes the entry plane; the only difference is whether a
squeeze-and-excitation (SE) channel gate is attached to every block. Recipe **C** has no gate and
243,337 parameters; recipe **S2** adds one gate per block with the *allocation-masked* squeeze and
248,593 parameters (+2.2 %). On the 164,346-reception `s2w2v6` corpus, trained for 120 epochs
(80 at 10⁻³, then a cosine to 10⁻⁴), the measured delivered bits on the 5,000-unit ruler are
**11,958,600 (+3.40 %)** for C and **11,984,584 (+3.62 %)** for its gated sibling S; a second seed of
S reproduces it within **0.04 pp** (11,980,400, +3.59 %). S2 — the gate with the *correct* squeeze
statistic — has been implemented and not yet measured; we quantify why the distinction matters: the
historical squeeze statistic moves by **36 %** when the band is cropped to the allocation, the new one
by **0 %**. We document the full protocol (optimizer, schedule, threshold-weighted loss, no per-epoch
validation, four-epoch tail weight averaging, export and calibration) so that a run can be reproduced
from the command line alone.

**Keywords**: neural receiver, LLR estimation, squeeze-and-excitation, weight averaging, PUSCH,
O-RAN, signed delivery bits.

## 摘要

本文给出 depth-3 神经接收机（输入 PUSCH 资源栅格，输出逐比特 LLR 与后均衡噪声）的两套训练配方：
**C**（18 块、c32 主干的稠密 3×3 全卷积网络，含暴露 entry 平面的稠密跨块连接，243 337 参数）与
**S2**（在 C 上为每块加一个 squeeze-and-excitation 通道门控，且 squeeze 按**输入平面的分配掩码**
加权，248 593 参数）。在 164 346 样本的 `s2w2v6` 语料上按 120 轮（前 80 轮 10⁻³ 恒定，后 40 轮余弦
降至 10⁻⁴）训练，5 000 单元尺子上的交付比特为 **C：11 958 600（+3.40%）**、**S：11 984 584（+3.62%）**，
换种子复跑为 **11 980 400（+3.59%，差 0.04 pp）**。S2 已实现但**尚未测量**。旧 squeeze 统计量在裁剪
到分配区时变化 **36%**，新的为 **0%**——这正是 S2 存在的理由。

---

## 1. 引言

近年的工作把物理层的信道估计、均衡与解调合并成一个神经网络，直接输出供 LDPC 译码器使用的对数
似然比（LLR）——"神经接收机"。本文不提出新的网络结构，而是把本工作流**当前实际在用的**两条配方
（C 与 S2）写清楚，并给出**可复现的训练协议与实测结果**，原因有三：

1. **配方本身是结论的一部分**。同一架构在不同优化日程下可以差出十分之几点；只报告"模型"而不报告
   "怎么训"是这一领域常见的不可复现来源。
2. **开关的语义比开关的名字重要**。本工作流曾因可选开关被静默忽略（`--dense-blocks`、`--se`、`--no-residual`
   都发生过）而产出"看起来正常、实际是另一个架构"的权重；S2 的引入本身就是对这一类问题的一次修正。
3. **度量按"交付比特"而不是验证损失**。本文的验收口径是一个 5 000 单元的**真实捕获回放**尺子：模型
   替换经典链的估计/均衡/解调，LDPC 用同一套 generic 译码器，判据是 CRC 通过的 TB 所交付的比特数。

本文的贡献：

- 把 **C** 与 **S2** 两套配方写成**可直接复制的超参数表 + 命令行**（§3、§4、附录 A）；
- 报告 **C** 与 **S** 在 120 轮预算下的实测结果、**种子重复性**（0.04 pp）以及 40 轮预算下的对照（§6）；
- 给出 **S2 的动机的定量证据**：分配掩码 squeeze 与"学到通道 squeeze"在桶裁剪下的 36% vs 0%（§6.3）；
- 明确 **S2 尚无实测**，并列出下一步的测量与统计计划（§8）。

---

## 2. 设定：契约、输入平面与度量

### 2.1 depth-3 接收机在链路中的位置

网络是 PUSCH 接收链上的一个 arm：在 `ul_chain_replay` 里以 `--pusch_receiver_backend ai` 替换经典
的估计器、均衡器与解调器，输出交给同一个 LDPC 译码器（`generic`）。契约（"the contract"）规定：

| 项 | 约定 |
|---|---|
| 输入 | 一个 slot 的资源栅格平面（612 子载波）|
| 主输出 `llr` | 每个资源元素上的逐比特 LLR（加扰域），正值表示比特 0；`--modcond` 时为每个符号 **8** 个值（`COND_STRIDE`），四个调制共用一张图 |
| 辅助输出 `post_eq_noise` | 每个符号一个后均衡噪声估计（部署包携带）|
| 可选输出 `ch_est`、`dmrs_noise` | 研究期使用；训练用 `--no-reporting-heads` 时**不构建** |

> "depth-3" 是本工作流**第二代** arm 的名字（第一代见 `llr_ai_detection/`）；不是"三层网络"。

### 2.2 输入平面：folded 与 spatial

数据文件（`X.npy`，`(N, 612, 64)`）保存的是**旧契约**的"折叠"平面：14 个符号折进通道轴，因此 3×3
卷积只能混频率。**现行契约**是空间平面：每个符号一个空间切片，`respaciate()` 把折叠平面重排成
`(612, 14, 12)`，`--modcond` 再在末尾追加 4 个 Qm one-hot，得到 **16** 通道输入：

```
输入 x  : (batch, 612, 14, 16)      # 12 平面通道 + 4 个调制 one-hot
输出    : llr (batch, 612, 112)     # 14 符号 × 8 值
          post_eq_noise (batch, 612, 14)
```

重排是**纯置换**，契约内的字段全部保留；`respaciate` 与网格路径 `pack_input_spatial` 在 `--selfcheck`
中逐位互检（`depth3.py`）。训练时 `--layout spatial --in-channels 12`，由 `main()` 追加 4 个条件通道。

### 2.3 度量：交付比特与 5 000 单元尺子

- **尺子**：`ruler_s2_amc_5000_units.txt`（5 000 个真实捕获单元，`s2_amc` 语料）。每个单元给出一个
  CRC 结果与成功的比特数；**交付比特** = 所有 CRC 通过单元的比特数之和。
- **基线**：同一条链的经典接收机，**11 565 432 bit / 4 105 个 OK 单元**（`runs/ruler_cpu_current.csv`）。
- **协议**：模型包（Core ML fp16，ANE）在 203（M2）上**串行**回放；同一把尺子、同一台机器；每个包先经
  `calibrate_depth3.py` 标定（`s_llr`、`a_noise`、`b_noise` 三个量），再 `coremlcompiler` 编译。
- **判据**：交付比特；本文的百分比都是相对 CPU 基线的相对增益。

---

## 3. 模型

### 3.1 公共主干：**Ce**

两个配方共享同一主干（名 **Ce** = 18 块 dense 主干 + 暴露 entry 平面的稠密跨块连接）：

```
x (612,14,16)
 │  entry_1x1: Conv2D(c_hid=32, 1) + ReLU
 ▼
y_entry ──────────────────────────────────────────────┐   (入口平面，供每块重新看见)
 │                                                    │
 │  for i in 0..17:                                   │
 │    h = Conv2D(32, 3x3, dilation=d_i)               │   d_i ∈ (1,2,4,8) 循环
 │    h = ReLU(h)                                     │
 │    h = FoldedScaleConv(32, 1x1, gain≈0.03)         │   LayerScale 折进卷积
 │    h = ReLU(h)                                     │
 │    [S2] h = ChannelGate(h, SE(h))                  │   ← 仅 S2：每块一个门控
 │    y = FoldedScaleConv(32, 1x1, gain=1.0)(         │   稠密跨块连接
 │            concat[y, h, (最近块…), y_entry])       │   输出仍为 32 通道
 │                                                    │
 ▼                                                    │
heads: llr (Conv2D 8 → tanh, Reshape 612×112)         │
       post_eq_noise (Conv2D 1 → tanh, Reshape 612×14)│
```

- **稠密跨块连接**（Lever C）：把残差"相加"换成 `[当前状态, 本块输出, 入口平面] → 1×1 压回 32 通道`；
  投影增益为 **1.0**（残差的 0.03 会让状态在 18 块内衰减到零）。
- 默认 `--dense-skip-depth 1`：可见集合只有状态、本块输出与入口平面；深度 > 1 会把最近 K−1 个块输出也
  拼进来（本工作流尚未用）。
- **SE 的位置**（仅 S2）：块输出 `h` 上，**在稠密连接之前**；门控乘的是 `h`。

### 3.2 通道门控（**Lever B**）与 S2 的**平面掩码 squeeze**

对每块：

$$\text{squeeze: } s = \frac{\sum_{t,f} M_{t,f}\, h_{t,f}}{\sum_{t,f} M_{t,f}} \in \mathbb{R}^{32},
\qquad
\text{excite: } g = \sigma\!\big(W_2\,\mathrm{ReLU}(W_1 s)\big) \in (0,1)^{32},
\qquad
h \leftarrow g \odot h .$$

其中 $W_1 \in \mathbb{R}^{4\times 32}$、$W_2 \in \mathbb{R}^{32\times 4}$（`--se-ratio 8`），每块 **292**
个参数（$132 + 160$）。

**S2 的关键点**：$M$ 是**输入平面自带的分配掩码**（`SP_ALLOCATION`，0/1，来自数据集；折叠加掩码）。折
叠/裁剪不改变 $M$ 在分配区内的值，因此**同一个分配在 612 全带和 108 桶里给出同一个 $s$**。

**历史变体 S（`--se-squeeze alloc`）**：`MaskedGlobalAverage` 读的是**它拿到的那个张量**的第 3 通道；在
主干里那个张量是 32 通道的块特征，所以"掩码"是一个**学到通道**（ReLU 后非负、全带非零），而不是分配
掩码。它等价于一个**学到的位置注意力**，不是分配平均；桶裁剪会改变它（§6.3）。

两者在参数数上**完全相同**（门控层无权重差异），所以 S→S2 是"只改统计量"的单变量改动。

### 3.3 输出头与训练目标

- **`llr`**：`Conv2D(head_qm)` + `tanh`（±1 界）→ `Reshape(612, 14·head_qm)`。训练时头的输出按样本乘上
  `scale`（`D3.RANGE_LIMIT_FLOAT`：QPSK 24、16/64/256QAM 20）得到契约量纲的 LLR；目标是对**加扰后的
  编码比特**的逐比特 BCE（标签 $1-b$，正值 LLR 表示比特 0），只在数据自带的逐比特有效掩码上归一
  （§4.2.1）。
- **`post_eq_noise`**：`Conv2D(1)` + `tanh`，目标是**均衡后**噪声方差 $\sigma^2/\lvert h\rvert^2$ 的逐
  RE $\log_{10}$ 形状（与经典链零迫上报的 SINR 同形），权重 **0.01**；窗口外的目标**剔除而非截断**
  （`depth3_loss.noise_shape_target`；计算、数据来源与“伪目标”性质见 §4.2.2）。
- 本配方 `--no-reporting-heads`：不构建 `ch_est` 与 `dmrs_noise`，训练目标只有上述两项。

$$\mathcal{L} = \underbrace{\mathrm{BCE}_{\text{bits}}(\hat z, y)}_{\text{逐比特，按掩码归一}}
+ 0.01 \cdot \underbrace{\mathrm{MSE}_{w}(\hat{u}, u)}_{\text{均衡后噪声，log}_{10}\text{ 域}}$$

两项的完整定义、数据来源与已知局限见 §4.2。

### 3.4 参数量（`--modulation QPSK --modcond --no-reporting-heads`）

| 配方 | 头 | 主干 | 参数 | 相对 C |
|---|---|---|---|---|
| **C** | llr + noise | Ce（18 块 × 32 通道）| **243 337** | — |
| **S**（历史）| 同上 + SE(`alloc`) | Ce + 18 × 292 | **248 593** | +5 256（+2.2%）|
| **S2** | 同上 + SE(`alloc2`) | Ce + 18 × 292 | **248 593** | +5 256（+2.2%）|
| mS（容量对照）| 同上 + SE(`alloc`) | c24 / 12 块 | **94 569** | −61% |

---

## 4. 训练配方

### 4.1 优化器与日程

| 项 | 取值 |
|---|---|
| 优化器 | Adam，无权重衰减、无 warmup（`tf.keras.optimizers.Adam(lr)`）|
| 学习率 | **10⁻³** |
| 轮数 / 日程 | **120** 轮：**e1–e80 恒定 10⁻³，e81–e120 余弦降到 10⁻⁴**（`--lr-decay cosine --lr-min 1e-4 --lr-decay-from 81`）|
| 每步更新 | **每个 batch 一次**（batch 16；v6 每轮 10 272 步，v8 每轮 11 244 步）|
| LR 赋值 | **每轮一次**，由 **epoch 号**算出（续训自动接上位置）|
| batch / 种子 | 16 / **20261105**（复跑用 20261211）|
| 残差初值 | `--scale-init 0.03`（LayerScale 的 softplus 增益初值）|

### 4.2 损失：逐比特 BCE 与均衡后噪声

总损失只有两项（`--no-reporting-heads`）：

$$\mathcal{L} = \mathcal{L}_{\text{BCE}} + 0.01\,\mathcal{L}_{\text{noise}},
\qquad (\texttt{--w-llr}\;1.0,\ \texttt{--w-noise}\;0.01)$$

两项都只在有效位置上归一：未分配的 RE、DM-RS 与被 UCI 打孔的 RE、该调制宽度之外的通道、噪声窗口之外的
目标，其权重为 0（掩码来自数据），不产生梯度。

#### 4.2.1 主项：逐比特 BCE

**(a) 头的输出 → LLR。** `llr_flat` 是 `tanh` 的输出（(−1,1)）；`head_llr()` 把它 reshape 成
`(batch, 612, 112)` 后**乘上逐样本的 `scale`**：

$$\text{scale}=\texttt{D3.RANGE\_LIMIT\_FLOAT}[\text{modulation}]
=\begin{cases}24 & \text{QPSK}\\ 20 & \text{16QAM, 64QAM, 256QAM}\end{cases}$$

乘完的 $z$ 就是送进 BCE 的 LLR（契约量纲：QPSK ±24、其余 ±20）。`--llr-linear`（本配方不用）用
`clip(±scale)` 代替 `tanh` 的界。

**(b) 标签与掩码。** 标签 $y=1-b$，$b$ 是**加扰后**的编码比特（来自 CRC-OK TB 的重新编码），正值
LLR 表示比特 0。`llr_weights` 标出有效位置：已分配的数据 RE × 该调制承载比特的通道（条件化布局为每
符号 `symbol*8+bit`，`bit<Qm`）。**比特标签是精确的**（不是软判决，也不是另一套来源）。

**(c) 逐比特 BCE。** 训练调用
`tf.nn.sigmoid_cross_entropy_with_logits(labels=1-b, logits=z)`，数值稳定形式

$$\ell(z,y)=\max(z,0)-z\,y+\log\!\big(1+e^{-|z|}\big),\qquad
\frac{\partial \ell}{\partial z}=\sigma(z)-y .$$

`depth3_loss.bce_loss` 是同一式的 numpy 参考实现，`--selfcheck` 让两者互检。

**(d) 逐样本加权（仅训练）。** 训练掩码 $m=\texttt{llr\_weights}\times w_{\text{snr}}$，其中

$$w_i = 1+\lambda\exp\!\Big(-\Big(\frac{\mathrm{SNR}_i-\theta_{\mathrm{Qm}}}{\sigma}\Big)^2\Big),
\qquad \lambda=2,\ \sigma=3\ \mathrm{dB},$$

$\theta$ 是每种调制**实测**的 50% BLER 门限（QPSK −3.16、16QAM 6.61、64QAM 13.38、256QAM 20.91 dB，
`THR_QM`）。理由：交付比特由译码门限附近的那一小撮接收决定，全局平均会把它稀释掉。**验证/监控损失始终
不加权**（保证与历史 run 可比）；`--width-weight` 是同一路的第二根轴（本配方 0）。

**(e) 归约：`--loss-norm bits`。** 本配方取全 batch 有效比特的加权平均

$$\mathcal{L}_{\text{BCE}}=\frac{\sum_e \ell_e\,m_e}{\sum_e m_e}.$$

所以样本的拉力正比于它的有效比特数（51 PRB 的 256QAM 约为 2 PRB 的 25 倍）；v6 语料按比特加权后的四种
调制份额是 **QPSK 10.2% / 16QAM 17.6% / 64QAM 31.1% / 256QAM 41.1%**。其它 norm 只改“逐样本怎么
算权重”，不改逐比特 BCE：`sample`（每接收一票）、`sqrt`（√比特数）、`re`（每 RE 一票：stride-8 的 8 个
比特折成一次判决，去掉 Qm 的 4× 偏差）。

**(f) 日志里的 `train`/`val`。** `history` 的 `train`/`val` 是该 epoch 各 batch 总损失 $\mathcal{L}$
（含 0.01 权的噪声项）的平均，**不是** BER，也不是交付比特数。

#### 4.2.2 辅助项：`post_eq_noise`

**(a) 目标。** 目标不是热噪声方差 $\sigma^2$，而是**均衡后**噪声方差（零迫形式）的逐 RE 形状：

$$v=\frac{\sigma^2}{\lvert h\rvert^2},\qquad
u=\frac{\log_{10}v+1}{4}\in(-1,1)
\quad(\text{中心 }-1,\ 4\text{ decades},\ \text{窗口 }10^{-5}\ldots10^{3})$$

窗口外的条目**剔除而非截断**（`noise_shape_target` 返回 `valid` 掩码）。与经典链一致：
`equalize_zf_1xn.h` 在单端口、单位标度下计算的正是 $\sigma^2/\lvert h\rvert^2$，所以这个量与链路
上报的 SINR 可比。

**(b) 目标从哪来。** 训练时由样本里的两个字段解析算出（`Batches.sample` 内）：

```python
noise_target = noise_shape_target(sigma2_over_r2 / |H|**2)
```

- `sigma2_over_r2`：**每个接收一个标量**，AWGN 方差（按参考幅度 $r$ 归一）；
- `H`：**每个 RE 一个信道**（已除以 $r$，存 fp16），来自 `build_depth3_dataset.py`：
  - **合成样本**（`--source synthetic`，按设计只进训练）：信道已知，噪声按目标 SNR 注入 ⇒ $h$ 与
    $\sigma^2$ 都是**真值**；
  - **真实捕获**（v5/v6/v7/v8 的主体）：`data_aided_channel` 用 CRC-OK TB 重编码出的符号 $x$，在每个数据
    RE 上取 $y/x$，对每个 OFDM 符号做 **16 抽头 TDL 最小二乘拟合**得到 $h$；残差功率均值给出
    $\sigma^2$（拟合吸收约 3% 噪声 ⇒ 略低估）。

**真实捕获下这是“伪目标”**：$h$ 含估计噪声，$\sigma^2$ 是拟合残差，两者都来自接收数据而非独立测量。
它还与 TB 配对耦合：配对错 ⇒ $y/x$ 不在一条光滑信道上 ⇒ $\sigma^2$ 跳到信号功率量级。实测 w2
  256QAM 2 PRB 的 8 条 HARQ 腿里，侧车热噪声 $7.15\times10^{-4}$ 而数据辅助残差约 $0.097$（**135×**），
  `pilot_ls_ratio` 只有 0.87。数据构建与抽取用 `quality_gates.py` 的两道闸拦这些样本：按 SNR 段的
  `pilot_ls_ratio` 下界，以及按 (mod, width, SNR 段) 标定的
  $\Delta_{\mathrm{dB}}=-10\log_{10}(\texttt{sigma2\_over\_r2})-\mathrm{snr}_{\mathrm{nominal}}$ 的
  median/MAD 窗口；母集按设计是 raw 的，过滤责任在抽取侧的 `quality_ok`。

**(c) 损失。** 逐 RE 加权均方误差，权重只覆盖“分配内且目标窗口内”的位置：

$$\mathcal{L}_{\text{noise}}=\frac{\sum_e w_e\,(\hat u_e-u_e)^2}{\sum_e w_e},
\qquad \hat u=\texttt{post\_eq\_noise}\ \text{头输出（tanh 后）} .$$

**(d) 它不接主头。** `--noise-to-llr` 关，且本配方 `--no-reporting-heads` 连 `dmrs_noise` 都不建；因此
**标量 $\sigma^2$ 没有独立监督**，LLR 头所需的逐 RE 尺度由 BCE 自己从数据里形成。

**(e) 怎么读这个项。** 它对主任务的影响有限（权重 0.01、不接主头），但不能当成“噪声估计的真值”：它
度量的是“与经典数据辅助估计器像不像”。若提高 `--w-noise` 或打开 `--noise-to-llr`，应把目标换成真值
来源（合成样本，或侧车的 `noise_variance` 标量 + 去噪信道），否则伪目标的偏差会进入主任务。

#### 4.2.3 两项的地位

| 项 | 目标来源 | 精确性 | 权重 | 接主头 |
|---|---|---|---|---|
| $\mathcal{L}_{\text{BCE}}$ | CRC-OK TB 重编码的比特 | **是**（比特级；TB 配对由质量闸把关）| 1.0 | 本身 |
| $\mathcal{L}_{\text{noise}}$ | 数据辅助 $h$ 与残差 $\sigma^2$ → $\sigma^2/\lvert h\rvert^2$ | **否**（真实捕获为估计量；合成样本为真值）| 0.01 | 否 |

### 4.3 语料

| 语料 | 样本 | 构成 | 用途 |
|---|---|---|---|
| `s2w2v6` | **164 346** | budget 180 000、floor 650、cap 5000；new 161 771 ＋ from_v5 2 575；源 `datasets_full_w2` 75 695 ＋ `datasets_full_s2_amc` 88 651 | C / S / S2 的 120 轮基准语料 |
| `s2w2v8` | **179 896** | budget 180 000、floor 300；**定向补充** 21 250 个 256QAM 样本：180 PRB @24–26 dB ×7 500、612 PRB @24–26 ×5 000、@26–30 ×5 000、@22–24 ×2 500、@20–22 ×1 250 | 语料对照（§6.4）|

两套语料都把文件存为**一数组一 `.npy`**（mmap 流式）；每个样本的输入平面由 `Batches.sample()` 从文件
的折叠平面重排而来，因此同一个语料可被 folded / spatial 两种布局训练。

### 4.4 不早停、每轮快照、尾部权值平均

```
训练：--no-val --select-on none --monitor-every 10 --snapshot-every 1
      （每 10 轮做一次健康检查；不保留 depth3_best；每轮写一份快照）
选择：不按 val 选 —— 取末尾 4 轮快照求权值平均（e117…e120，40 轮臂用 e37…e40）
导出：--export-only e120swa.keras --export-probe <arm>.mlpackage
标定：calibrate_depth3.py（s_llr、a_noise、b_noise）
编译：xcrun coremlcompiler → .mlmodelc
回放：measure_arm.py（5 000 units，串行）
```

- val 作为选择器已记录到十次以上**反向**（val 更优而交付比特更差）；因此现行配方**根本不按 val 选**，模
  型由尾部平均给出。
- 余弦收尾的意义：恒定 LR 时相邻快照可差数个百分点；余弦把末端"游走球"收小，使尾部 4 轮彼此接近。
- `--select-on none` 时不写 `depth3_best.keras`。
- 续训：`--resume` 恢复权重、history、LR 位置、**洗牌顺序**（重放并核对 Generator 状态）与 **Adam 状态**
  （`.keras` 里只有 `metadata.json / config.json / model.weights.h5`，优化器状态由 `resume.json` 以 base64
  float32 记录）⇒ 续训与不中断的轨迹一致（在固定种子的 CPU 回放中实测逐位相同）。

### 4.5 训练循环（伪代码）

```
model ← build(width=612, blocks=18, c_hid=32, dense=True,
              dense_skip_entry=True, se=(recipe==S2), se_squeeze='alloc2',
              layout='spatial', cond=True, in_channels=16)
for epoch in 1..120:
    lr = 1e-3 if epoch <= 80 else cosine(1e-3 → 1e-4)     # assigned per epoch
    for batch in train(epoch, batch_size=16, seed=20261105):
        out = model(x)                                    # dict: out["llr"], out["post_eq_noise"]
        z = scale[qm] * out["llr"]                        # scale: QPSK 24, others 20
        m = llr_weights * w_snr(snr, qm)                  # w_snr = 1 + 2·exp(-((snr-θ_qm)/3)²)
        with GradientTape():                              #   (training only; validation unweighted)
            bce   = sum(BCE(z, 1-b) * m) / sum(m)         # --loss-norm bits
            u     = (log10(sigma2_over_r2 / |H|²) + 1) / 4   # per RE, valid only in 1e-5..1e3
            noise = sum((out["post_eq_noise"] - u)² * w) / sum(w)  # w: allocated & valid
            loss  = bce + 0.01 * noise
        apply_gradients(Adam(lr))
    if epoch % 10 == 0: evaluate(monitor)                 # unweighted loss
    save(snapshot(epoch))                                 # every epoch
model ← average(snapshots 117..120)                       # tail SWA
```

---

## 5. 实验设置

### 5.1 硬件与软件

| 角色 | 机器 | GPU | 软件 |
|---|---|---|---|
| 训练 | 211 | RTX 3060 Ti（200 W 上限）| Ubuntu、TensorFlow 2.21.0、CUDA 13.0、驱动 580.196.07 |
| 训练 | 107 | RTX 3060 Laptop（TGP 80 W，内核 7.0.0-43）| 同上 |
| 训练 | 126 | GTX 1070 | 同上 |
| 回放/尺子 | 203 | Apple M2 | coremltools、ANE |

单轮耗时（实测）：v6 164 346 样本 107 上 **19.2 min/轮**；v8 179 896 样本 211 上 **16.6 min/轮**、107 上
**23.1 min/轮**；mS（c24/12，v6）126 上 **17.9 min/轮**。120 轮 ≈ **33–46 h**（18 块；v6/v8、80 W 的 107 与 211）。

### 5.2 对照臂与统计口径

| 臂 | 配方 | 语料 | 种子 | 轮数 | 交付比特 | vs CPU | OK 单元 |
|---|---|---|---|---|---|---|---|
| **C（A11）** | C | v6 164 346 | 20261105 | 120 | **11 958 600** | +3.40% | 4 239 |
| **S（A10）** | S（`alloc`）| v6 164 346 | 20261105 | 120 | **11 984 584** | +3.62% | 4 252 |
| S 复跑 | S（`alloc`）| v6 164 346 | 20261211 | 120 | **11 980 400** | +3.59% | 4 248 |
| **S2** | S2（`alloc2`）| v6 | 20261105 | 120 | *待测* | — | — |

- **CPU 基线**：11 565 432 bit / 4 105 OK（同一把尺子）。
- **种子噪声**（S，两 seed）= **4 184 bit = 0.04 pp**。这是训练本身（初始化与数据顺序）带来的可复现性
  上限，也是判断 S vs C 这类小差别的标尺。
- 40 轮预算的对照（语料 v4，137 687；A2/A3）为 C 11 780 176、S 11 751 616 ⇒ **S 低 0.25 pp**；
  120 轮（v6）为 **S 高 0.22 pp**。两次符号相反（§6.2）。

---

## 6. 结果与分析

### 6.1 基准：C 与 S 在 120 轮（v6）

| 臂 | 最终轮 train | 最终轮 val | uncoded BER | mean\|LLR\| | 交付比特 | vs CPU |
|---|---|---|---|---|---|---|
| C（A11）| 0.09637 | 0.01238 | 0.0050 | 15.4 | 11 958 600 | +3.40% |
| S（A10）| 0.09539 | 0.01222 | 0.0050 | 17.0 | 11 984 584 | +3.62% |
| S 复跑 | 0.09549 | 0.01223 | 0.0050 | — | 11 980 400 | +3.59% |

观察：C 与 S 的验证差都在 0.0122–0.0124，但交付比特差 **25 984 bit（0.22 pp）**——再一次说明 val 不是
尺子的代理。S 的 mean\|LLR\| 更高（17.0 vs 15.4），与"SE 门控使末端置信度更强"一致，但我们没有把它作为
证据（单 seed、n=2）。

### 6.2 S 与 C 的差（门控效应）目前**不能判定**

| 预算 | 语料 | C | S | S − C |
|---|---|---|---|---|
| 40 轮 | v4 137 687 | 11 780 176 | 11 751 616 | **−28 560（−0.25 pp）** |
| 120 轮 | v6 164 346 | 11 958 600 | 11 984 584 | **+25 984（+0.22 pp）** |

方向翻转；两个差都小于"一次重复的种子噪声"所暗示的稳定带宽（S 两 seed 仅差 0.04 pp，但那是同配方，
不含跨架构的训练噪声）。诚实的结论是：**SE 门控的净效应尚未确立**，要判定它需要多 seed 或更大的语料
预算。S2（`alloc2`）与 S（`alloc`）的差还更小——它**只改 squeeze 的统计量**，参数数完全相同。

### 6.3 掩码统计量：`alloc` vs `alloc2`

在一帧真实接收上（分配跨 PRB 60–119），把窗裁剪到 `[12, 168)`（保留全部分配 RE）：

| squeeze | 统计量（full 612 vs crop 156）相对差 |
|---|---|
| `global`（全窗平均）| **5.9%** |
| `alloc`（学到通道加权）| ★ **36.1%** |
| `alloc2`（平面分配掩码）| ★★ **0.000** |

模型内同权重对比（612 vs 156 桶的 `se0_gate` 输出）：`alloc` 2.8×10⁻⁵、`alloc2` 0（随机初始化下）。
⇒ **只有 `alloc2` 满足"桶与全带同门控"**；`alloc` 的偏差在部署的窄带桶（108–540）上是系统性的，
而不是噪声。

### 6.4 语料 v8：从零训练正在进行

两条 120 轮从零训练正在 211（S）与 107（C）上跑；任何结论要等它们的 e40/e80/e120 点（§8）。
已到手的**续训**证据（父 v6 e120 → v8 e121–e160，四格）显示：恒定 10⁻³ 续训 −0.17 pp、余弦续训 −0.01 或
+0.05 pp，**四格都在种子噪声 0.10–0.26 pp 内** ⇒ 在**已收敛点**上再堆 40 轮 v8 **没有可测收益**；这与
"从零用 v8 训练"是两件事。

### 6.5 容量：mS（c24/12，94 569 参数）正在进行

mS 在 126 上跑 120 轮（同 v6、同 seed、同 `alloc`）；其 **e40 / e80 就是与 S 的对应点**（前 80 轮 LR 与 40/80
轮 run 相同 ⇒ 轨迹逐位相同），无需等到 e120。

---

## 7. 讨论

1. **度量与优化目标的错位是这一族最稳定的现象。** 验证损失与交付比特在 40 轮和 120 轮两次出现"选错"；
   这直接导致了现行配方**取消 val 选择、改尾部平均**（§4.4）。任何"按验证损失调超参"的结论都应先过尺子。
2. **可选开关必须能被验证。** 三处"静默失效"（`--dense-blocks`、`--se`、`--no-residual`）与两处"语义误读"
   （`alloc`、`relu{i}` 深度回读）说明：在按层名重建图的系统里，**一个开关必须有可检查的指纹**（参数数、
   层名、输出形状）。现行代码的做法是让不认识的开关**报错**而不是沉默。
3. **SE 的掩码必须来自数据。** §6.3 的 36% 是**统计量本身**的差，不是随机数；这套网络靠一个"学到通道"当
   掩码时，门控在不同带宽的桶上不等价，而部署产物正是按桶裁剪的。S2 把这道门控变成**可加性**的。
4. **种子噪声（0.04 pp）比最需要区分的效应（0.2 pp 量级）小一个数量级**，但这只对"同配方复跑"成立；跨
   架构的训练噪声可能更大。要判定 0.1 pp 级别的效应，应做**多 seed**（3–5）而不是单 seed 的重复。

---

## 8. 局限与未决

- **S2 尚未测量**：本文给出的是规格与动机；第一条 S2 臂（v6，seed 20261105，120 轮）应按下表立项：

  | 对照 | 唯一变量 | 期望判定 |
  |---|---|---|
  | S2 vs S（同 v6、同 seed、同 120 轮）| squeeze 统计量（`alloc2` vs `alloc`）| 交付比特与桶一致性 |
  | S2 vs C | 门控（有/无）| 门控效应（与 §6.2 同一条线）|
  | 多 seed（3 条）| 初始化/数据顺序 | 把 §6.2 的 0.2 pp 放进置信区间 |

- **`--se-squeeze alloc` 的旧 checkpoint 不能与 S2 混比**：它们的门控统计量不同。
- **§6.2 的 40 轮/120 轮对照来自不同语料**（v4 vs v6），不是严格的单变量；更干净的对照需要同语料同预算。
- **续训的等价性依赖新版 trainer**：2026-12-15 之前只恢复权重（洗牌与 Adam 矩重启）；旧 run 按旧语义，比较时注意。
- **v8 的"定向补格"是否有用**尚无更充分的证据；续训四格没有显示收益（§6.4），从零训练在跑。
- **部署的 36% 偏差目前只作为统计量事实**；它是否改变实际交付比特（在窄带桶上）需要对比"全带模型 vs 桶模型"
  的回放。
- **`post_eq_noise` 的目标是伪真值**（§4.2.2）：真实捕获下它由数据辅助信道（16 抽头 TDL 拟合）与拟合残差
  算出，含估计噪声且与 TB 配对耦合；当前只是 0.01 权重的辅助项、不接主头。若提高 `--w-noise` 或打开
  `--noise-to-llr`，需改用真值来源（合成样本，或侧车 `noise_variance` + 去噪信道）。

---

## 9. 可复现性

**C 配方（v6，120 轮）**（在 126、107 或 211 上任选一台；把 `--out` 换成本地路径即可）：

```bash
python -u train_depth3.py \
  --train  data/datasets_s2w2v6  --val data/datasets_s2w2v6  --max-val 1000 \
  --out    runs/<run-name> \
  --modulation QPSK --modcond --layout spatial --in-channels 12 --no-reporting-heads \
  --c-hid 32 --blocks 18 --dense-blocks --dense-skip-entry \
  --scale-init 0.03 --snr-weight 2 --snr-sigma 3 --loss-norm bits --smooth-k 0 \
  --batch 16 --workers 4 --lr 1e-3 \
  --epochs 120 --lr-decay cosine --lr-min 1e-4 --lr-decay-from 81 \
  --no-val --select-on none --monitor-every 10 --bler-samples 0 \
  --patience 0 --snapshot-every 1 --seed 20261105 --resume
```

**S2 配方**：同上，只在 `--dense-skip-entry` 之后加 `--se --se-squeeze alloc2`。
（历史 S：把 `alloc2` 改成 `alloc`。）

**收尾**（e117–e120 四轮平均 → 导出 → 标定 → 编译 → 尺子）：

```bash
python doc_chinese/depth3_llr_ai/work_tmp/analysis/avg_weights.py e120swa.keras \
       snapshots/epoch_0117_periodic.keras snapshots/epoch_0118_periodic.keras \
       snapshots/epoch_0119_periodic.keras snapshots/epoch_0120_periodic.keras
python train_depth3.py --export-only e120swa.keras --export-probe <arm>.mlpackage \
       --modcond --layout spatial --modulation QPSK --snr-range <min>,<max>
python calibrate_depth3.py --model e120swa.keras --data <monitor> --modulation QPSK \
       --cond --layout spatial --samples 60 --write-scales <bundle-dir>
xcrun coremlcompiler compile <arm>.mlpackage <bundle-dir>
python measure_arm.py ruler_s2_amc_5000_units.txt <bundle-dir>/<arm>.mlmodelc runs/<arm>.csv
```

**检查清单**：

1. 日志首行应打印 `train 164346 samples` 与 `parameters 243337`（C）／`248593`（S2）；
2. 每轮应有 `lr … (cosine, from epoch 81)`（如该轮到达打印点）；
3. `.keras` 快照的成员只有 `metadata.json / config.json / model.weights.h5`（无优化器状态）；
4. 导出包输出为 `llr [1,612,112]`、`post_eq_noise [1,612,14]`（无 reporting heads 时）；
5. 回放必须串行（`OTHER_REPLAYS 0`），并在日志里记录 `BIN_SHA / UNITS_SHA / BUNDLE_FILES`。

---

## 参考文献

[1] J. Hu, L. Shen, G. Sun, *Squeeze-and-Excitation Networks*, CVPR 2018.
[2] G. Huang, Z. Liu, L. van der Maaten, K. Weinberger, *Densely Connected Convolutional Networks*, CVPR 2017.
[3] D. P. Kingma, J. Ba, *Adam: A Method for Stochastic Optimization*, ICLR 2015.
[4] I. Loshchilov, F. Hutter, *SGDR: Stochastic Gradient Descent with Warm Restarts*, ICLR 2017.
[5] P. Izmailov, D. Podoprikhin, T. Garipov, D. Vetrov, A. Wilson, *Averaging Weights Leads to Wider Optima and
    Better Generalization*, UAI 2018.
[6] 3GPP TS 38.211 / 38.212 / 38.214, *NR: Physical channels and modulation / multiplexing and channel coding /
    physical layer procedures for data*.
[7] J. Hoydis, S. Cammerer, F. A. Aoudia, A. Vem, N. Binder, G. Marcus, A. Keller, *Learning to Communicate:
    Sionna*, 2022.
[8] M. Honkala, D. Korpi, J. M. J. Huttunen, *DeepRx: Fully Convolutional Deep Learning Receiver*,
    IEEE TWC 2021.

---

## 附录 A · 参数与层（C / S2，18 块，`--modulation QPSK --modcond --no-reporting-heads`）

| 组件 | 层 | 参数/块 | ×18 |
|---|---|---|---|
| 入口 | `entry_1x1`（Conv 16→32）＋ ReLU | — | 544（16·32 + 32）|
| 主干块 | `cv{i}_3x3_d*`（Conv 32→32 dense 3×3，含 bias）| 9 248 | 166 464 |
| 点wise | `pw{i}_1x1`（FoldedScaleConv 32→32：kernel 1 024 ＋ bias 32 ＋ gain 32）| 1 088 | 19 584 |
| 稠密连接 | `dcat{i}`（无参）＋ `dproj{i}_1x1`（3·32→32：3 072 ＋ bias 32 ＋ gain 32）| 3 136 | 56 448 |
| **SE（S2）** | `se{i}_gap`（无参）＋ `fc1` 32→4（132）＋ `fc2` 4→32（160）＋ `gate` | **292** | **5 256** |
| LLR 头 | `llr_1x1`（Conv 32→8：256 + 8）＋ tanh ＋ Reshape | — | 264 |
| 噪声头 | `noise_1x1`（Conv 32→1：32 + 1）＋ tanh ＋ Reshape | — | 33 |
| 合计 | | ★ **C 243 337 / S2 248 593** | |

> 计数由 `build()` 实测：`cv*` 166 464、`pw*` 19 584、`dproj*` 56 448、`entry_1x1` 544、`llr_1x1` 264、
> `noise_1x1` 33 ⇒ C = **243 337**；加 `se*` 的 5 256 ⇒ S2 = **248 593**。
> 每块 13 472 参数（无门控）／13 764（有门控）：$9C^2 + C$ ＋ $(C^2 + 2C)$ ＋ $(3C^2 + 2C)$
> ＝ 9 248 + 1 088 + 3 136。

## 附录 B · 术语

| 记号 | 含义 |
|---|---|
| **Ce** | 18 块 dense 主干 ＋ 暴露 entry 平面的稠密跨块连接（= 配方 C 的主干）|
| **C** | 配方 C：Ce，无门控（243 337）|
| **S** | Ce ＋ SE，`--se-squeeze alloc`（历史；248 593）|
| **S2** | Ce ＋ SE，`--se-squeeze alloc2`（现行；248 593）|
| **mS** | S 的容量缩小版：`--c-hid 24 --blocks 12`（94 569）|
| **A-id** | 排行榜的臂号（`s2w2_corpus_leaderboard.md` §2.1）|
| **交付比特** | 5 000 单元尺子上所有 CRC-OK TB 的比特数之和（CPU 11 565 432）|
| **pp** | 百分点（相对 CPU 基线的百分比之差）|
