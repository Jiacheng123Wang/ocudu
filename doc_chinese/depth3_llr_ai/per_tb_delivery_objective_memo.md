# 从“bit 平均”到“per-TB 交付”：训练目标设计 memo

**日期**：2026-11-29
**背景**：Depth-3 LLR 解映射器的交付比特是**每个 TB 全有或全无**（CRC 判决），而 `--loss-norm bits` 优化的是
**所有 coded bit 的 BCE 平均**。本轮 e20→e30 出现了“train 变好、交付比特变差”的现象，用户据此提出：
一个 TB 的 BER 只要高于 LDPC 门限就贡献 0 bit，平均意义下的“好”不能兑换成交付；应当把训练目标改成
**per-TB 的、能看见单个 TB 死活的**形式。
**结论**：这个判断成立。本文给出形式化、证据、设计空间、已落地代码（`--tb-focus`）、标定/实验协议与未解问题。
**相关**：`architecture_levers_beyond_width.md` §115（Layer 2 与 e20/e30 数据）、§116（本节的设计摘要）。

---

## 0. TL;DR

1. **交付比特是 per-TB 阶跃函数**，bit 平均 BCE 只是它的平滑代理；两者**不单调**。一个不可解的 TB 会被
   大量易 TB 的平均淹没，所以“平均 BCE 下降、交付下降”是可能的——e20→e30 就是实例。
2. **e20 的四段归因**：easy 段与 CPU 逐比特打平、CPU-KO 段净赚 +93 264、**全部失分在 self_hard 段
   （−337 416）**；再拆：**256QAM × 4–5 PRB × 24–26 dB** 占绝大部分。
3. **已实现** `--tb-focus weight|hinge|code`（默认 off，当前 run 不受影响）：
   - `weight`：per-TB BCE 的 sigmoid focus，坏 TB 最多 1+λ 倍拉力；
   - `hinge`：只对超过 τ 的 TB 加 `λ·relu(BCE−τ)`；
   - `code`：对 **min-sum 译码后**的 per-codeword BCE 做 hinge，最接近“这个 TB 能不能解”。
4. **v1 的一个已知偏差**：当前 `weight` 是**逐 TB 等权**（`Σ w·BCE/Σw`），而交付比特是**按 bit 加权**的
   （`Σ b_tb·1[可解]`）。所以 v2 应把 focus 权重乘上 `b_tb`。本文第 3.3 节给出修正公式与理由。
5. **验收必须用尺子**：per-TB BCE 仍是 BER 代理，不是 CRC；τ 用 `tb>tau` 标定到 5–20%，先 5–10 轮 pilot，
   再 40 轮同轮次对照 + 尺子，最后 120 轮 + 末端 SWA。

---

## 1. 现象与证据

### 1.1 交付比特的数学形态

对一个接收（TB）$t$，记其 coded bits 为 $B_t$，模型输出 LLR 为 $z_t$，LDPC 解码器为 $D(\cdot)$，CRC 为
$C(\cdot)\in\{0,1\}$。交付比特是

$$
D \;=\; \sum_t b_t \cdot C\big(D(z_t)\big), \qquad b_t = |B_t| \text{ (TB 的 coded bits)},
$$

而训练损失是

$$
L_{\text{bits}} \;=\; \frac{\sum_t \sum_{i\in B_t} \ell(z_{t,i}, y_{t,i})}{\sum_t b_t},
\qquad \ell(z,y)=\text{BCE}.
$$

两者只在“所有 TB 都远离门限”时同向；在门限附近，$C(D(z_t))$ 是阶跃，$L_{\text{bits}}$ 是平滑平均。

### 1.2 e20→e30 的错配证据（同一次 run、同配方）

| 项 | e20 | e30 | 变化 |
|---|---|---|---|
| train（bit 平均 BCE）| 0.10342 | **0.10147** | ★ 更好 |
| 尺子 5 000 交付比特 | 11 321 280 | **10 845 112** | ★★ **−476 168（−4.2%）** |
| vs CPU | −2.11% | −6.23% | −4.12 pp |
| QPSK Δ | +66 008 | −117 824 | ★ 简单段也退 |
| 256QAM Δ | −310 160 | −598 016 | 更差 |
| >24 PRB Δ | +66 104 | −113 824 | 宽带也退 |

**关键**：这不是“难 TB 变差、易 TB 变好”的干净 trade-off；连 QPSK/宽带都退，说明还有**checkpoint 的逐单元
LLR 置信度漂移**（见 §1.5）。但“train 与交付不同向”这个结构性事实是确定的，且与 per-TB 目标的设计直接相关。

### 1.3 四段归因：失分在 self_hard，不在 easy/KO

e20 的 self-only ruler 按 CPU 的 LDPC 迭代数分四段（`segment_ruler.py`）：

| 段 | 单元 | CPU bits | 模型 bits | Δ |
|---|---|---|---|---|
| **easy**（CPU ≤2 迭代）| 2 883 | 7 240 280 | 7 240 280 | ★ **+0（逐比特打平）** |
| **self_hard**（CPU ≥3 迭代）| 1 222 | 4 325 152 | 3 987 736 | ★★ **−337 416** |
| harq | 0 | 0 | 0 | self-only ruler 无 donor |
| **KO**（CPU 从未解出）| 895 | 0 | 93 264 | ★ **+93 264** |
| 合计 | 5 000 | 11 565 432 | 11 321 280 | −244 152 |

**读法**：模型在 easy 段**逐比特打平**、在 CPU-KO 段**净赚**，全部亏空在“CPU 也要 3+ 次迭代”的悬崖段。
这正是“平均 BCE 看不见”的尾部：easy 段 bits 占 63%，它把 self_hard 的亏空平均掉了。

### 1.4 精确到 PRB 与 SINR：256QAM × 4–5 PRB × 24–26 dB

self_hard 的 −337 416 再拆：

| 轴 | 组 | Δ bits |
|---|---|---|
| 调制 | **256QAM** | ★★ **−337 320（99.97%）** |
| | QPSK | −96 |
| | 16QAM / 64QAM | 0 / 0 |
| 宽度（工具桶）| `<=3` = 0–3 PRB | −37 640 |
| | **`<=8` = 4–8 PRB** | ★★ **−299 776** |
| | `<=24` / `>24` | 0 / 0 |
| 精确 PRB | 2 PRB | −10 120 |
| | 3 PRB | −27 520 |
| | **4 PRB** | ★★ **−120 320** |
| | **5 PRB** | ★★ **−179 456** |
| | 6–8 PRB | 0 |
| SINR（256QAM×≤8×self_hard）| 20–22 / 22–24 | 0 / −23 816 |
| | **24–26 dB** | ★★ **−249 952（74%）** |
| | 26–28 / 28+ | −63 552 / 0 |

> ★ **口径注意**：`analyze_ruler_arm.py` 的桶标签是 `<=3`=0–3、`<=8`=4–8、`<=24`=9–24、`>24`=25+；
> `<=8` **不是**“≤8 inclusive”。Layer 1 的专家切点是 `alloc_nof_prb ≤ 8`（含 1–8），覆盖前两个桶。

**⇒ 主战场被钉死为 256QAM × 4–5 PRB × 24–26 dB**，不是 2/3 PRB 的经典悬崖，也不是宽带。

### 1.5 已排除的解释

| 解释 | 检查 | 结论 |
|---|---|---|
| `S_llr` 标定错 | 同一 500 单元，e30 的 s_llr 19/20/21 ⇒ 1 605 768 / 1 601 672 / 1 605 768；e20@20 = 1 621 752；CPU = 1 634 976 | ±1 只动 **0.26%**，**排除** |
| checkpoint 抽签 | 项目记录：同轨迹 4.0 pp、跨种子 3.4 pp；e30 的 −4.2% 在带内；e30–e31 权重距离 **0.0668 < 0.1**；★ **实测 e30+e31 SWA = 11 479 224（−0.75% vs CPU）**，比 e30 **+634 112**、比 e20 **+157 944** | ★ **确认是抽签**；SWA 是解；但“平均看不见尾部”的结构性问题仍需 per-TB 目标 |
| 数据/标签错 | 同一数据、同一 seed、同配方；e20 的 easy/KO 段都正常 | 排除 |

**⇒ 两个问题要分开治**：① checkpoint 方差 → 末端 SWA（e30+e31 已实测把 −4.2% 拉回 −0.75%）；② 目标错配 → per-TB 目标。

---

## 2. 为什么 bit 平均会骗人

### 2.1 平均与尾部

设一个 batch 有 $N_e$ 个 easy TB（BCE≈0.02）和 $N_h$ 个 hard TB（BCE≈0.5）。bit 平均由 $b_t$ 加权；
若 easy TB 的 bit 数远大于 hard（例如 51 PRB vs 4 PRB，约 25×），则

$$
L_{\text{bits}} \approx \frac{25 N_e \cdot 0.02 + N_h \cdot 0.5}{25 N_e + N_h},
$$

把 hard TB 的 BCE 从 0.5 降到 0.4，对平均只贡献约 $\frac{0.1 N_h}{25N_e+N_h}$；而把 easy TB 从 0.02 抬到
0.03，就抵消掉它。**平均目标的最优解可以接受“hard TB 不可解”，只要 easy TB 足够多、足够好。**

### 2.2 梯度视角

BCE 对 LLR 的梯度是 $(\sigma(z)-y)$，处处非零；交付比特对 LLR 的梯度在门限外为 0、门限处不可导。
所以用 BCE 训练**不是在优化交付比特**，而是在优化一个“与交付相关但不单调”的代理。
per-TB 目标的作用不是“换一个更好的代理”，而是**改变代理的聚合方式**：让边缘 TB 的梯度不被 easy TB 平均掉。

### 2.3 用户提出的 trade-off 形式化

用户的原话（意译）：*“如果某个 TB 的 BER 太差，无论其它 TB 多好，它也不能被 LDPC 纠错；还不如让其它 TB 的
BER 差一点，把这个 TB 救回来，只要它们都能被纠错，最终交付总比特反而更多。”*

形式化：设 $P_t$ 为 TB $t$ 的可解概率（随 LLR 质量单调），交付的期望是 $\sum_t b_t P_t$。
在总“LLR 预算”固定的约束下，最优分配满足

$$
\frac{\partial P_t}{\partial \text{quality}} \cdot b_t \;=\; \text{常数},
$$

即**边际收益大的 TB 应优先**。$P_t$ 在门限附近斜率最大，所以“边缘 TB”的边际收益最高——这正是 focus/hinge
想要逼近的。**但 trade 必须有上限**：无上限地把资源从 easy TB 搬到 hard TB，会把 hard 的失败转移到 easy，
期望交付不一定增加。因此实现里用的是 `1+λ` 的**有 cap** 权重，而不是 softmax/max。

### 2.4 一个必须承认的边界

per-TB BCE 仍是 **BER 的代理**，不是 CRC。一个 TB 的 BCE 低不等于它一定可解（码率、码长、交织、信道实现
都影响门限）。所以：
- 它能把“被平均淹没的坏 TB”提上来；
- 它不能保证“刚好跨过门限”；
- **验收只能用尺子的交付比特，不能用 train loss 或 `tb>tau` 比例代替。**

---

## 3. 目标函数设计空间

### 3.1 v1：per-TB BCE focus（已实现，`--tb-focus weight`）

对每个 TB 算 bit 加权 BCE：

$$
\ell_t = \frac{\sum_{i\in B_t}\ell(z_{t,i},y_{t,i})}{b_t},
$$

focus 权重：

$$
w_t = 1+\lambda\,\sigma\!\left(\frac{\ell_t-\tau}{\sigma_{\text{edge}}}\right),
\qquad
L_{\text{focus}} = \frac{\sum_t w_t \ell_t}{\sum_t w_t}.
$$

- $\ell_t \ll \tau$：$w_t\approx1$（easy TB 仍有基础拉力，不会被放弃）；
- $\ell_t \gg \tau$：$w_t\approx1+\lambda$（坏 TB 最多 1+λ 倍）；
- $\ell_t \approx \tau$：平滑过渡（可导）。

**当前实现默认按 bit 加权**：`w_t = b_t·(1+λσ)`，分母 $\sum w_t$ 因此含 $b_t$，与交付比特
$\sum b_t\cdot1[\text{可解}]$ 对齐（见 §3.3）。**逐 TB 等权**是 `--tb-norm tb` 的 ablation，用来区分
“每个 TB 的可解性等权”与“总交付 bit”这两种目标——两者的差别在 51 PRB 与 4 PRB 的 TB 上可达 25×。

### 3.2 v1b：per-TB hinge（已实现，`--tb-focus hinge`）

$$
L_{\text{hinge}} = L_{\text{bits}} + \lambda\,\frac{1}{N}\sum_t \operatorname{relu}(\ell_t-\tau).
$$

- 只惩罚超过 τ 的 TB；好 TB 的梯度**完全不受影响**。
- 与 focus 的区别：focus 是“重分配”，hinge 是“追加惩罚”。前者对好 TB 有轻微影响，后者没有。
- 风险：hinge 的梯度在 $\ell_t=\tau$ 处不连续（次梯度），且 λ 过大会让训练只盯坏 TB；需要 pilot。

### 3.3 ★ v2（已实现为默认 `--tb-norm bits`）：bit-weighted per-TB

交付比特是 $\sum_t b_t P_t$，所以 per-TB 权重应乘上 $b_t$：

$$
w_t = b_t \cdot \left[1+\lambda\,\sigma\!\left(\frac{\ell_t-\tau}{\sigma_{\text{edge}}}\right)\right],
\qquad
L_{\text{focus,bits}} = \frac{\sum_t w_t \ell_t}{\sum_t w_t}.
$$

hinge 同理：

$$
L_{\text{hinge,bits}} = L_{\text{bits}}
+ \lambda\,\frac{\sum_t b_t\operatorname{relu}(\ell_t-\tau)}{\sum_t b_t}.
$$

- **为什么推荐**：总交付比特按 bit 计；一个 51 PRB 的 TB 和一个 4 PRB 的 TB 对交付的贡献差 25×，
  逐 TB 等权会系统性地低估大 TB 的价值。
- **代价**：大 TB 仍主导分母；focus 只把边缘 TB 的权重从 $b_t$ 抬到 $b_t(1+\lambda)$，是**相对**提升。
- **实现状态**：v2 已是 `--tb-focus` 的**默认**（`--tb-norm bits`）；`--tb-norm tb` 保留为逐 TB 等权的
  ablation。两者都只改聚合，不改模型/数据/日程。

### 3.4 为什么不用 softmax / max

$$
L_{\text{softmax}} = \frac{1}{\beta}\log\sum_t \exp(\beta \ell_t)
$$

$\beta\to\infty$ 时只优化最差 TB。问题：
- 失败会从“这个 TB”搬到“另一个 TB”（最差者变成新的最差者），期望交付不一定升；
- 方差大、训练不稳定；
- 与“让其它 TB 稍差一点”的 trade 不同：softmax 是**零和**地把所有资源给最差者，没有 cap。

### 3.5 v3：per-codeword code BCE hinge（已实现，`--tb-focus code`）

`code_loss.py` 的 `tf_code_bce` 在真实 LDPC 码上跑 k 次 min-sum，得到后验 LLR，再对发送比特算 BCE。
新增 `tf_code_bce_per_sample` 返回**逐码字**的 BCE：

$$
L_{\text{code}} = \operatorname{mean}_t(\ell^{\text{code}}_t)
+ \lambda\,\operatorname{mean}_t\operatorname{relu}(\ell^{\text{code}}_t-\tau).
$$

- **为什么最接近交付**：$\ell^{\text{code}}_t$ 是**译码后**的错，已经包含码的纠错能力；一个“译码后仍错”的 TB
  才是真正会丢的 TB。
- **代价**：code-loss 路径训练成本 ~1.65×（min-sum 在前向里）；且默认只对 `--code-loss-samples` 个样本生效，
  不是全部 TB。
- **实现**：`tf_code_bce` 保留为 `tf_code_bce_per_sample` 的均值，旧标量路径数值一致；`--tb-focus code`
  需要 `--code-loss-weight > 0`。

### 3.6 v4：交付比特代理（未实现）

最直接：用 syndrome 权重或 CRC 的 logistic 软代理

$$
\widehat{P}_t = \sigma\!\left(-\alpha\, s_t + \beta\right),
\qquad
L = -\sum_t b_t \widehat{P}_t,
$$

其中 $s_t$ 是 k 次 min-sum 后的 unsatisfied parity-check 数（或后验 LLR 的最小绝对值）。
这是“阶跃的平滑化”，但需要 syndrome 统计与额外的超参；排在 v3 之后。

### 3.7 设计空间对比

| 版本 | 公式核心 | 看见 per-TB？ | 按 bit 加权？ | 译码后？ | 成本 | 状态 |
|---|---|---|---|---|---|---|
| 历史 | `mean_bits BCE` | ✗ | ✓ | ✗ | 1× | 当前 run |
| v1 focus | `Σ w·ℓ_t/Σw`，`w=1+λσ` | ✓ | ✗（等权）| ✗ | 1× | ★ 已实现 |
| v1 hinge | `L_bits+λ mean relu(ℓ_t−τ)` | ✓ | ✗ | ✗ | 1× | ★ 已实现 |
| **v2 bits** | `Σ b_t w·ℓ_t/Σ b_t w` | ✓ | ✓ | ✗ | 1× | ★ **推荐下一版** |
| v3 code | `mean ℓ^code + λ mean relu(ℓ^code−τ)` | ✓ | 逐码字等权 | ✓ | 1.65× | ★ 已实现 |
| v4 surrogate | `−Σ b_t σ(−α s_t+β)` | ✓ | ✓ | ✓（syndrome）| 中高 | 未实现 |

---

## 4. 已落地代码

### 4.1 文件与函数

| 文件 | 新增 | 作用 |
|---|---|---|
| `depth3_loss.py` | `tf_bce_per_sample(llr, labels, weights)` | 逐 TB 的 bit 加权 BCE + bit 数 |
| | `tf_tb_focus_weights(bce, bits, tau, sigma, strength)` | `1+λ·sigmoid((bce−τ)/σ)`，空 TB 权重 0 |
| `code_loss.py` | `tf_code_bce_per_sample(llr, targets, iterations, alpha)` | 逐码字的译码后 BCE |
| | `tf_code_bce(...)` | 保留为 per-sample 的均值（旧标量语义） |
| `train_depth3.py` | `--tb-focus {off,weight,hinge,code}` | 默认 off |
| | `--tb-tau` / `--tb-sigma` / `--tb-lambda` | 默认 0.30 / 0.10 / 1.0 |
| | `--tb-norm {bits,tb}` | 默认 **bits**（按 TB 的 bit 数加权，对齐交付比特）；tb = 逐 TB 等权 ablation |
| | step 的 `llr_term` / code 分支 | 只在 `training=True` 生效；val 保持标准未加权 |
| | epoch 行 `tb>tau xx.x%` | τ 的标定信号（focus/hinge 看主 BCE，code 看码字 BCE）|

### 4.2 精确行为（与代码一致）

- `weight`：
  ```
  bce_tb, bits_tb = tf_bce_per_sample(llr, labels, mask)
  focus = 1 + λ * sigmoid((bce_tb - τ) / σ)
  base  = bits_tb if --tb-norm bits else 1     # 默认 bits
  w = where(bits_tb > 0, base * focus, 0)
  llr_term = sum(w * bce_tb) / max(sum(w), 1e-12)
  ```
- `hinge`：
  ```
  base = tf_bce_loss(...)                # 仍是 --loss-norm 的口径
  base_w = bits_tb if --tb-norm bits else 1
  base_w = where(bits_tb > 0, base_w, 0)
  hinge = sum(relu(bce_tb - τ) * base_w) / max(sum(base_w), 1)
  llr_term = base + λ * hinge
  ```
- `code`：
  ```
  code_tb = tf_code_bce_per_sample(llr, targets["code"], iterations)
  code_term = (mean(code_tb) + λ * mean(relu(code_tb - τ))) * gate
  tb_frac = mean(code_tb > τ)
  ```
- **默认 off**：`llr_term = tf_bce_loss(...)`，与历史完全一致；`total` 的求和新增了
  `if name in weights` 过滤，使 `tb_frac` 这类诊断项不进入目标（对已有项语义不变）。

### 4.3 验证

- `tf_bce_per_sample` 的逐样本均值与 `tf_bce_loss(norm=bits)` 的加权平均**数值一致**（单元检查）。
- b18 与 **6×6 循环**的 1 轮 64 样本冒烟：`weight` / `hinge` 均正常，打印 `tb>tau 100.0%`（随机初始化下预期）。
- `--tb-focus code --code-loss-weight 0.1` 冒烟：train 3.80、code 4.99、`tb>tau 100%`。
- 不带 tb-focus 的 code-loss 回归：code 2.43，路径不变。
- 默认 `off` 回归：无 banner、无 `tb>tau`，损失与旧版同形。

### 4.4 提交

| commit | 内容 |
|---|---|
| `f6937e1e14` | `--tb-focus weight/hinge` + 文档 §116 + 配方 |
| `2659199de1` | `tf_code_bce_per_sample` + `--tb-focus code` |

---

## 5. 标定协议（τ 与 λ）

### 5.1 τ：用 `tb>tau` 比例

| `tb>tau` | 含义 | 动作 |
|---|---|---|
| **100%** | τ 太低，几乎所有 TB 都被当成“坏” | **调高 τ**（或等收敛后分布下移再定）|
| **0%** | τ 太高，没有 TB 被聚焦 | **调低 τ** |
| **5–20%** | 只聚焦真正边缘的 TB | ✓ 采用 |

- 先在 5–10 轮 pilot 上读 `tb>tau`，再定 τ；不要在随机初始化时就定（那时 100% 是正常的）。
- `code` 模式的 `tb>tau` 是**码字 BCE** 的比例，τ 的尺度与主 BCE 不同，必须单独标定。

### 5.2 λ：cap 的选择

- λ=1（默认）：坏 TB 最多 2×；λ=2：最多 3×。
- 建议先 λ∈{0.5,1.0,2.0} 做小扫；λ 过大（>4）会把失败搬到 easy TB，且方差增大。
- `hinge` 的 λ 与 focus 的 λ 尺度不同（hinge 是加性），不要直接复用。

### 5.3 一个可复现的 pilot

```bash
--tb-focus weight --tb-tau 0.30 --tb-sigma 0.10 --tb-lambda 1.0 \
--epochs 5 --lr-decay none --snapshot-every 0 --no-val --monitor-every 0
```
读 epoch 行的 `tb>tau`，调到 5–20%，再开 40 轮正式对照。

---

## 6. 实验协议（严格单变量）

### 6.1 对照

| 项 | 基线 | per-TB |
|---|---|---|
| 架构 | 6×6 循环（当前 run）| 同 |
| 数据/seed/batch | w2v3c / 20261105 / 16 | 同 |
| 日程 | 80 恒定 + 40 cosine | 同 |
| **目标** | `mean_bits BCE` | `--tb-focus weight`（或 code）|
| 聚合 | 4 轮末端 SWA | 同 |

### 6.2 两阶段

1. **40 轮 pilot**：同轮次对照（基线 e37–e40 SWA 或 e40 单点），尺子 5 000；判据是**交付比特**，不是 train。
2. **120 轮正式**：e117–e120 SWA + 尺子 + 四段/PRB 分解；与当前基线的 11 983 424 对比。

### 6.3 必须报的指标

- 总交付比特、OK 数、vs CPU、bootstrap CI、McNemar；
- **四段**：easy / self_hard / harq（或标注 self-only）/ KO；
- **调制 × 宽度**：QPSK/16/64/256QAM，`<=3`/`<=8`/`<=24`/`>24`（注意桶标签口径）；
- **精确 PRB**：2/3/4/5/6–8/9–24/>24；
- **SINR**：24–26 dB 这一格；
- unique wins（对 CPU+HARQ 的口径）。

### 6.4 噪声与判据

- 同轨迹 checkpoint 方差 **4.0 pp**；尺子分辨率 ~0.5 pp（±57 k bit）。
- 因此：**单 checkpoint 的差不能当结论**；40 轮对照要尽量用同轮次 SWA；120 轮用 e117–e120 SWA。
- 若 per-TB 的 40 轮尺子比基线高 **>0.5 pp**，才进入 120 轮；否则先查 τ/λ 是否标定错。

---

## 7. 风险与未解问题

| # | 风险 | 说明 | 处置 |
|---|---|---|---|
| 1 | **BCE ≠ CRC** | per-TB BCE 低不等于可解；τ 只是代理门限 | 尺子验收；下一步 v3/v4 |
| 2 | **focus 会把失败搬走** | 无 cap 的 softmax 会；有 cap 的 focus 也可能在 λ 过大时 | λ≤2 起步；看 easy 段是否退化 |
| 3 | **v1 等权与交付 bit 加权不一致** | 见 §3.3；大 TB 被低估 | 下一版 v2 乘 `b_t` |
| 4 | **code-loss 成本 1.65×** | 120 轮 ~80 h | 先 40 轮 pilot；或只在后 40 轮开 |
| 5 | **4–5 PRB 的数据信号** | 训练集里 4–5 PRB 的 24–26 dB 样本量需要核实；若不足，目标改了也学不到 | 先做 `expert_census` 的子格统计；必要时补数据 |
| 6 | **checkpoint 方差** | 与目标错配正交；SWA 是解，不是 per-TB | 末端 4 轮 SWA；不要用单点判 |

### 7.1 一个必须核实的数

`256QAM × 4–5 PRB × 24–26 dB` 在 w2v3c 里的样本量：本轮只确认了 `256QAM × ≤3 PRB` 的 523 个样本与
`≤3` 的 24–26 dB 约 9.4k；**4–5 PRB 的子格量还没有单独统计**。下一轮训练前应先跑
`expert_census.py` 的扩展（按精确 PRB × SNR 交叉），确认这一格有足够样本，否则 per-TB 目标只是“把损失
重新分配”，学不到新东西。

---

## 8. 结论与下一步

1. **“bit 平均 → per-TB 交付”是一个正确的方向**：交付是 per-TB 阶跃，平均 BCE 会把它抹平；e20 的 four-segment
   数据（easy 打平、KO 净赚、self_hard −337k）是直接证据。
2. **先做 v1（focus/hinge）**：1× 成本、默认 off、可标定；再上 **v2（bit-weighted）**；**v3（per-codeword code
   hinge）已实现**，是“最接近可解性”的版本，但 1.65× 成本；v4（syndrome/CRC 代理）留作最后。
3. **不要用 train loss 验收**：本轮 e20→e30 已经证明 train 变好可以交付变差；尺子 + 四段 + 4–5 PRB 格才是判据。
4. **下一步顺序**：
   - ① 核实 4–5 PRB × 24–26 dB 的样本量；
   - ② v1 的 5–10 轮 τ 标定 + 40 轮同轮次尺子；
   - ③ 若 v1 有效，v2 的 40 轮；若 v1 无效，直接试 v3（code hinge）；
   - ④ 120 轮 + e117–e120 SWA + 203 官方尺子。

---

## 9. 附录：证据与命令

### 9.1 本 memo 引用的数

| 数 | 值 | 来源 |
|---|---|---|
| e20 ruler | 11 321 280 / OK 4 076 | `ruler_rec_e20.csv`（本机）|
| e30 ruler | 10 845 112 / OK 3 890 | `ruler_rec_e30.csv`（本机）|
| ★ e30+e31 SWA | **11 479 224 / OK 4 075（−0.75% vs CPU）** | `ruler_rec_e3031.csv`（本机）|
| e30+e31 SWA 的 256QAM / 4–8PRB | −61 280 / −71 296 | `analyze_ruler_arm.py` |
| e30+e31 SWA 的 self_hard / KO | −175 296 / +89 088 | `segment_ruler.py` |
| e20 train / e30 train | 0.10342 / 0.10147 | run `history.json` |
| self_hard | −337 416 | `segment_ruler.py` |
| 4 PRB / 5 PRB | −120 320 / −179 456 | `segment_ruler.py --corpus`（prb 轴）|
| 24–26 dB | −249 952 | 256QAM×≤8×self_hard 的 SINR 拆 |
| S_llr 19/20/21 | 1 605 768 / 1 601 672 / 1 605 768 | e30 前 500 单元 |
| e20 同 500 单元 | 1 621 752 | `ruler_rec_e20.csv` |
| e30–e31 权重距离 | 0.0668 | 相对 L2 |

### 9.2 复现命令

```bash
# 四段 + PRB 交叉
python doc_chinese/depth3_llr_ai/work_tmp/analysis/segment_ruler.py \
  <arm.csv> lib/phy/upper/ai_signal_processors/test/ruler_s2_amc_5000_index.csv \
  --corpus lib/phy/upper/ai_signal_processors/test/ruler_s2_amc_5000_corpus

# per-TB 训练（下一轮）
--tb-focus weight --tb-tau 0.30 --tb-sigma 0.10 --tb-lambda 1.0

# per-codeword code hinge（更强，1.65×）
--tb-focus code --code-loss-weight 0.1 --code-loss-samples 1 \
--code-loss-iterations 2 --tb-tau 0.30 --tb-lambda 0.5
```

### 9.3 相关文档

- `architecture_levers_beyond_width.md` §115（Layer 2、e20/e30、四段、PRB/SINR 拆）
- `architecture_levers_beyond_width.md` §116（本设计的摘要版）
- `work_tmp/training_recipes/rec6x6_tbfocus.sh`（下一轮配方）
- `work_tmp/analysis/segment_ruler.py`（四段 + PRB 交叉）

---

## 10. ★★★★★ 2026-11-30 00:58 **b18 ＋ Ce＋B 的 40 轮 pilot：11 847 848（+2.44%）—— 与基线统计打平，按 §6.4 的判据不进入 120 轮**

**(a) ★★ 测的是什么**

| 项 | 值 |
|---|---|
| 规范名 | `d3_w2v3c_c32b18dense_e2e-cond-norep-sw2s3-dskip-entry-se-tbweight_e40`（211）|
| 结构 | c32 / 18 块 / dense / `--dense-skip-entry --se` ⇒ **248 593** 参数（Ce＋B）|
| 目标 | `--tb-focus weight --tb-tau 0.30 --tb-sigma 0.10 --tb-lambda 1.0 --tb-norm bits`（§3.3 的 v2）|
| 其余 | w2v3c、sw2s3、seed 20261105、batch 16、**40 轮恒定 1e-3**、每轮快照 ⇒ **与 Ce＋B 参考臂单变量** |
| 产物 | **e37–e40 四轮等权 SWA**（222 张量），bundle `CeBtbw_e40swa`，`BUNDLE_FILES 4b35445d…`，sidecar `s_llr=20 a_noise=4 b_noise=-1` |
| 回放 | 203 `12f55d11…`、`47dcad0d…`、npu/generic、PURE、`OTHER_REPLAYS 0`；00:48:09 → 00:58:18（615 s）|

**(b) ★★ 标定信号（先看它，否则目标可能是"假的"）**

| 轮 | `tb>tau` |
|---|---|
| e10 | **8.7%** |
| e16 | 8.5% |
| e38 | 7.3% |
| e40 | **7.2%** |

⇒ ★ **落在 §5.1 要求的 5–20%** ⇒ τ=0.30 的标定是对的，focus 项**确实在起作用**（不是"所有 TB 都被聚焦"或"一个都没有"）。

**(c) ★★★ 结果与判据**

| 臂 | 尺子 self | vs CPU |
|---|---|---|
| **Ce＋B（无目标，参考）** | **11 856 112** | +2.51% |
| ★ **Ce＋B ＋ per-TB focus** | ★ **11 847 848** | ★ **+2.44%** |
| **差** | ★ **−8 264（−0.07 pp）** | — |

⇒ ★★★ **统计打平（略偏负）**。按 §6.4 的判据（"40 轮尺子比基线高 >0.5 pp 才进入 120 轮"）**不进入 120 轮**。

**(d) ★★ 怎么读（三条）**

1. ★ **目标本身没有失效**：`tb>tau` 7.2% 说明边缘 TB 确实被加权了；所以这不是"没打开"的空跑；
2. ★ **40 轮的交付比特对"重加权"不敏感**：与 §93 的两条负结果一致（码字约束 +0.10 pp、本条 −0.07 pp）——
   在 18 块这个容量水平上，**目标的形状**不是瓶颈，容量/长度才是；
3. ★ **下一个可判的点**：若要在 per-TB 这条线上继续，按 §7.1 应先补 `256QAM × 4–5 PRB × 24–26 dB` 的样本量统计
   （目标想学的那一格），否则只是"把损失重新分配"。36 块 ＋ per-TB 的 pilot（`rec6x6_tbfocus.sh`）是另一条独立证据。

**(e) ★ 归档**

| 产物 | 位置 |
|---|---|
| CSV | 203 `~/ai_depth3/runs/ruler_CeBtbw_e40swa.csv`；本机 `~/ai_depth3/measure_20261127/` |
| 日志 | 同名 `.log`（START/END、UNITS_SHA、BIN_SHA、BUNDLE_FILES、SIDECAR、OTHER_REPLAYS）|
| bundle ＋ provenance | 203 `~/ai_depth3/gate_ai_models/bundles/CeBtbw_e40swa/` |
