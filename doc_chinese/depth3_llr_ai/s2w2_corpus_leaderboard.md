# s2w2 语料系列：尺子排行榜（独立于 `models_above_cpu_delivery.md`）

> ★ **为什么单列一张表**：`models_above_cpu_delivery.md` §3.2 回答的是"**同一条语料上，哪种架构更强**"。
> s2w2v1／v2／v3／v4 换的是**语料本身**（组成、量、抽取规则），把它混进主表会让"架构差异"和"语料差异"两条变量
> 纠缠在一起，任何一个名次都解释不清。所以这一系列单独排名，**主表不收录、也不影响主表的名次**。
>
> ★ 与主表共用同一把尺子（5 000 units、`12f55d11`、`47dcad0d`、npu/generic、PURE、`OCUDU_DEPTH3_FALLBACK=none`），
> 结果可与主表的数字直接比较；区别只在"登记在哪张表"。

---

## 1. 判据与口径（与主表一致）

| 项 | 规定 |
|---|---|
| 尺子 | `ruler_s2_amc_5000_units.txt`（5 000 units），CPU 基线 **11 565 432** |
| 被测产物 | **e37–e40 四轮等权 SWA**（不取单 checkpoint）|
| 训练 | 40 轮恒定 1e-3、batch 16、seed 20261105、`--no-val --select-on none`、每轮快照 |
| 唯一变量 | `--train/--val` 指向的数据集；架构/损失/日程/种子全部相同 |
| 记录 | bundle 的 `BUNDLE_FILES`、sidecar（`s_llr`/`a_noise`/`b_noise`）、CSV 与日志一并归档 |

**⇒ 通用 argv**（只改 `--train/--val`）：

```bash
train_depth3.py --train data/datasets_s2w2v<N> --val data/datasets_s2w2v<N> \
  --out runs/d3_s2w2v<N>_c32b18dense_e2e-cond-norep-sw2s3-dskip-entry-<se|sealloc>_e40 \
  --modulation QPSK --modcond --no-reporting-heads --c-hid 32 --blocks 18 --layout spatial \
  --dense-blocks --dense-skip-entry [--se --se-squeeze alloc] \
  --scale-init 0.03 --snr-weight 2 --snr-sigma 3 --loss-norm bits --smooth-k 0 \
  --epochs 40 --snapshot-every 1 --batch 16 --workers 6 --max-val 1000 \
  --no-val --monitor-every 10 --bler-samples 0 --select-on none \
  --seed 20261105 --lr 1e-3 --resume
```

---

## 2. ★★★ 排行榜（按尺子 self 降序，5 000 units）

| # | 臂 | 语料（样本）| 注意力 | 尺子 self | vs CPU | ★ 分桶 self（vs 全带）| 机器 | 日期 |
|---|---|---|---|---|---|---|---|---|
| **1** | ★★★★ **Ce＋B ＋ 掩码 SE**（`--se --se-squeeze alloc`；★ **恒定 LR 1e-3、40 轮**）| **s2w2v1（532 426）** | 掩码 SE | ★★★★ **11 937 992** | ★ **+3.22%** | —（e40 分桶未跑）| 211 | 2026-12-06 |
| **2** | ★★ **Ce＋B ＋ 掩码 SE**（同配方；★ **恒定 LR 1e-3、40 轮**）| **s2w2v2（133 316，v1 的 1/4 分层子集）** | 掩码 SE | ★★ **11 734 216** | +1.46% | ★ **11 652 152（−0.70%；+0.75% vs CPU）** | 126 | 2026-12-05 |

★ **#1 的全腿（203，1102a 原始采集 50 000 单元）**：★ **117 704 384（+3.14%，OK 42 005 / 50 000）**，CPU 114 122 976（40 810）；★ **尺子 5 000 子集在通腿中 = 11 937 992，与独立尺子跑完全一致** ⇒ 尺子对本模型无偏；分宽度（全腿）：**256QAM 4–8 +2 298 624（+5.18%）**、**256QAM ≤3 +297 456（+2.28%）**、**QPSK >24 +870 792（+3.25%）**，其余 16QAM/64QAM 窄带基本持平（详见 memo §137）。

★ **分桶列**：运行时分桶（bundle 带 `buckets/base_w{108..540}`）对同一把 5 000 尺子的结果；括号内是「分桶 − 全带」的相对差。★ **#2 的分桶 = 11 652 152**（2026-12-05 203，`SeAllocV2_e40swa_bucket`，耗时 38 min）：4–8 PRB −2.28%、2 PRB +8.11%，净 −0.70%（memo §134）。★ **#1 的 e40 分桶尚未跑**，先留空。

**⇒ 两条的差（同架构、同种子、同轮数，唯一变量 = 数据量 4×）**：★ **+203 776 bit（+1.76 pp）** ——
远超尺子 ~0.5 pp 的分辨率 ⇒ **在这条语料线上，数据量是比架构更硬的杠杆**。

---

## 3. 与主表的参照（不参与本表排名）

| 臂 | 语料（样本）| 注意力 | 尺子 | vs CPU | 与本节 #1 的差 |
|---|---|---|---|---|---|
| #18（主表）| w2v3c（183 624）| global SE | 11 856 112 | +2.51% | **−81 880（−0.71 pp）** |
| #5（主表，80 轮衰减）| w2v3c（183 624）| global SE | 11 937 280 | +3.22% | **−712（−0.01 pp）** |
| #1（主表，36 块＋120 轮衰减）| w2v3c（183 624）| SE | 11 983 424 | +3.62% | **−45 432（−0.39 pp）** |

⇒ ★★★ 三条读法：
1. **s2w2v1 ＋ 掩码 SE 在 40 轮就追平主表 #5 的 80 轮衰减臂**（−712 bit 即打平）——天花板是靠语料和门控抬起来的，不是靠更长训练；
2. 比同尺寸的 w2v3c ＋ global SE（#18）高 **+0.71 pp**：语料（含 s2_amc 窄带）与掩码归一化合计；
3. 距 36 块 ＋ 120 轮衰减（#1）只差 **0.39 pp**：18 块 ＋ 这套语料已逼近更深模型。

---

## 4. ★ 在跑的臂（跑完自动补入 §2）

| 机器 | run | 语料（样本）| 注意力 | 进度 | 预计 |
|---|---|---|---|---|---|
| **211** | `d3_s2w2v3_…-dskip-entry_e40` | s2w2v3（**550 443**）| **无 SE**（Ce，#22 配方）| 2026-12-06 06:02 起 | ~12-07 08:00 |
| **126** | `d3_s2w2v4_…-dskip-entry-sealloc_e40` | s2w2v4（**137 689**）| 掩码 SE | ★ **失败：e1 起 NaN** | —（产物不可用）|
| **107** | `d3_s2w2v4_…-dskip-entry_e40` | s2w2v4（**137 689**）| **无 SE** | ★ **失败：同样 NaN（已在 e14 停）** | — |

★ **v4 两条失败的原因（2026-12-06 07:30 查清）**：`datasets_s2w2v4/snr_nominal.npy` 里有 **2 个 NaN**（其余字段干净；finite 部分最低 −46.71 dB）。NaN 通过 `--snr-weight`/损失进入梯度 ⇒ **e1 的权重就是 NaN**（快照 e1/e5/e30/e37–e40 全部 221/222 张量非有限），训练日志 `train nan、uncoded BER 0.4995`，尺子测量因此 **OK=0 / 0 bit**（不是导出或运行时的问题）。★ **修复**：把那 2 个 NaN 置为有限下限（如 −46.7 或 1st percentile），或过滤这 2 个样本后重跑；两条 v4 run 都需重跑（~17 h/条）。

⇒ 这三条到齐后，本节可补齐两个正交维度：
- **v3 vs v1**（同量级 ~550k、语料不同）：把"语料组成"从"数据量"里分出来；
- **v4 ＋ SE vs v4 无 SE**（同语料、同量级）：单独隔离**注意力**的贡献。

---

## 5. 语料清单（口径速查）

| 语料 | 样本 | 抽取规则 | 位置 |
|---|---|---|---|
| `datasets_s2w2v1` | **532 426** | s2_amc ＋ w2，按 PRB×SNR×qm×iterations 每格 3× 配额，manifest seed 20261204 | 211 |
| `datasets_s2w2v2` | **133 316** | v1 的分层 1/4 子集（`fraction 0.25`，strata 1764）| 126（211 也有）|
| `datasets_s2w2v3` | **550 443** | w2 ＋ s2_amc 独立抽取（`floor 2000`、`cap_256qam_4_8_2030 20000`）| 211 |
| `datasets_s2w2v4` | **137 689** | w2 ＋ s2_amc 独立抽取（`budget 137718`、`floor 500`、`cap_256qam_4_8_2030 5000`）| 211／126／107 |

---

## 6. 归档（可复现的最小集合）

| 臂 | bundle | BUNDLE_FILES | sidecar | CSV／日志 |
|---|---|---|---|---|
| s2w2v1 ＋ SE | `SeAllocV1_e40swa`（203）| `3233479e…` | `s_llr=20 a_noise=4 b_noise=-1` | `ruler_SeAllocV1_e40swa.csv/.log`；本机 `~/ai_depth3/measure_20261127/` |
| s2w2v2 ＋ SE | `SeAllocV2_e40swa`（203）| `b7446e63…` | 同上 | `ruler_SeAllocV2_e40swa.csv/.log` |
| 训练 run | 211：`d3_s2w2v1_…-sealloc_e40`；126：`d3_s2w2v2_…-sealloc_e40` | — | — | 各机 `runs/<同名>/`（含 40 个快照）|
