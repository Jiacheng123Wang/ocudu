# 门控链路测量 runbook：在固定尺子上量交付比特

> **用途**：从一个 `.keras` 模型出发，产出"它比经典链好还是差、差多少、在哪些格子上"的**可复现**结论。
> **口径固定**：尺子 `ruler_s2_amc_5000`（5 000 个未按 CRC 过滤的接收）、指标**交付比特**、统计**配对**。
> **本文是操作的唯一入口**；方法论与事故史见 `depth3_llr_ai/corpus_to_training_to_measurement_db_manual.md` §10（指针）、
> `depth3_llr_ai/depth3_gate_and_model_pk.md`（结果与逐节分析）、`depth3_llr_ai/depth3_llr_ai_design_and_implementation.md` §16–§17（为什么这么量）。
> **实测日期**：2026-11-04（广州，回放机 203 ＝ `192.168.0.228`）。

---

## 0. 一分钟版

```bash
# ① 恢复尺子并校验（10 000 个文件必须全 OK）
cd ~/dev/ocudu/lib/phy/upper/ai_signal_processors/test
cat ruler_s2_amc_5000.tar.gz.part* > /tmp/ruler.tar.gz && tar -xzf /tmp/ruler.tar.gz -C /tmp
mkdir -p /tmp/rv && ln -sfn "$PWD/ruler_s2_amc_5000_corpus" /tmp/rv/corpus
(cd /tmp/rv && shasum -a 256 -c "$OLDPWD/ruler_s2_amc_5000_SHA256SUMS")   # 10 000 × OK

# ② 模型 → Core ML（在 Apple Silicon 上做；x86 与 Linux 做不了）
train_depth3.py --export-only <模型>.keras --export-probe /tmp/m.mlpackage \
  --modcond --layout spatial --modulation 256QAM --c-hid <32|128> --blocks 18 --snr-range 0,48
xcrun coremlcompiler compile /tmp/m.mlpackage <bundle 目录>/
calibrate_depth3.py --model <模型>.keras --data <与模型同分布的 monitor>.npz \
  --cond --layout spatial --samples 60 --write-scales <bundle 目录>

# ③ 跑一条臂（回放机；串行、PURE、每单元一进程）
python3 run_arm_ext.py --arm ai --bundle <bundle>.mlmodelc --units ruler_s2_amc_5000_units.txt \
  --corpus /tmp/rv/corpus --out <臂>.csv --logs logs_<臂> --tmp tmp_<臂> --warmup 0 --guard 1

# ④ 算分（在开发机上）
python3 analyze_e17_1104.py     # 模板；换 ARMS 列表即可
```

---

## 1. 尺子：`ruler_s2_amc_5000`

### 1.1 它是什么

| 项 | 值 |
|---|---|
| 内容 | **5 000 个接收单元**，每个两份文件：`<unit>.txt`（PDU 侧车）＋ `<unit>.bin`（接收网格）|
| 来源 | 腿 `s2_amc_ping_1102a`（2026-11-02 采集，50 000 个捕获），**均匀随机抽 5 000、seed 20261102、不按 CRC 过滤** |
| 构成 | 约 **69% 经典链能解、31% 不能**；256QAM 约占 38% |
| 归档位置 | **`lib/phy/upper/ai_signal_processors/test/`**（仓库内）|
| 归档内容 | `ruler_s2_amc_5000_units.txt`、`_index.csv`、`_clean_cpu.csv`、`_clean_ai.csv`、`_corpus/`（10 000 文件）、`_SHA256SUMS`（10 000 条）、分片 tar（`part00` 90 MB ＋ `part01` 69 MB）、`materialise.sh`、`HOW_TO_RESTORE.md` |

### 1.2 为什么只有 `.txt` 与 `.bin`

`ul_chain_replay <base>` 只打开 `<base>.txt` 与 `<base>.bin`。采集目录里另有 `_h.bin`（逐符号信道）与 `_ce.txt`（估计器标量），
那是**分析的产物、不是重放的输入**。官方测试集也是每单元只有这两份。

### 1.3 怎么还原（两条路，任选其一）

```bash
cd ~/dev/ocudu/lib/phy/upper/ai_signal_processors/test

# 方式一（推荐，不依赖语料）：从分片 tar 还原
cat ruler_s2_amc_5000.tar.gz.part* > /tmp/ruler.tar.gz
shasum -a 256 /tmp/ruler.tar.gz        # 期望 2431dc6dea9d1e8778b5fa93…
tar -xzf /tmp/ruler.tar.gz -C /tmp     # → /tmp/ruler_s2_amc_5000/corpus/（10 000 文件）

# 方式二（需要原始捕获还在）：从语料重建
./materialise.sh /Volumes/T7_Corpus/corpus/s2_amc_ping_1102a /tmp/ruler_s2_amc_5000/corpus
```

### 1.4 校验（**必须做，10 000 条全 OK 才算对**）

`SHA256SUMS` 里的路径是 `corpus/<unit>.<ext>`，所以要在**含 `corpus/` 的目录**里校验。归档里解压出来的目录叫
`ruler_s2_amc_5000_corpus/`（被 `.gitignore` 排除），因此用一个临时目录做软链即可：

```bash
mkdir -p /tmp/rv && ln -sfn <解压出的 corpus 目录> /tmp/rv/corpus
(cd /tmp/rv && shasum -a 256 -c <仓库>/ruler_s2_amc_5000_SHA256SUMS)
# 实测（2026-11-04）：10 000 条全部 OK，耗时 3.7 s
```

### 1.5 ★ 本次核实：我们历次回放用的就是这把尺子

| 文件 | sha256 前 24 位 | 结论 |
|---|---|---|
| 归档 `ruler_s2_amc_5000_units.txt` | `47dcad0d742d0d55ff67358f` | ★ **与每次回放日志里记的 `UNITS_SHA` 完全相同** |
| 归档 `_clean_cpu.csv` | `17300b0b67e3155057b453f5` | ★ 与 `exp_bits_1102/clean_cpu.csv` 相同 |
| 归档 `_clean_ai.csv` | `5a2ed5bf7cb5163f6087476c` | ★ 与 `exp_bits_1102/clean_ai.csv` 相同 |

**⇒ 所以"旧的临时副本"和这把归档尺子是同一批数据** ✓。但从现在起**只认归档**：回放前按 §1.4 校验，
回放用 `--corpus /tmp/rv/corpus`（或任何通过校验的副本），并在日志里记 `UNITS_SHA`。

---

## 2. 口径：交付比特，不是块数

```
交付比特 = Σ_{crc=OK 的块} (tbs_bytes × 8)
块率     = crc=OK 的块数 / 5 000            ← 只作对照，不要用它下结论
```

**为什么不用块数**：块的大小差三个数量级。在本尺子里，**≥500 字节的块只占块数的 33.8%，却贡献 54.4% 的比特** ——
按块计数会系统性低估大块（大块正是高阶调制与宽分配的产物）。

**为什么要不按 CRC 过滤**：旧口径用的是 dump 的 `crc=OK` 子集，那是**经典链**跑出来的 ⇒ 经典链在它上面 100% 是**构造使然**，
不是测量。这把尺子对整个 50 000 总体抽样，两条臂看同一个无偏样本。

---

## 3. 四条硬要求（缺一条，结论就不成立）

| # | 要求 | 为什么 |
|---|---|---|
| **1** | **`OCUDU_DEPTH3_FALLBACK=none`（PURE）** | 否则网络拒收/放弃的单元会被经典链接手，两条臂不再独立 |
| **2** | **`depth3_scales.txt` 与 bundle 同目录** | 缺了会静默退回默认标定，比较变成"模型 vs 默认标定" |
| **3** | **每单元一进程、串行** | 两个 replay 并发会互相覆盖信道数据（实测出现 −36 dB 的 SINR，结论符号翻转）|
| **4** | **守卫：每单元前查有没有第二个 replay** | 同上；而且**守卫必须先被看到真的触发过**再用 |

`run_arm_ext.py --guard 1` 实现了 1/3/4；`OCUDU_DEPTH3_FALLBACK=none` 由脚本设置。**2** 靠你把 scales 放对位置。

> ★ **2026-11-28 补充（全腿与尺子共存）**：全腿队列用 **`nice 20`**，★ **不要加 `taskpolicy -b`**
> —— 实测后台 QoS 让全腿慢 **4.1×**（607 → 148 ms/单元；1102a 从 ~2 h 变成 **7 h 46 m**，多半是 OneDrive /
> fileproviderd 同时在跑 I/O，BG 把回放的读盘压到队尾）；
> ★ **防冲突靠暂停协议**：跑尺子/探针前必须执行 `~/ai_depth3/bin/fullleg_pause.sh`（SIGSTOP 全腿 python，
> 并等当前单元的 replay 退出），跑完再 `~/ai_depth3/bin/fullleg_resume.sh`。理由同第 3 条：**并发 replay 会污染
> 信道数据** ⇒ **必须显式冻结**，不是靠降优先级。脚本本体在 `work_tmp/measurement/fullleg_pause.sh` / `fullleg_resume.sh`。

---

## 4. 准备一台回放机

| 需要 | 说明 |
|---|---|
| `ul_chain_replay` | Metal 构建：`build/lib/phy/upper/channel_processors/metal/ul_chain_replay`（★ 记 sha256）|
| 尺子 | 按 §1.3 还原、§1.4 校验过的 `corpus/` 与 `units.txt` |
| `run_arm_ext.py` | 从任意一次测量的目录里拷（它在仓库外，属于测量工具）|
| bundle ＋ scales | 见 §5 |
| 磁盘 | 每臂的 CSV 约 1 MB；临时目录 `tmp_*` 会写每单元的中间文件（可清）|

**机器**：2026-11-04 用的是 **203（M2，广州 `192.168.0.228`）**；香港时期同机在 `192.168.31.203`。

---

## 5. 把模型变成 `.mlmodelc`

**必须在 Apple Silicon 的 macOS 上做**（x86 与 Linux 没有 `coremlcompiler`）。

```bash
cd ~/dev/ocudu/lib/phy/upper/ai_signal_processors/depth3/ai_train
PY=~/ai_ce_work/venv/bin/python

# ① 导出 fp16 部署图（--export-only 从 .keras 读架构，所以只给与架构有关的开关）
$PY train_depth3.py --export-only <模型>.keras --export-probe /tmp/m.mlpackage \
    --modcond --layout spatial --modulation 256QAM --c-hid <32|128> --blocks 18 --snr-range 0,48
# 期望输出：wrote the fp16 deployment graph to /tmp/m.mlpackage (input [1, 612, 14, 16], depth3_nsc=612)

# ② 编译
xcrun coremlcompiler compile /tmp/m.mlpackage <bundle 目录>/

# ③ 标定（与模型同分布的 monitor 最好；60 个样本够）
$PY calibrate_depth3.py --model <模型>.keras --data <monitor>.npz \
    --cond --layout spatial --samples 60 --write-scales <bundle 目录>
# 期望：chosen S_llr = 20（平台期上）、写出 depth3_scales.txt（s_llr / a_noise / b_noise）
```

**要记下来的声明**（`metadata.json`）：`depth3_layout`、`depth3_qm_set=2,4,6,8`、`depth3_head_stride`、
`depth3_nsc=612`、`depth3_snr_range`，以及输入/输出形状。

> ★ 标定用的 monitor 应当与**模型的训练分布**一致。2026-11-04 那两条 c128（256QAM 语料）用的是
> `e17_monitor.npz`，`s_llr` 仍落在 **20**（与其他臂相同）⇒ 结论对 sidecar 不敏感。

---

## 6. 跑一条臂（AI）

```bash
cd <测量目录>          # 里面放 units.txt、run_arm_ext.py、bundle 的路径由 --bundle 给
python3 run_arm_ext.py --arm ai \
  --bundle   <bundle>.mlmodelc \
  --units    ruler_s2_amc_5000_units.txt \
  --corpus   <通过校验的 corpus 目录> \
  --out      <臂>.csv --logs logs_<臂> --tmp tmp_<臂> \
  --warmup 0 --guard 1
```

**CSV 字段**：`unit,arm,rc,wall_s,status,crc,tbs_bytes,tbs_bits,result_line,arm_line,timeout`。
**成功判据**：`status=OK` 且 `crc=OK`；`rc≠0` 的行代表该单元重放失败（不是"解码失败"）。

**开跑前把环境写进日志**（这是可复现的唯一凭据）：

```bash
{
  echo "START $(date '+%F %T %Z')"; echo "HOST $(hostname)"
  echo "UNITS_SHA $(shasum -a 256 units.txt | awk '{print $1}')  count $(grep -c . units.txt)"
  echo "BIN_SHA $(shasum -a 256 "$BIN" | awk '{print $1}')"
  echo "BUNDLE $BUNDLE"
  echo "BUNDLE_FILES $(cd "$BUNDLE" && find . -type f | sort | xargs shasum -a 256 | shasum -a 256 | awk '{print $1}')"
  echo "SIDECAR $(cat "$BUNDLE"/../depth3_scales.txt | tr '\n' ' ')"
  echo "OTHER_REPLAYS $(ps -axo command | grep -F "$BIN" | grep -v grep | wc -l)"
} > run_<臂>.log 2>&1
```

**耗时**：5 000 单元 ≈ **23–25 分钟**（中位 0.27 s/单元，串行）。

---

## 7. 跑经典链（参照）

```bash
ul_chain_replay <unit> --out /tmp/c --metal --phy_pipeline gpu --pusch_receiver_backend classic
```

**已有 `clean_cpu.csv` 时不要重跑**：它就是这把尺子的经典链参照答案（sha256 `17300b0b…`），
只有当你改了二进制、改了 `corpus`、或要验证它时才重跑。

> ★ **二进制哈希要一致**：不同构建之间可能差在"1-PRB 单元算不算"这种地方。2026-11-04 用的
> `ul_chain_replay` sha256 是 `d785f039a2f8bab0…`（会算 5 个 1-PRB 单元）。**换二进制就要在报告里注明**。

---

## 8. 算分

### 8.1 汇总表

| 列 | 算法 |
|---|---|
| 交付比特 | `Σ tbs_bits`（`status=OK` 的行）|
| 块率 | `count(status=OK) / 5000` |
| bits/单元 | 交付比特 / 5 000 |
| bits/s | 交付比特 / `Σ wall_s`（**只作同批次相对值**）|
| 中位耗时 | `median(wall_s)` |

### 8.2 置信区间与配对检验

```python
# 有放回重采样：每遍"抽 5 000 次"（不是"取那 5 000 个"），对每遍重算总差，取 2.5/97.5 分位
rng = random.Random(20261102)
d = [bits[a][u] - bits[b][u] for u in units]
reps = sorted(sum(d[i] for i in rng.choices(range(len(d)), k=len(d))) for _ in range(2000))
ci = (reps[50], reps[1949])

# McNemar（连续性校正、双侧）：只用判决不一致的单元
x = #{a 解出、b 没解出}; y = #{b 解出、a 没解出}
z = (abs(x - y) - 1) / sqrt(x + y); p = erfc(abs(z)/sqrt(2))
```

**读法**：CI 跨 0 且 p 大 ⇒ **"没有证据说两条臂不同"**，不是"证明相等"（本尺子的分辨率约 ±2.8%）。

### 8.3 分解

按 **调制**（QPSK/16QAM/64QAM/256QAM）与**宽度**（`<=3`、`<=8`、`<=24`、`>24` PRB）各算一次交付比特差值 ——
这是唯一能指出"强在哪、弱在哪"的视角。尺子的单元表里带 `mod` 与 `alloc_nof_rb`。

**模板**：`~/ai_depth3/exp_bits_1102/analyze_e17_1104.py`（换 `ARMS` 列表即可复用；含 bootstrap、McNemar、按调制分解）。

---

## 9. 归档：一次测量要留下什么

| 产物 | 位置（2026-11-04 的做法）|
|---|---|
| 逐单元 CSV | `~/ai_depth3/exp_bits_1102/<臂>.csv`（开发机）＋ 回放机 `<测量目录>/<臂>.csv` |
| 运行日志（含 UNITS_SHA/BIN_SHA/BUNDLE_FILES/SIDECAR）| 回放机 `<测量目录>/run_<臂>.log` |
| 分析报告 | `~/ai_depth3/exp_bits_1102/report_<批次>.md` |
| 模型与 bundle | `~/ai_depth3/gate_ai_models/`（Keras 与 `.mlmodelc` 分开放，见该目录 `MANIFEST.md`）|
| 结论 | `doc_chinese/depth3_llr_ai/depth3_gate_and_model_pk.md`（追加成节）|

**一个测量"可复现"的最低要求**：能拿 `UNITS_SHA` 找回尺子、拿 `BIN_SHA` 找回二进制、拿 `BUNDLE_FILES` 找回模型、
拿 `SIDECAR` 找回标定。

---

## 10. 已做过的测量（**示例**；权威结果不在这里）

> ★★★ **本文件只管"怎么量"，不记 PK 结果。** 下面这张表是**本批（2026-11-04）留下的例子**，
> 用来说明"结果长什么样、该看哪几列"；**新增的臂不再往这里加** ——
> **所有 PK 结果只进 `doc_chinese/depth3_llr_ai/depth3_gate_and_model_pk.md`** ✓



| 臂 | 模型 | 交付比特 | vs CPU | 结论 | 出处 |
|---|---|---|---|---|---|
| 经典链 | — | **8 933 800** | — | 参照 | §37 |
| E4 | c32/18 | 8 844 864 | −1.00%（CI 含 0，p=0.108）| 与 CPU 打平 | §37 |
| E17 | c32/18 | 8 947 360 | +0.15%（CI 含 0，p=0.376）| 与 CPU 打平 | §40 |
| W2-cond | c32 条件化（两段）| 7 245 496 | **−18.90%** | 明确落后 | §39–§40 |
| W2-c128（第 6 轮）| c128 条件化（两段）| **9 642 152** | **+7.93%** | 唯一超过经典链 | §43 |
| W2-c128（第 9 轮）| 同上 | 9 377 648 | +4.97% | 过拟合，比第 6 轮差 | §43 |
| 60 轮 c32（第 13 轮）| c32 条件化（一路到底）| 8 190 840 | −8.32% | 差距全在 256QAM×窄带 | §45 |
| c128_e17 | c128（99 097 样本）| 8 603 720 | **−3.69%** | 不如经典链 | 本文件 §11 |
| **c128_e17_40k** | c128（43 523 样本）| ★ **10 224 160** | ★★ **+14.44%** | ★★ **目前最强臂** | 本文件 §11 |

---

## 11. 示例：2026-11-04 的一批（两条广州模型）

> ★★ 本节是**完整走一遍的示例**（模型 → bundle → 标定 → 回放 → 算分 → 归档）。
> **它的数字已归档在 PK 文档 §46**；此处保留，是为了让照着做的人看到每一步的产物长什么样。

**模型**：广州两台各训完一条 c128（256QAM 语料，99 097 vs 43 523 样本；`--modcond --layout spatial --c-hid 128 --blocks 18`）。
**存放**：`~/ai_depth3/gate_ai_models/keras/c128_e17.keras`、`…/c128_e17_40k.keras`（详见该目录 `MANIFEST.md`）。

| 项 | c128_e17 | c128_e17_40k |
|---|---|---|
| 训练机 | 221（i7-9750H）| 106（Xeon 8C/16T）|
| best epoch | 5（val 0.08853 / BER 2.855%）| 9（val 0.08587 / BER 2.816%）|
| 导出 | `--export-only … --modcond --layout spatial --c-hid 128 --blocks 18 --snr-range 0,48` → 输入 `[1,612,14,16]` ✓ | 同左 |
| 标定 | `s_llr=20 / a_noise=4 / b_noise=-1`（e17_monitor，60 样本）| 同左 |
| 回放 | 203（`192.168.0.228`）、`BIN_SHA d785f039…`、串行、guard=1 | 同左 |
| 起止 | 2026-11-04 21:45:22 → 22:08:39 | 22:08:39 → 约 22:32 |

**结果**（同一把尺子、5 000 单元、串行、PURE、`BIN_SHA d785f039…`；CSV 在 `~/ai_depth3/exp_bits_1102/`）：

| 臂 | 块 | 块率 | 交付比特 | vs CPU | bits/单元 | 中位耗时 |
|---|---|---|---|---|---|---|
| CPU 经典链 | 3 465 | 69.30% | 8 933 800 | — | 1 786.8 | 210 ms |
| `c128_e17`（99 097）| 3 375 | 67.50% | 8 603 720 | **−3.69%** | 1 720.7 | 242 ms |
| ★ `c128_e17_40k`（43 523）| 3 802 | **76.04%** | ★ **10 224 160** | ★ **+14.44%** | 2 044.8 | 270 ms |

- `c128_e17_40k − CPU`：**+1 290 360**，CI **[+1 130 360, +1 457 544]**，McNemar **409 : 72**，p = **5.6×10⁻⁵³**
- `c128_e17 − CPU`：−330 080，CI [−486 680, −161 080]，200 : 290，p = 5.8×10⁻⁵
- `c128_e17_40k − W2-c128(第 6 轮)`：**+582 008**，CI [+471 584, +690 456]，310 : 52，p = 1.4×10⁻⁴¹

**按调制**（交付比特）：256QAM 上 40k 臂 **4 540 840**（CPU 3 276 344、W2-c128 4 034 392）⇒ **全部优势来自 256QAM**；
QPSK 2 909 336（CPU 2 880 016）、64QAM 持平、16QAM −5 928。**分析**：`report_e17_1104.md`；**结论**：`depth3_gate_and_model_pk.md` §46。

---

## 11.5 ★★★★★ HARQ 重传：能力已经存在，**但当前这把尺子测不了**（2026-11-05）

**(a) ★★★ 一个必须先纠正的判断**

**⇒ 用户提的判断是对的**：CPU 不是"解不出重传"，而是**回放里没有做软比特合并** ✓
**⇒ 回放器**本来就有这个能力：`--also <base> … --harq-chain` ——
"replays several transmissions of ONE HARQ process through ONE processor, so a retransmission combines with
the earlier soft bits"（`ul_chain_replay.cpp` 第 591 行）✓
**⇒ ★★ depth3 也不需要改网络**：链式接收机由**同一个后端工厂**创建（第 1332–1338 行）⇒ AI 臂的 LLR 走**同一条合并路径** ✓

**(b) ★★★★ 但**为什么不能在这把尺子上直接测**

**⇒ 回放器自己写明了危险**（第 465–470 行）：重传单独回放时，软缓冲是空的，
**decoder 会输出"零字"（null word），而零字同时通过 LDPC syndrome 与 CRC-24A** ⇒
**会报 `crc=OK`，但那是 5 763 个零字节的假成功** ⇒ 建在这种判决上的比较"什么也没比较" ✓
**⇒ 这也是为什么我们的尺子上那 43 个重传是 `cannot reserve a receive buffer`（直接拒绝）而不是假 OK** ✓

**⇒ 真正的障碍是**采样方式**：尺子的单元是**孤立的随机样本** ✓
实测（`ruler_s2_amc_5000` 内 439 个重传）：
- 能按 `(rnti, harq_id)` 找到更早首传的：**423 个** ✓
- 但**槽位间隔中位数 = 80 槽**（最小 1、最大 7 411）✓
- 而回放器的软缓冲 `expire_timeout_slots = **16**` ⇒ **只有 5.2%（22/423）在有效期内** ✗
- 且 `harq_id` 会被**不同 TB 复用** ⇒ 单看 sidecar **无法确认配对**是同一个 TB ✗

**(c) ★★★ 要测 HARQ，需要一把**新尺子**（时序尺子，而不是随机单位）**

| 项 | 做法 |
|---|---|
| 采样方式 | ★ **连续槽位**（同一 UE 的一段连续捕获，覆盖 1 次首传 + 1–3 次重传），**不是**随机抽单元 |
| 回放方式 | `--also <首传> --also <重传1> … --harq-chain`，**一个进程跑完整条链** |
| 软缓冲有效期 | 与**真实 UL HARQ RTT** 一致（当前 16 槽，实测重传间隔中位 80 槽 ⇒ 需核对 gNB 配置）|
| 两条臂 | 都必须用 `--harq-chain`；否则一条有合并、一条没有，比较无意义 |
| 指标 | 仍然**交付比特**；分母里现在包含重传（约 **9%** 的捕获）|

**(d) ★★ 当前口径下的结论**

**⇒ 现在所有"CPU vs depth3"的数字，**分母都不含重传的有效业务量**（那 8.78% 是 0 比特）✓
**⇒ 所以 +13.39% / +20.32% 这类数字描述的是"**首传**上的增益"，**不含 HARQ 合并带来的收益** ✓
**⇒ 这不是错误，是**口径**：报数时必须说清是"首传口径"还是"含 HARQ 口径" ✓

**(e) ★★★★ 那 43 个重传的 RV 分布（2026-11-05 19:20 实测）**

| RV | 个数 | 占比 |
|---|---|---|
| rv0 | 2 | 4.7% |
| rv1 | 6 | 14.0% |
| ★ **rv2** | ★ **31** | ★ **72.1%** |
| rv3 | 4 | 9.3% |

**RV × 调制**：

| 调制 | rv0 | rv1 | rv2 | rv3 |
|---|---|---|---|---|
| QPSK | 2 | 6 | **17** | 3 |
| 16QAM | 0 | 0 | 1 | 0 |
| 64QAM | 0 | 0 | 0 | 1 |
| **256QAM** | 0 | 0 | ★ **13** | 0 |

**⇒ ★★★ 三个含义**：

1. ★★ **这套流量几乎只用 rv2 重传**（72%）—— 即 **增量冗余（IR）**，不是追尾合并（Chase）✓
2. ★★★ **rv2 不是自解码的版本**（自解码的是 rv0/rv3）⇒ **单独收到 rv2 必然解不出**，
   这正是三条臂在 43 个重传上都是 **0 比特**的原因 —— 不是"网络不行"，是**缺了前一次的软比特** ✓
3. ★★ 这 43 个在整把尺子里有 41 个能找到首传，但**槽位间隔中位 230 槽**（缓冲只活 16 槽），
   **只有 2 个在有效期内** ⇒ **即便开 `--harq-chain` 也合并不了这几个** ✓

## 12. 常见坑

| 坑 | 症状 | 避免 |
|---|---|---|
| 忘了 `OCUDU_DEPTH3_FALLBACK=none` | AI 臂的数字"变好"，其实是经典链在帮忙 | 用 `run_arm_ext.py`，它设了 PURE |
| scales 不在 bundle 旁 | 静默用默认标定 | 开跑前 `SIDECAR` 那一行必须非空 |
| 两个 replay 并发 | 出现 −36 dB 的 SINR、结论符号翻转 | 串行 ＋ `--guard 1` |
| 用 dump 的 `crc=OK` 子集当尺子 | 经典链 100% | 用本尺子（未过滤）|
| 用块数下结论 | 大块被低估 | 用交付比特 |
| 重采样写成"取那 5 000 个" | CI 恒为 0 宽 | 每遍**抽 5 000 次**（有放回）|
| 换了二进制不记录 | 1-PRB 单元算不算会变 | 记 `BIN_SHA` |
| 校验 SHA256SUMS 时目录结构不对 | 一条都不 OK | 在含 `corpus/` 的目录里校验（§1.4）|
| 用 x86/Linux 导 Core ML | 没有 `coremlcompiler` | 回 Apple Silicon |
| 以为跑的是桶 / 全带 | 同一 bundle 两种口径混用；SE 模型桶掉 13.2% | 记 `OCUDU_DEPTH3_BUCKETS` 与 `narrow-band buckets bound` 行（§14.7）|

---

## 13. 一页速查

```bash
# 尺子
cd ~/dev/ocudu/lib/phy/upper/ai_signal_processors/test
cat ruler_s2_amc_5000.tar.gz.part* > /tmp/ruler.tar.gz && tar -xzf /tmp/ruler.tar.gz -C /tmp
mkdir -p /tmp/rv && ln -sfn /tmp/ruler_s2_amc_5000/corpus /tmp/rv/corpus
(cd /tmp/rv && shasum -a 256 -c "$OLDPWD/ruler_s2_amc_5000_SHA256SUMS")     # 10 000 OK

# 模型 → bundle
train_depth3.py --export-only M.keras --export-probe /tmp/m.mlpackage \
  --modcond --layout spatial --modulation 256QAM --c-hid 128 --blocks 18 --snr-range 0,48
xcrun coremlcompiler compile /tmp/m.mlpackage B/
calibrate_depth3.py --model M.keras --data monitor.npz --cond --layout spatial --samples 60 --write-scales B/

# 分桶/全带（§14.7）：unset 且 bundle 有 buckets/ → 分桶；要全带就显式关掉
OCUDU_DEPTH3_BUCKETS=none python3 measure_arm.py ...   # 全带（推荐，最不容易错）

# 回放（回放机）
python3 run_arm_ext.py --arm ai --bundle B/M.mlmodelc --units ruler_s2_amc_5000_units.txt \
  --corpus /tmp/rv/corpus --out arm.csv --logs logs_arm --tmp tmp_arm --warmup 0 --guard 1

# 算分（开发机）
python3 analyze_<批次>.py
```

---

## 14. ★★★★★ 2026-11-06 起的**标准测量流程**：三种尺度 × 两台主机

> **分工（用户 2026-11-06 指示）**：
> **本机（Mac）＝主力开发机**，只跑**短任务** ⇒ ★ **探针（2–3 min）**在这里跑；
> **203（M2）＝验收机**，承担 **尺子（5 000）** 与 **全腿（50 000）** ✓
> **两台机器三种尺度都能跑**，命令只差路径（下表给全）。

### 14.1 口径（三张表共用，缺一不可）

| 项 | 值 |
|---|---|
| pipeline | `--phy_pipeline npu`（＝全 CPU PHY ＋ ANE 上的网络；**隐含 `ai` 与 PURE**）|
| 解码器 | `--pusch_ldpc_decoder_type generic`（CPU neon）**必须显式写** |
| fallback | PURE（`npu` 已隐含；回放器若单独跑需 `OCUDU_DEPTH3_FALLBACK=none`）|
| 模式发布 | 回放器**发布** `npu` ⇒ 严格策略生效（2026-11-05 起）|
| 指标 | **交付比特**＝`crc=OK` 的 `tbs_bytes×8` 之和 |
| HARQ | **首传口径**（重传 0 比特，见 §11.5）|

### 14.2 三种尺度的基线（**CPU 链**，来自 dump，已用同二进制复核）

| 尺度 | 单元集 | 基线（交付比特）| 解码 |
|---|---|---|---|
| 探针 | `units_probe_500.txt`（sha `2234aa3f…`）| ★ **1 149 352** | 409/500 |
| 尺子 | `ruler_s2_amc_5000_units.txt`（sha `47dcad0d…`）| ★ **11 565 432** | 4 105/5 000 |
| 全腿 | `tb_s2_amc_ping_1102a` 全部 50 000 | ★ **114 122 976** | 40 810/50 000 |

**⇒ ⚠⚠ 203 探针脚本会打印 `+19%` 之类**：它拿 `~/ai_depth3/clean_cpu.csv`（**旧 gpu 口径**的经典路，500 单元 930 016）
当基线 ⇒ **必须换算到 1 149 352**，否则会把 −3% 读成 +19% ✗

### 14.3 三种尺度 × 两台主机：命令

**共用前置**（每台机器一次）：
```bash
# 探针（Mac 用 ~/ai_ce_work/venv，203 用 ~/venv_tf312；脚本内部按 probe_env.sh 取）
ls ~/ai_depth3/bin/probe_snapshot.sh          # 探针一键脚本
ls ~/dev/ocudu/build/lib/phy/upper/channel_processors/metal/ul_chain_replay   # 回放器
```
```bash
# 尺子/全腿用的通用臂测量脚本（两机同源，路径由参数给）
#   measure_arm.py  <units> <corpus> <bundle.relpath> <out.csv> [decoder]
```

| 尺度 | ★ 本机（Mac，短任务）| ★ 203（验收）|
|---|---|---|
| **探针 500**（2–3 min）| `C32="--c-hid 128 --blocks 18" ~/ai_depth3/bin/probe_snapshot.sh <snap.keras> 500`<br>（c32 模型省略 `C32=`）| `cd ~ && C32="--c-hid 128 --blocks 18" ~/ai_depth3/bin/probe_snapshot.sh ~/ai_depth3/probe/<snap>.keras 500` |
| **尺子 5 000**（Mac 7 min / 203 ~10 min）| `python /tmp/measure_arm.py <units.txt> <corpus> <bundle>/<bundle>.mlmodelc /tmp/ruler_<arm>.csv` | 同左，corpus 用 `~/replay_bits_1102/corpus` |
| **全腿 50 000**（Mac 75 min / 203 ~100 min）| `python /tmp/measure_full.py /tmp/units_50000.txt ~/ai_depth3/corpus/s2_amc_ping_1102a <bundle> /tmp/full_<arm>.csv` | ★ corpus 用 `~/ai_depth3/corpus/s2_amc_ping_1102a`（**2026-11-06 已拷到 203**）|

**⇒ ★★★ 203 上那份全腿采集的范围（用户 2026-11-06 明确）**：
**只拷"探针 500 与尺子 5 000 的母集那一腿"** —— 即 `s2_amc_ping_1102a` ✓
**⇒ 不是**所有腿的采集（全部腿有 60 条、数百 GB）✓
**⇒ 这也意味着 203 上能做的"全腿"就是**这一腿的 50 000 个捕获**，与探针/尺子同源** ⇒ 三者可直接互相对照 ✓

**⇒ ★★ 拷贝校验（2026-11-06 完成）**：两侧均 **200 002 个文件 / 8.6 GB** ✓；
**⇒ 203 上实跑一个单元验证通过**：`cap_10000_15687_17922` ⇒ `mode=npu published, decoder=cpu`，`crc=OK` ✓

**⇒ ★★ 两机结果的一致性已被验证**：同一臂、同一单元集，本机（`3b66bf45`）与 203（`12f55d11`）**逐单元 5 000/5 000 相同** ✓

### 14.4 记录要求（每行都要）

| 字段 | 说明 |
|---|---|
| **规范名** | `d3_<ds>_c<C>b<B>_<recipe>_e<EP>[best]`（见 `model_naming_convention.md`）|
| `mlmodelc` sha | 与 sidecar `artifact` 对得上 |
| **主机 ＋ `BIN_SHA`** | 例：`203 / 12f55d11` |
| `PIPELINE npu`、`DECODER generic` | 缺一不可 |
| 单元集 | 探针 sha `2234aa3f`／尺子 sha `47dcad0d`／全腿 50 000 |
| 结果 | 解码数、交付比特、`vs CPU`（**同表基线**）|
| **分桶/全带** | `OCUDU_DEPTH3_BUCKETS` 的值（unset / none / a,b,c）＋ 启动日志的 `narrow-band buckets bound` / `DISABLED` 行（§14.7）|

### 14.5 已知坑（按踩过的顺序）

| # | 坑 | 表现 | 处置 |
|---|---|---|---|
| 1 | **`--guard 1`** | 探针在另一个回放进程存在时**第一单元就中止**（`GUARD_TRIPPED`）| 等全腿/尺子跑完，或换机器 |
| 2 | **203 的 `run_arm_ext.py` 是旧版**（`--metal --phy_pipeline gpu`）| 新二进制**拒绝** `--metal` ⇒ 探针立即失败 | 用 2026-11-06 之后的版本（`--pipeline npu --decoder generic`）|
| 3 | **203 的 `clean_cpu.csv` 是旧 gpu 口径** | 探针打印 +19% 而真实是 −3% | 一律换算到 §14.2 的 CPU 基线 |
| 4 | **c128 上不了 ANE**（2.8 ms/预测）| 探针/尺子不受影响（离线），**实链**会超时 | 实链飞行用 c32；c128 只做能力上限 |
| 5 | 全腿目录 200 002 个小文件 | `ls cap_*.bin` 报 `Argument list too long` | 用 `find`／Python `os.listdir` |
| 6 | 旧 `rsync --info=progress2` | macOS 自带 rsync 2.6 不支持 ⇒ 打印 usage | 用 `rsync -a` |

### 14.6 2026-11-06 的全腿结果（第一批，供对照）

| 臂（规范名）| 全腿交付比特 | vs CPU | 尺子 | 探针 |
|---|---|---|---|---|
| `d3_w2_c32b18_e2e-cond-norep_e60` | 101 786 864 | −10.81% | −11.68% | −13.1% |
| `d3_e17x40k_c128b18_2st-cond_e9best` | 102 557 416 | −10.13% | −10.84% | −10.0% |

**⇒ ★★ 子集一致性**：把全腿结果按尺子 5 000 切出来 = **10 311 760**（与尺子独立跑**完全相同**）✓
⇒ **尺子对全腿无偏**（差 0.3–0.9 pp），**全腿只在需要排除抽样质疑时跑** ✓

### 14.7 ★★★★★ 分桶 vs 全带：**测量必须记录的口径**（2026-12-01 补）

> **为什么单列**：replay 与空中 gNB **共用同一份后端 PUSCH 链**（`pusch_depth3_receiver_impl`），
> 所以"这次跑的是桶还是全带"由**同一个开关**决定，不是 replay 自己的参数。此前 runbook 没有这一条，
> 同一 bundle 既能跑桶又能跑全带，却没有一行记录 —— 2026-12-01 的 #3/#4/C 对照就是靠临时删 `buckets/` 才分开的。

**开关与优先级**（`pusch_depth3_receiver_impl.cpp:588-660`）：

| 控制 | 行为 |
|---|---|
| ★ **`OCUDU_DEPTH3_BUCKETS=none` / `full` / `0`** | **强制全带**：只用 `.mlmodelc`，所有接收跑 612 |
| ★ **`OCUDU_DEPTH3_BUCKETS=a,b,c`** | 只用**显式列出**的桶文件（逗号分隔；调试/只留某个宽度）|
| **未设置（默认）** | 探测 `<model>.mlmodelc` **同级 `buckets/`** 的 `base_w{108,180,252,324,396,468,540,612}.mlmodelc`；能加载的绑定；**目录不存在/名字不对 → 静默全带** |

`measure_arm.py` **不设置**这个变量：只传 `--model` 路径，环境从 shell 继承：

```bash
# 跑桶（默认）：bundle 目录里带 buckets/
python3 measure_arm.py units.txt corpus B/M.mlmodelc out_bucket.csv

# 跑全带（推荐显式关闭，最不容易错）
OCUDU_DEPTH3_BUCKETS=none python3 measure_arm.py units.txt corpus B/M.mlmodelc out_full.csv

# 等价做法：同一 bundle 拷一份、删掉 buckets/（2026-12-01 的 *_full 做法）
```

**启动日志必须核对**（`measure_arm.py` 的 stderr / gNB 日志）：

| 日志行 | 含义 |
|---|---|
| `narrow-band buckets bound: 108 180 … subcarrier(s); …` | 分桶生效 |
| `narrow-band bucketing DISABLED (OCUDU_DEPTH3_BUCKETS=none)` | 强制全带 |
| `no narrow-band buckets bound (N path(s) tried): every reception uses the full-band bundle` | 没找到桶 → 全带（**静默陷阱**）|

**两个例外**（`pusch_depth3_receiver_impl.cpp:1121`）：`narrow_expert` 与 `early_exit_fast` 都**不走桶**——
窄带专家在这个原型里按主模型的全带几何绑定；Fast/Deep 复用同一几何。只有"单 Deep、无窄带专家"的普通路径才按桶选。

**已验证的对口径结论（2026-12-01，203，1,956 个 256QAM≤8 单元）**：

| 模型 | SE | 全带 | 带桶 | 差 | 差异单元 |
|---|---|---|---|---|---|
| #3 `Ce36_e120d`（36 块）| **无** | 6,186,856 | 6,181,864 | **−0.08%** | 3 个（5 PRB）|
| #4 `depth3_ce120d_1128`（Ce，18 块，已部署）| **无** | 6,169,392 | 6,174,384 | **+0.08%** | 1 个（5 PRB）|
| C（18 块，混合微调）| **有** | 6,186,824 | 5,332,328 | **−13.2%** | 216 个（4–5 PRB）|

**⇒ 规则**：
1. **无 SE 的模型**：桶与全带差 0.08%（1–3 个 5-PRB 边界单元）⇒ **桶可放心用**（与 2026-11-06 的 c32 逐位等价一致）；
2. **有 SE 的模型**：桶可能掉 13.2%（216 个 4–5 PRB 单元、854,496 bit）⇒ **入库/部署前必须先跑这条 1,956 单元对照**；SE 的全局平均是根因，4 PRB 余量救不了；
3. **每一行测量结果都必须记录**：`OCUDU_DEPTH3_BUCKETS` 的值（unset / none / a,b,c）＋ 启动日志的 `bound` / `DISABLED` 行（§14.4 已加该字段）；否则"桶 vs 全带"会再次混在一起；
4. **replay 与 gNB 同口径**：飞行时 `--expert_phy.pusch_receiver_model` 指向带 `buckets/` 的 bundle 就是桶，指向不带的就是全带；判据同上那行日志。

---

## 15. ★★★★★ 2026-11-06：**203 的一级工作目录统一为 `~/ai_depth3/`**

> **规则**：**203 上所有与本工作相关的东西都放在 `~/ai_depth3/` 下面**，不再散落在 `~` 根目录 ✓
> 旧的 `~/gate_data`、`~/probe`、`~/replay_bits_1102`、`~/replay_cap` **已全部移入**（2026-11-06）✓

### 15.1 统一后的布局

| 路径（203）| 内容 |
|---|---|
| ★ `~/ai_depth3/bin/` | **只放包装器 ＋ 主机路径**：`probe_env.sh`（本机路径）与指向仓库的 `*.sh` 包装器 ✓<br>★★ **工具本体在仓库**：`doc_chinese/depth3_llr_ai/work_tmp/`（按用途分：`corpus_pipeline/` `dataset_build/` `measurement/` `analysis/` `training/` `benchmarks/`）（见 §15.3）|
| ★ `~/ai_depth3/gate_ai_models/bundles/` | 所有可用 **`.mlmodelc`**（c32／c128／两段式／E4 等）|
| ★ `~/ai_depth3/replay_bits_1102/corpus/` | **尺子 5 000** 的捕获（20 000 文件）＋ 历史测量 CSV ＋ `run_arm_ext.py` |
| ★ `~/ai_depth3/corpus/s2_amc_ping_1102a/` | **全腿 50 000** 的捕获（200 002 文件 / 8.6 GB）|
| `~/ai_depth3/probe/` | 当前模型快照（`.keras`）与其探针产物 |
| `~/ai_depth3/probe_1105/` | 旧探针产物（`epoch_0050_periodic`；历史）|
| `~/ai_depth3/gate_data/` | 历史模型（`E4.keras`、`E14.keras`、`E17.keras`）与 **attach 数据**（2.7 GB）|
| `~/ai_depth3/replay_cap/` | 小规模捕获样本（`cap40`，历史）|
| `~/ai_depth3/runs/`、`~/ai_depth3/clean_cpu.csv`、`units_probe_500.txt` | 结果与参考 |

**⇒ ★★ 维护 `probe_env.sh` 里的两条路径**（移动后已更新）：
```
CORPUS=$HOME/ai_depth3/replay_bits_1102/corpus
RUN_ARM=$HOME/ai_depth3/replay_bits_1102/e17_1104/run_arm_ext.py
```

### 15.3 ★★★★★ 工具放仓库，数据放 `~/ai_depth3/`（用户 2026-11-06 规则）

| 类别 | 位置 | 理由 |
|---|---|---|
| ★★ **开发工具**（探针、尺子/全腿脚本、飞行包装、备份驱动、宽度扫描…）| ★ **仓库 `doc_chinese/depth3_llr_ai/work_tmp/`（按用途分：`corpus_pipeline/` `dataset_build/` `measurement/` `analysis/` `training/` `benchmarks/`）** | 工具是**代码**：要**可 grep、可版本化**，并和文档放一起 ✓ |
| ★ **大数据/多文件产物**（采集、数据集、dump、bundle、日志）| `~/ai_depth3/`（两台机器各一份）| 这些是**数据**：体积大、文件多，放在仓库外 ✓ |
| ★ **主机差异配置** | `~/ai_depth3/bin/probe_env.sh` | 每台机器的解释器/corpus 路径不同 ✓ |
| **兼容入口** | `~/ai_depth3/bin/*.sh` 是**3 行包装器**，`exec` 仓库里的本体 | 旧命令与旧文档照常可用 ✓ |

**⇒ ★★ 飞行用 `work_tmp/training/fly.sh <腿名> [config] [model] [秒数]`**（★ **腿名第一，且只有它是必填**）：
**console 与文件同时输出**（用 `script` 分配 pty，避免管道缓冲导致"看起来没输出"）；日志落
`~/ai_depth3/flight_logs/<leg>/`；**停止请只按一次 Ctrl-C** 并等 `Stopping...` —— 阶段时延与块表在**退出时**打印，
按第二次会杀掉进程、日志里就没有测量数据了（脚本事后会检查 `[ul_pipeline]` 并警告）✓

**⇒ ★★ 收益（用户指出的）**：`~/ai_depth3` 里有几万个文件，**放脚本会让 grep 变慢且无法版本化** ✓
**⇒ 工具清单见** `doc_chinese/depth3_llr_ai/work_tmp/README.md` ✓

### 15.2 规则

1. ★ **新东西只往 `~/ai_depth3/` 里放**；`~` 根目录不再新增工作目录 ✓
2. ★ 删除任何东西前**先确认不属于上面任何一类**；本工作流**从不自动删除**（用户授权才删）✓
3. ★ 本机（Mac）的对应布局：`~/ai_depth3/` 同样是工作根目录（`probe/`、`corpus/`、`gate_ai_models/`、`exp_bits_1102/`）✓

---

## 16. ★★★★★ 2026-11-14 更新：**203 的现状、今天真正可用的命令、实测计时、三个坑与校验规程**

> §0 与 §3 写于 2026-11-04（广州，203＝`192.168.0.228`）。**今天 203 的地址与可跑通的命令都变了**，以本段为准。

**(a) 现状**

| 项 | 值 |
|---|---|
| ★ 203 地址 | ★ **`192.168.100.105`**（用户 `jiachengwang`，Apple **M2**，8 核）|
| 回放二进制 | `~/dev/ocudu/build/lib/phy/upper/channel_processors/metal/ul_chain_replay`（`BIN_SHA 12f55d11…`）|
| ★ 尺子单元 | ★ `~/ai_depth3/ruler_s2_amc_5000_units.txt`（5 000 行）|
| ★ 尺子语料 | ★ `~/ai_depth3/corpus/s2_amc_ping_1102a`（**200 002 个文件**；`measure_arm.py` 里写死的是
  `~/dev/ocudu/lib/phy/upper/ai_signal_processors/test/ruler_s2_amc_5000_corpus`，已用软链指过去）|
| ★ 测量脚本 | ★ **`~/ai_depth3/measure_arm.py`**（3 个参数：units / model / out.csv）|

**(b) ★ 今天可用的两条命令**

```bash
# 尺子 5 000（回放机 203）
cd ~/ai_depth3
python3 measure_arm.py ~/ai_depth3/ruler_s2_amc_5000_units.txt \
        w2v3c_c32_XLA_e40/w2v3c_c32_XLA_e40.mlmodelc \
        ~/ai_depth3/ruler_<臂>.csv
# 输出一行：ruler_<臂>.csv: n=5000 OK=<k> bits=<K>

# 探针 500（一键：export → compile → calibrate → replay → 打分）
NAME="<臂名>" ~/ai_depth3/bin/probe_snapshot.sh <snapshot.keras | user@host:/path/snapshot.keras> 500
```

★ **bundle 目录必须同时含** `<名字>.mlmodelc` **和** `depth3_scales.txt`（后者由 `calibrate_depth3.py --write-scales` 生成；
探针目录 `~/ai_depth3/probe/<tag>/` 里两样都有，直接 `cp -R` 出来即可）。

**(c) ★ 实测计时（2026-11-14，203 M2）**

| 尺度 | 耗时 | 说明 |
|---|---|---|
| 探针 500 | **约 3 分钟** | ★ 大部分是 **export ＋ coremlcompiler 编译**（~2.5 min），回放 500 单元本身约 1 分钟 |
| ★ 尺子 5 000 | ★ **8 分 42 秒**（e60 实测）| 每单元约 **104 ms**；**不是 1 分钟** |

**(d) ★★★ 三个坑（都真实踩过）**

| 现象 | 原因 | 处理 |
|---|---|---|
| ★ 尺子报 `OK=0 bits=0`，跑满 5 000 单元才暴露 | ★ `measure_arm.py` 的第三个参数必须是 **`.mlmodelc` 的路径**，给**父目录**时静默失败 | 传 `.../x.mlmodelc`，不要传 `.../x/` |
| ★ `run_arm_ext.py` 在 203 上 `ok=0`（§0/§3 的写法）| 当前的 bundle/scales 布局与它期望的不一致 | ★ 今天用 `measure_arm.py`（已验证可复现 PK 数字）|
| AI 臂数字"变好" | 忘了 `OCUDU_DEPTH3_FALLBACK=none`（经典链在帮忙）| `measure_arm.py` 已设 PURE；自己写脚本时要显式设 |

**(e) ★ 校验规程（跑完任何尺子都要做一次）**

1. **复跑一个已知模型**，与 PK 记录逐位比对 —— 今天用 `w2c32_b18_e60`：
   实测 **`OK=3705 / 10 214 096`**，与 PK 的 `10 214 096 / 3 705` **完全一致** ✓；
2. 同一模型跑**两次**，结果必须逐位相同（e40 已复核：`4 099 / 11 490 416` 两次一致）；
3. 记录 `BIN_SHA` 与 `UNITS_SHA`（探针脚本会打印），不同二进制之间**不可直接比较**（见脚本头部注释）。

**(f) 与旧章节的关系**

| 旧内容 | 现状 |
|---|---|
| §0 ③ / §3 的 `run_arm_ext.py --arm ai …` | 保留作参考；**今天改用 `measure_arm.py`** |
| §0 的 203 IP `192.168.0.228` / `192.168.31.203` | ★ **已过时**，现在是 `192.168.100.105` |
| §1.3 从分片 tar 还原尺子 | 仍然有效（不依赖语料）|
| ★ 训练集**不得**含 `s2_amc_ping_1102a` | 见 `corpus_to_training_to_measurement_db_manual.md` **§17**（评测腿保留规则）|

**(g) ★ 2026-11-14 22:30 网段迁移补记（地址全换）**

整个实验室换了网段，旧的 `192.168.100.x` / `192.168.0.228` / `192.168.31.203` **全部作废**：

| 机器 | ★ 新地址 | 备注 |
|---|---|---|
| ★ 本机（Mac，开发/编译）| ★ **192.168.0.231**（2026-11-17 广州）| 探针脚本、coremlcompiler、`ai_ce_work/venv` 都在这 |
| ★ 203（M2，回放机）| ★ **192.168.0.228**（2026-11-17 广州）| ★ **ICMP 被挡，ping 不通但 ssh 正常**；`probe_snapshot.sh`、`corpus/s2_amc_ping_1102a`、`ruler_s2_amc_5000_units.txt` 都在原位 |
| 107（ASUS，3060 Laptop）| **192.168.0.121**（2026-11-17 广州）| 训练机 |
| 126（Lenovo，GTX 1070）| **192.168.0.102**（2026-11-17 广州）| 训练机 |
| 153（eGPU 宿主）| — | ★ **已留在北京，不在本网段** |

★ 其余流程不变：`measure_arm.py <units> <model>.mlmodelc <out.csv>`（§16(b)）、`.mlmodelc` 不能传父目录（§16(d)）、
跑完先复跑 `w2c32_b18_e60` 校验（§16(e)，期望 `OK=3705 / 10 214 096`）。

**(h) ★ ★ 2026-11-17 22:30 广州网段（地址又换了一次）**

| 机器 | ★ 新地址 |
|---|---|
| 本机 Mac | ★ **192.168.0.231** |
| 203（M2 回放机）| ★ **192.168.0.228** |
| 107（ASUS）| **192.168.0.121** |
| 126（Lenovo）| **192.168.0.102** |

★ 提示：**ping 对某些机器被挡（如 126）**，以 `ssh` 是否通为准；地址表以本节为最新。
# 门控链路测量 runbook：在固定尺子上量交付比特

> **用途**：从一个 `.keras` 模型出发，产出"它比经典链好还是差、差多少、在哪些格子上"的**可复现**结论。
> **口径固定**：尺子 `ruler_s2_amc_5000`（5 000 个未按 CRC 过滤的接收）、指标**交付比特**、统计**配对**。
> **本文是操作的唯一入口**；方法论与事故史见 `depth3_llr_ai/corpus_to_training_to_measurement_db_manual.md` §10（指针）、
> `depth3_llr_ai/depth3_gate_and_model_pk.md`（结果与逐节分析）、`depth3_llr_ai/depth3_llr_ai_design_and_implementation.md` §16–§17（为什么这么量）。
> **实测日期**：2026-11-04（广州，回放机 203 ＝ `192.168.0.228`）。

---

## 0. 一分钟版

```bash
# ① 恢复尺子并校验（10 000 个文件必须全 OK）
cd ~/dev/ocudu/lib/phy/upper/ai_signal_processors/test
cat ruler_s2_amc_5000.tar.gz.part* > /tmp/ruler.tar.gz && tar -xzf /tmp/ruler.tar.gz -C /tmp
mkdir -p /tmp/rv && ln -sfn "$PWD/ruler_s2_amc_5000_corpus" /tmp/rv/corpus
(cd /tmp/rv && shasum -a 256 -c "$OLDPWD/ruler_s2_amc_5000_SHA256SUMS")   # 10 000 × OK

# ② 模型 → Core ML（在 Apple Silicon 上做；x86 与 Linux 做不了）
train_depth3.py --export-only <模型>.keras --export-probe /tmp/m.mlpackage \
  --modcond --layout spatial --modulation 256QAM --c-hid <32|128> --blocks 18 --snr-range 0,48
xcrun coremlcompiler compile /tmp/m.mlpackage <bundle 目录>/
calibrate_depth3.py --model <模型>.keras --data <与模型同分布的 monitor>.npz \
  --cond --layout spatial --samples 60 --write-scales <bundle 目录>

# ③ 跑一条臂（回放机；串行、PURE、每单元一进程）
python3 run_arm_ext.py --arm ai --bundle <bundle>.mlmodelc --units ruler_s2_amc_5000_units.txt \
  --corpus /tmp/rv/corpus --out <臂>.csv --logs logs_<臂> --tmp tmp_<臂> --warmup 0 --guard 1

# ④ 算分（在开发机上）
python3 analyze_e17_1104.py     # 模板；换 ARMS 列表即可
```

---

## 1. 尺子：`ruler_s2_amc_5000`

### 1.1 它是什么

| 项 | 值 |
|---|---|
| 内容 | **5 000 个接收单元**，每个两份文件：`<unit>.txt`（PDU 侧车）＋ `<unit>.bin`（接收网格）|
| 来源 | 腿 `s2_amc_ping_1102a`（2026-11-02 采集，50 000 个捕获），**均匀随机抽 5 000、seed 20261102、不按 CRC 过滤** |
| 构成 | 约 **69% 经典链能解、31% 不能**；256QAM 约占 38% |
| 归档位置 | **`lib/phy/upper/ai_signal_processors/test/`**（仓库内）|
| 归档内容 | `ruler_s2_amc_5000_units.txt`、`_index.csv`、`_clean_cpu.csv`、`_clean_ai.csv`、`_corpus/`（10 000 文件）、`_SHA256SUMS`（10 000 条）、分片 tar（`part00` 90 MB ＋ `part01` 69 MB）、`materialise.sh`、`HOW_TO_RESTORE.md` |

### 1.2 为什么只有 `.txt` 与 `.bin`

`ul_chain_replay <base>` 只打开 `<base>.txt` 与 `<base>.bin`。采集目录里另有 `_h.bin`（逐符号信道）与 `_ce.txt`（估计器标量），
那是**分析的产物、不是重放的输入**。官方测试集也是每单元只有这两份。

### 1.3 怎么还原（两条路，任选其一）

```bash
cd ~/dev/ocudu/lib/phy/upper/ai_signal_processors/test

# 方式一（推荐，不依赖语料）：从分片 tar 还原
cat ruler_s2_amc_5000.tar.gz.part* > /tmp/ruler.tar.gz
shasum -a 256 /tmp/ruler.tar.gz        # 期望 2431dc6dea9d1e8778b5fa93…
tar -xzf /tmp/ruler.tar.gz -C /tmp     # → /tmp/ruler_s2_amc_5000/corpus/（10 000 文件）

# 方式二（需要原始捕获还在）：从语料重建
./materialise.sh /Volumes/T7_Corpus/corpus/s2_amc_ping_1102a /tmp/ruler_s2_amc_5000/corpus
```

### 1.4 校验（**必须做，10 000 条全 OK 才算对**）

`SHA256SUMS` 里的路径是 `corpus/<unit>.<ext>`，所以要在**含 `corpus/` 的目录**里校验。归档里解压出来的目录叫
`ruler_s2_amc_5000_corpus/`（被 `.gitignore` 排除），因此用一个临时目录做软链即可：

```bash
mkdir -p /tmp/rv && ln -sfn <解压出的 corpus 目录> /tmp/rv/corpus
(cd /tmp/rv && shasum -a 256 -c <仓库>/ruler_s2_amc_5000_SHA256SUMS)
# 实测（2026-11-04）：10 000 条全部 OK，耗时 3.7 s
```

### 1.5 ★ 本次核实：我们历次回放用的就是这把尺子

| 文件 | sha256 前 24 位 | 结论 |
|---|---|---|
| 归档 `ruler_s2_amc_5000_units.txt` | `47dcad0d742d0d55ff67358f` | ★ **与每次回放日志里记的 `UNITS_SHA` 完全相同** |
| 归档 `_clean_cpu.csv` | `17300b0b67e3155057b453f5` | ★ 与 `exp_bits_1102/clean_cpu.csv` 相同 |
| 归档 `_clean_ai.csv` | `5a2ed5bf7cb5163f6087476c` | ★ 与 `exp_bits_1102/clean_ai.csv` 相同 |

**⇒ 所以"旧的临时副本"和这把归档尺子是同一批数据** ✓。但从现在起**只认归档**：回放前按 §1.4 校验，
回放用 `--corpus /tmp/rv/corpus`（或任何通过校验的副本），并在日志里记 `UNITS_SHA`。

---

## 2. 口径：交付比特，不是块数

```
交付比特 = Σ_{crc=OK 的块} (tbs_bytes × 8)
块率     = crc=OK 的块数 / 5 000            ← 只作对照，不要用它下结论
```

**为什么不用块数**：块的大小差三个数量级。在本尺子里，**≥500 字节的块只占块数的 33.8%，却贡献 54.4% 的比特** ——
按块计数会系统性低估大块（大块正是高阶调制与宽分配的产物）。

**为什么要不按 CRC 过滤**：旧口径用的是 dump 的 `crc=OK` 子集，那是**经典链**跑出来的 ⇒ 经典链在它上面 100% 是**构造使然**，
不是测量。这把尺子对整个 50 000 总体抽样，两条臂看同一个无偏样本。

---

## 3. 四条硬要求（缺一条，结论就不成立）

| # | 要求 | 为什么 |
|---|---|---|
| **1** | **`OCUDU_DEPTH3_FALLBACK=none`（PURE）** | 否则网络拒收/放弃的单元会被经典链接手，两条臂不再独立 |
| **2** | **`depth3_scales.txt` 与 bundle 同目录** | 缺了会静默退回默认标定，比较变成"模型 vs 默认标定" |
| **3** | **每单元一进程、串行** | 两个 replay 并发会互相覆盖信道数据（实测出现 −36 dB 的 SINR，结论符号翻转）|
| **4** | **守卫：每单元前查有没有第二个 replay** | 同上；而且**守卫必须先被看到真的触发过**再用 |

`run_arm_ext.py --guard 1` 实现了 1/3/4；`OCUDU_DEPTH3_FALLBACK=none` 由脚本设置。**2** 靠你把 scales 放对位置。

---

## 4. 准备一台回放机

| 需要 | 说明 |
|---|---|
| `ul_chain_replay` | Metal 构建：`build/lib/phy/upper/channel_processors/metal/ul_chain_replay`（★ 记 sha256）|
| 尺子 | 按 §1.3 还原、§1.4 校验过的 `corpus/` 与 `units.txt` |
| `run_arm_ext.py` | 从任意一次测量的目录里拷（它在仓库外，属于测量工具）|
| bundle ＋ scales | 见 §5 |
| 磁盘 | 每臂的 CSV 约 1 MB；临时目录 `tmp_*` 会写每单元的中间文件（可清）|

**机器**：2026-11-04 用的是 **203（M2，广州 `192.168.0.228`）**；香港时期同机在 `192.168.31.203`。

---

## 5. 把模型变成 `.mlmodelc`

**必须在 Apple Silicon 的 macOS 上做**（x86 与 Linux 没有 `coremlcompiler`）。

```bash
cd ~/dev/ocudu/lib/phy/upper/ai_signal_processors/depth3/ai_train
PY=~/ai_ce_work/venv/bin/python

# ① 导出 fp16 部署图（--export-only 从 .keras 读架构，所以只给与架构有关的开关）
$PY train_depth3.py --export-only <模型>.keras --export-probe /tmp/m.mlpackage \
    --modcond --layout spatial --modulation 256QAM --c-hid <32|128> --blocks 18 --snr-range 0,48
# 期望输出：wrote the fp16 deployment graph to /tmp/m.mlpackage (input [1, 612, 14, 16], depth3_nsc=612)

# ② 编译
xcrun coremlcompiler compile /tmp/m.mlpackage <bundle 目录>/

# ③ 标定（与模型同分布的 monitor 最好；60 个样本够）
$PY calibrate_depth3.py --model <模型>.keras --data <monitor>.npz \
    --cond --layout spatial --samples 60 --write-scales <bundle 目录>
# 期望：chosen S_llr = 20（平台期上）、写出 depth3_scales.txt（s_llr / a_noise / b_noise）
```

**要记下来的声明**（`metadata.json`）：`depth3_layout`、`depth3_qm_set=2,4,6,8`、`depth3_head_stride`、
`depth3_nsc=612`、`depth3_snr_range`，以及输入/输出形状。

> ★ 标定用的 monitor 应当与**模型的训练分布**一致。2026-11-04 那两条 c128（256QAM 语料）用的是
> `e17_monitor.npz`，`s_llr` 仍落在 **20**（与其他臂相同）⇒ 结论对 sidecar 不敏感。

---

## 6. 跑一条臂（AI）

```bash
cd <测量目录>          # 里面放 units.txt、run_arm_ext.py、bundle 的路径由 --bundle 给
python3 run_arm_ext.py --arm ai \
  --bundle   <bundle>.mlmodelc \
  --units    ruler_s2_amc_5000_units.txt \
  --corpus   <通过校验的 corpus 目录> \
  --out      <臂>.csv --logs logs_<臂> --tmp tmp_<臂> \
  --warmup 0 --guard 1
```

**CSV 字段**：`unit,arm,rc,wall_s,status,crc,tbs_bytes,tbs_bits,result_line,arm_line,timeout`。
**成功判据**：`status=OK` 且 `crc=OK`；`rc≠0` 的行代表该单元重放失败（不是"解码失败"）。

**开跑前把环境写进日志**（这是可复现的唯一凭据）：

```bash
{
  echo "START $(date '+%F %T %Z')"; echo "HOST $(hostname)"
  echo "UNITS_SHA $(shasum -a 256 units.txt | awk '{print $1}')  count $(grep -c . units.txt)"
  echo "BIN_SHA $(shasum -a 256 "$BIN" | awk '{print $1}')"
  echo "BUNDLE $BUNDLE"
  echo "BUNDLE_FILES $(cd "$BUNDLE" && find . -type f | sort | xargs shasum -a 256 | shasum -a 256 | awk '{print $1}')"
  echo "SIDECAR $(cat "$BUNDLE"/../depth3_scales.txt | tr '\n' ' ')"
  echo "OTHER_REPLAYS $(ps -axo command | grep -F "$BIN" | grep -v grep | wc -l)"
} > run_<臂>.log 2>&1
```

**耗时**：5 000 单元 ≈ **23–25 分钟**（中位 0.27 s/单元，串行）。

---

## 7. 跑经典链（参照）

```bash
ul_chain_replay <unit> --out /tmp/c --metal --phy_pipeline gpu --pusch_receiver_backend classic
```

**已有 `clean_cpu.csv` 时不要重跑**：它就是这把尺子的经典链参照答案（sha256 `17300b0b…`），
只有当你改了二进制、改了 `corpus`、或要验证它时才重跑。

> ★ **二进制哈希要一致**：不同构建之间可能差在"1-PRB 单元算不算"这种地方。2026-11-04 用的
> `ul_chain_replay` sha256 是 `d785f039a2f8bab0…`（会算 5 个 1-PRB 单元）。**换二进制就要在报告里注明**。

---

## 8. 算分

### 8.1 汇总表

| 列 | 算法 |
|---|---|
| 交付比特 | `Σ tbs_bits`（`status=OK` 的行）|
| 块率 | `count(status=OK) / 5000` |
| bits/单元 | 交付比特 / 5 000 |
| bits/s | 交付比特 / `Σ wall_s`（**只作同批次相对值**）|
| 中位耗时 | `median(wall_s)` |

### 8.2 置信区间与配对检验

```python
# 有放回重采样：每遍"抽 5 000 次"（不是"取那 5 000 个"），对每遍重算总差，取 2.5/97.5 分位
rng = random.Random(20261102)
d = [bits[a][u] - bits[b][u] for u in units]
reps = sorted(sum(d[i] for i in rng.choices(range(len(d)), k=len(d))) for _ in range(2000))
ci = (reps[50], reps[1949])

# McNemar（连续性校正、双侧）：只用判决不一致的单元
x = #{a 解出、b 没解出}; y = #{b 解出、a 没解出}
z = (abs(x - y) - 1) / sqrt(x + y); p = erfc(abs(z)/sqrt(2))
```

**读法**：CI 跨 0 且 p 大 ⇒ **"没有证据说两条臂不同"**，不是"证明相等"（本尺子的分辨率约 ±2.8%）。

### 8.3 分解

按 **调制**（QPSK/16QAM/64QAM/256QAM）与**宽度**（`<=3`、`<=8`、`<=24`、`>24` PRB）各算一次交付比特差值 ——
这是唯一能指出"强在哪、弱在哪"的视角。尺子的单元表里带 `mod` 与 `alloc_nof_rb`。

**模板**：`~/ai_depth3/exp_bits_1102/analyze_e17_1104.py`（换 `ARMS` 列表即可复用；含 bootstrap、McNemar、按调制分解）。

---

## 9. 归档：一次测量要留下什么

| 产物 | 位置（2026-11-04 的做法）|
|---|---|
| 逐单元 CSV | `~/ai_depth3/exp_bits_1102/<臂>.csv`（开发机）＋ 回放机 `<测量目录>/<臂>.csv` |
| 运行日志（含 UNITS_SHA/BIN_SHA/BUNDLE_FILES/SIDECAR）| 回放机 `<测量目录>/run_<臂>.log` |
| 分析报告 | `~/ai_depth3/exp_bits_1102/report_<批次>.md` |
| 模型与 bundle | `~/ai_depth3/gate_ai_models/`（Keras 与 `.mlmodelc` 分开放，见该目录 `MANIFEST.md`）|
| 结论 | `doc_chinese/depth3_llr_ai/depth3_gate_and_model_pk.md`（追加成节）|

**一个测量"可复现"的最低要求**：能拿 `UNITS_SHA` 找回尺子、拿 `BIN_SHA` 找回二进制、拿 `BUNDLE_FILES` 找回模型、
拿 `SIDECAR` 找回标定。

---

## 10. 已做过的测量（**示例**；权威结果不在这里）

> ★★★ **本文件只管"怎么量"，不记 PK 结果。** 下面这张表是**本批（2026-11-04）留下的例子**，
> 用来说明"结果长什么样、该看哪几列"；**新增的臂不再往这里加** ——
> **所有 PK 结果只进 `doc_chinese/depth3_llr_ai/depth3_gate_and_model_pk.md`** ✓



| 臂 | 模型 | 交付比特 | vs CPU | 结论 | 出处 |
|---|---|---|---|---|---|
| 经典链 | — | **8 933 800** | — | 参照 | §37 |
| E4 | c32/18 | 8 844 864 | −1.00%（CI 含 0，p=0.108）| 与 CPU 打平 | §37 |
| E17 | c32/18 | 8 947 360 | +0.15%（CI 含 0，p=0.376）| 与 CPU 打平 | §40 |
| W2-cond | c32 条件化（两段）| 7 245 496 | **−18.90%** | 明确落后 | §39–§40 |
| W2-c128（第 6 轮）| c128 条件化（两段）| **9 642 152** | **+7.93%** | 唯一超过经典链 | §43 |
| W2-c128（第 9 轮）| 同上 | 9 377 648 | +4.97% | 过拟合，比第 6 轮差 | §43 |
| 60 轮 c32（第 13 轮）| c32 条件化（一路到底）| 8 190 840 | −8.32% | 差距全在 256QAM×窄带 | §45 |
| c128_e17 | c128（99 097 样本）| 8 603 720 | **−3.69%** | 不如经典链 | 本文件 §11 |
| **c128_e17_40k** | c128（43 523 样本）| ★ **10 224 160** | ★★ **+14.44%** | ★★ **目前最强臂** | 本文件 §11 |

---

## 11. 示例：2026-11-04 的一批（两条广州模型）

> ★★ 本节是**完整走一遍的示例**（模型 → bundle → 标定 → 回放 → 算分 → 归档）。
> **它的数字已归档在 PK 文档 §46**；此处保留，是为了让照着做的人看到每一步的产物长什么样。

**模型**：广州两台各训完一条 c128（256QAM 语料，99 097 vs 43 523 样本；`--modcond --layout spatial --c-hid 128 --blocks 18`）。
**存放**：`~/ai_depth3/gate_ai_models/keras/c128_e17.keras`、`…/c128_e17_40k.keras`（详见该目录 `MANIFEST.md`）。

| 项 | c128_e17 | c128_e17_40k |
|---|---|---|
| 训练机 | 221（i7-9750H）| 106（Xeon 8C/16T）|
| best epoch | 5（val 0.08853 / BER 2.855%）| 9（val 0.08587 / BER 2.816%）|
| 导出 | `--export-only … --modcond --layout spatial --c-hid 128 --blocks 18 --snr-range 0,48` → 输入 `[1,612,14,16]` ✓ | 同左 |
| 标定 | `s_llr=20 / a_noise=4 / b_noise=-1`（e17_monitor，60 样本）| 同左 |
| 回放 | 203（`192.168.0.228`）、`BIN_SHA d785f039…`、串行、guard=1 | 同左 |
| 起止 | 2026-11-04 21:45:22 → 22:08:39 | 22:08:39 → 约 22:32 |

**结果**（同一把尺子、5 000 单元、串行、PURE、`BIN_SHA d785f039…`；CSV 在 `~/ai_depth3/exp_bits_1102/`）：

| 臂 | 块 | 块率 | 交付比特 | vs CPU | bits/单元 | 中位耗时 |
|---|---|---|---|---|---|---|
| CPU 经典链 | 3 465 | 69.30% | 8 933 800 | — | 1 786.8 | 210 ms |
| `c128_e17`（99 097）| 3 375 | 67.50% | 8 603 720 | **−3.69%** | 1 720.7 | 242 ms |
| ★ `c128_e17_40k`（43 523）| 3 802 | **76.04%** | ★ **10 224 160** | ★ **+14.44%** | 2 044.8 | 270 ms |

- `c128_e17_40k − CPU`：**+1 290 360**，CI **[+1 130 360, +1 457 544]**，McNemar **409 : 72**，p = **5.6×10⁻⁵³**
- `c128_e17 − CPU`：−330 080，CI [−486 680, −161 080]，200 : 290，p = 5.8×10⁻⁵
- `c128_e17_40k − W2-c128(第 6 轮)`：**+582 008**，CI [+471 584, +690 456]，310 : 52，p = 1.4×10⁻⁴¹

**按调制**（交付比特）：256QAM 上 40k 臂 **4 540 840**（CPU 3 276 344、W2-c128 4 034 392）⇒ **全部优势来自 256QAM**；
QPSK 2 909 336（CPU 2 880 016）、64QAM 持平、16QAM −5 928。**分析**：`report_e17_1104.md`；**结论**：`depth3_gate_and_model_pk.md` §46。

---

## 11.5 ★★★★★ HARQ 重传：能力已经存在，**但当前这把尺子测不了**（2026-11-05）

**(a) ★★★ 一个必须先纠正的判断**

**⇒ 用户提的判断是对的**：CPU 不是"解不出重传"，而是**回放里没有做软比特合并** ✓
**⇒ 回放器**本来就有这个能力：`--also <base> … --harq-chain` ——
"replays several transmissions of ONE HARQ process through ONE processor, so a retransmission combines with
the earlier soft bits"（`ul_chain_replay.cpp` 第 591 行）✓
**⇒ ★★ depth3 也不需要改网络**：链式接收机由**同一个后端工厂**创建（第 1332–1338 行）⇒ AI 臂的 LLR 走**同一条合并路径** ✓

**(b) ★★★★ 但**为什么不能在这把尺子上直接测**

**⇒ 回放器自己写明了危险**（第 465–470 行）：重传单独回放时，软缓冲是空的，
**decoder 会输出"零字"（null word），而零字同时通过 LDPC syndrome 与 CRC-24A** ⇒
**会报 `crc=OK`，但那是 5 763 个零字节的假成功** ⇒ 建在这种判决上的比较"什么也没比较" ✓
**⇒ 这也是为什么我们的尺子上那 43 个重传是 `cannot reserve a receive buffer`（直接拒绝）而不是假 OK** ✓

**⇒ 真正的障碍是**采样方式**：尺子的单元是**孤立的随机样本** ✓
实测（`ruler_s2_amc_5000` 内 439 个重传）：
- 能按 `(rnti, harq_id)` 找到更早首传的：**423 个** ✓
- 但**槽位间隔中位数 = 80 槽**（最小 1、最大 7 411）✓
- 而回放器的软缓冲 `expire_timeout_slots = **16**` ⇒ **只有 5.2%（22/423）在有效期内** ✗
- 且 `harq_id` 会被**不同 TB 复用** ⇒ 单看 sidecar **无法确认配对**是同一个 TB ✗

**(c) ★★★ 要测 HARQ，需要一把**新尺子**（时序尺子，而不是随机单位）**

| 项 | 做法 |
|---|---|
| 采样方式 | ★ **连续槽位**（同一 UE 的一段连续捕获，覆盖 1 次首传 + 1–3 次重传），**不是**随机抽单元 |
| 回放方式 | `--also <首传> --also <重传1> … --harq-chain`，**一个进程跑完整条链** |
| 软缓冲有效期 | 与**真实 UL HARQ RTT** 一致（当前 16 槽，实测重传间隔中位 80 槽 ⇒ 需核对 gNB 配置）|
| 两条臂 | 都必须用 `--harq-chain`；否则一条有合并、一条没有，比较无意义 |
| 指标 | 仍然**交付比特**；分母里现在包含重传（约 **9%** 的捕获）|

**(d) ★★ 当前口径下的结论**

**⇒ 现在所有"CPU vs depth3"的数字，**分母都不含重传的有效业务量**（那 8.78% 是 0 比特）✓
**⇒ 所以 +13.39% / +20.32% 这类数字描述的是"**首传**上的增益"，**不含 HARQ 合并带来的收益** ✓
**⇒ 这不是错误，是**口径**：报数时必须说清是"首传口径"还是"含 HARQ 口径" ✓

**(e) ★★★★ 那 43 个重传的 RV 分布（2026-11-05 19:20 实测）**

| RV | 个数 | 占比 |
|---|---|---|
| rv0 | 2 | 4.7% |
| rv1 | 6 | 14.0% |
| ★ **rv2** | ★ **31** | ★ **72.1%** |
| rv3 | 4 | 9.3% |

**RV × 调制**：

| 调制 | rv0 | rv1 | rv2 | rv3 |
|---|---|---|---|---|
| QPSK | 2 | 6 | **17** | 3 |
| 16QAM | 0 | 0 | 1 | 0 |
| 64QAM | 0 | 0 | 0 | 1 |
| **256QAM** | 0 | 0 | ★ **13** | 0 |

**⇒ ★★★ 三个含义**：

1. ★★ **这套流量几乎只用 rv2 重传**（72%）—— 即 **增量冗余（IR）**，不是追尾合并（Chase）✓
2. ★★★ **rv2 不是自解码的版本**（自解码的是 rv0/rv3）⇒ **单独收到 rv2 必然解不出**，
   这正是三条臂在 43 个重传上都是 **0 比特**的原因 —— 不是"网络不行"，是**缺了前一次的软比特** ✓
3. ★★ 这 43 个在整把尺子里有 41 个能找到首传，但**槽位间隔中位 230 槽**（缓冲只活 16 槽），
   **只有 2 个在有效期内** ⇒ **即便开 `--harq-chain` 也合并不了这几个** ✓

## 12. 常见坑

| 坑 | 症状 | 避免 |
|---|---|---|
| 忘了 `OCUDU_DEPTH3_FALLBACK=none` | AI 臂的数字"变好"，其实是经典链在帮忙 | 用 `run_arm_ext.py`，它设了 PURE |
| scales 不在 bundle 旁 | 静默用默认标定 | 开跑前 `SIDECAR` 那一行必须非空 |
| 两个 replay 并发 | 出现 −36 dB 的 SINR、结论符号翻转 | 串行 ＋ `--guard 1` |
| 用 dump 的 `crc=OK` 子集当尺子 | 经典链 100% | 用本尺子（未过滤）|
| 用块数下结论 | 大块被低估 | 用交付比特 |
| 重采样写成"取那 5 000 个" | CI 恒为 0 宽 | 每遍**抽 5 000 次**（有放回）|
| 换了二进制不记录 | 1-PRB 单元算不算会变 | 记 `BIN_SHA` |
| 校验 SHA256SUMS 时目录结构不对 | 一条都不 OK | 在含 `corpus/` 的目录里校验（§1.4）|
| 用 x86/Linux 导 Core ML | 没有 `coremlcompiler` | 回 Apple Silicon |
| 以为跑的是桶 / 全带 | 同一 bundle 两种口径混用；SE 模型桶掉 13.2% | 记 `OCUDU_DEPTH3_BUCKETS` 与 `narrow-band buckets bound` 行（§14.7）|

---

## 13. 一页速查

```bash
# 尺子
cd ~/dev/ocudu/lib/phy/upper/ai_signal_processors/test
cat ruler_s2_amc_5000.tar.gz.part* > /tmp/ruler.tar.gz && tar -xzf /tmp/ruler.tar.gz -C /tmp
mkdir -p /tmp/rv && ln -sfn /tmp/ruler_s2_amc_5000/corpus /tmp/rv/corpus
(cd /tmp/rv && shasum -a 256 -c "$OLDPWD/ruler_s2_amc_5000_SHA256SUMS")     # 10 000 OK

# 模型 → bundle
train_depth3.py --export-only M.keras --export-probe /tmp/m.mlpackage \
  --modcond --layout spatial --modulation 256QAM --c-hid 128 --blocks 18 --snr-range 0,48
xcrun coremlcompiler compile /tmp/m.mlpackage B/
calibrate_depth3.py --model M.keras --data monitor.npz --cond --layout spatial --samples 60 --write-scales B/

# 分桶/全带（§14.7）：unset 且 bundle 有 buckets/ → 分桶；要全带就显式关掉
OCUDU_DEPTH3_BUCKETS=none python3 measure_arm.py ...   # 全带（推荐，最不容易错）

# 回放（回放机）
python3 run_arm_ext.py --arm ai --bundle B/M.mlmodelc --units ruler_s2_amc_5000_units.txt \
  --corpus /tmp/rv/corpus --out arm.csv --logs logs_arm --tmp tmp_arm --warmup 0 --guard 1

# 算分（开发机）
python3 analyze_<批次>.py
```

---

## 14. ★★★★★ 2026-11-06 起的**标准测量流程**：三种尺度 × 两台主机

> **分工（用户 2026-11-06 指示）**：
> **本机（Mac）＝主力开发机**，只跑**短任务** ⇒ ★ **探针（2–3 min）**在这里跑；
> **203（M2）＝验收机**，承担 **尺子（5 000）** 与 **全腿（50 000）** ✓
> **两台机器三种尺度都能跑**，命令只差路径（下表给全）。

### 14.1 口径（三张表共用，缺一不可）

| 项 | 值 |
|---|---|
| pipeline | `--phy_pipeline npu`（＝全 CPU PHY ＋ ANE 上的网络；**隐含 `ai` 与 PURE**）|
| 解码器 | `--pusch_ldpc_decoder_type generic`（CPU neon）**必须显式写** |
| fallback | PURE（`npu` 已隐含；回放器若单独跑需 `OCUDU_DEPTH3_FALLBACK=none`）|
| 模式发布 | 回放器**发布** `npu` ⇒ 严格策略生效（2026-11-05 起）|
| 指标 | **交付比特**＝`crc=OK` 的 `tbs_bytes×8` 之和 |
| HARQ | **首传口径**（重传 0 比特，见 §11.5）|

### 14.2 三种尺度的基线（**CPU 链**，来自 dump，已用同二进制复核）

| 尺度 | 单元集 | 基线（交付比特）| 解码 |
|---|---|---|---|
| 探针 | `units_probe_500.txt`（sha `2234aa3f…`）| ★ **1 149 352** | 409/500 |
| 尺子 | `ruler_s2_amc_5000_units.txt`（sha `47dcad0d…`）| ★ **11 565 432** | 4 105/5 000 |
| 全腿 | `tb_s2_amc_ping_1102a` 全部 50 000 | ★ **114 122 976** | 40 810/50 000 |

**⇒ ⚠⚠ 203 探针脚本会打印 `+19%` 之类**：它拿 `~/ai_depth3/clean_cpu.csv`（**旧 gpu 口径**的经典路，500 单元 930 016）
当基线 ⇒ **必须换算到 1 149 352**，否则会把 −3% 读成 +19% ✗

### 14.3 三种尺度 × 两台主机：命令

**共用前置**（每台机器一次）：
```bash
# 探针（Mac 用 ~/ai_ce_work/venv，203 用 ~/venv_tf312；脚本内部按 probe_env.sh 取）
ls ~/ai_depth3/bin/probe_snapshot.sh          # 探针一键脚本
ls ~/dev/ocudu/build/lib/phy/upper/channel_processors/metal/ul_chain_replay   # 回放器
```
```bash
# 尺子/全腿用的通用臂测量脚本（两机同源，路径由参数给）
#   measure_arm.py  <units> <corpus> <bundle.relpath> <out.csv> [decoder]
```

| 尺度 | ★ 本机（Mac，短任务）| ★ 203（验收）|
|---|---|---|
| **探针 500**（2–3 min）| `C32="--c-hid 128 --blocks 18" ~/ai_depth3/bin/probe_snapshot.sh <snap.keras> 500`<br>（c32 模型省略 `C32=`）| `cd ~ && C32="--c-hid 128 --blocks 18" ~/ai_depth3/bin/probe_snapshot.sh ~/ai_depth3/probe/<snap>.keras 500` |
| **尺子 5 000**（Mac 7 min / 203 ~10 min）| `python /tmp/measure_arm.py <units.txt> <corpus> <bundle>/<bundle>.mlmodelc /tmp/ruler_<arm>.csv` | 同左，corpus 用 `~/replay_bits_1102/corpus` |
| **全腿 50 000**（Mac 75 min / 203 ~100 min）| `python /tmp/measure_full.py /tmp/units_50000.txt ~/ai_depth3/corpus/s2_amc_ping_1102a <bundle> /tmp/full_<arm>.csv` | ★ corpus 用 `~/ai_depth3/corpus/s2_amc_ping_1102a`（**2026-11-06 已拷到 203**）|

**⇒ ★★★ 203 上那份全腿采集的范围（用户 2026-11-06 明确）**：
**只拷"探针 500 与尺子 5 000 的母集那一腿"** —— 即 `s2_amc_ping_1102a` ✓
**⇒ 不是**所有腿的采集（全部腿有 60 条、数百 GB）✓
**⇒ 这也意味着 203 上能做的"全腿"就是**这一腿的 50 000 个捕获**，与探针/尺子同源** ⇒ 三者可直接互相对照 ✓

**⇒ ★★ 拷贝校验（2026-11-06 完成）**：两侧均 **200 002 个文件 / 8.6 GB** ✓；
**⇒ 203 上实跑一个单元验证通过**：`cap_10000_15687_17922` ⇒ `mode=npu published, decoder=cpu`，`crc=OK` ✓

**⇒ ★★ 两机结果的一致性已被验证**：同一臂、同一单元集，本机（`3b66bf45`）与 203（`12f55d11`）**逐单元 5 000/5 000 相同** ✓

### 14.4 记录要求（每行都要）

| 字段 | 说明 |
|---|---|
| **规范名** | `d3_<ds>_c<C>b<B>_<recipe>_e<EP>[best]`（见 `model_naming_convention.md`）|
| `mlmodelc` sha | 与 sidecar `artifact` 对得上 |
| **主机 ＋ `BIN_SHA`** | 例：`203 / 12f55d11` |
| `PIPELINE npu`、`DECODER generic` | 缺一不可 |
| 单元集 | 探针 sha `2234aa3f`／尺子 sha `47dcad0d`／全腿 50 000 |
| 结果 | 解码数、交付比特、`vs CPU`（**同表基线**）|
| **分桶/全带** | `OCUDU_DEPTH3_BUCKETS` 的值（unset / none / a,b,c）＋ 启动日志的 `narrow-band buckets bound` / `DISABLED` 行（§14.7）|

### 14.5 已知坑（按踩过的顺序）

| # | 坑 | 表现 | 处置 |
|---|---|---|---|
| 1 | **`--guard 1`** | 探针在另一个回放进程存在时**第一单元就中止**（`GUARD_TRIPPED`）| 等全腿/尺子跑完，或换机器 |
| 2 | **203 的 `run_arm_ext.py` 是旧版**（`--metal --phy_pipeline gpu`）| 新二进制**拒绝** `--metal` ⇒ 探针立即失败 | 用 2026-11-06 之后的版本（`--pipeline npu --decoder generic`）|
| 3 | **203 的 `clean_cpu.csv` 是旧 gpu 口径** | 探针打印 +19% 而真实是 −3% | 一律换算到 §14.2 的 CPU 基线 |
| 4 | **c128 上不了 ANE**（2.8 ms/预测）| 探针/尺子不受影响（离线），**实链**会超时 | 实链飞行用 c32；c128 只做能力上限 |
| 5 | 全腿目录 200 002 个小文件 | `ls cap_*.bin` 报 `Argument list too long` | 用 `find`／Python `os.listdir` |
| 6 | 旧 `rsync --info=progress2` | macOS 自带 rsync 2.6 不支持 ⇒ 打印 usage | 用 `rsync -a` |

### 14.6 2026-11-06 的全腿结果（第一批，供对照）

| 臂（规范名）| 全腿交付比特 | vs CPU | 尺子 | 探针 |
|---|---|---|---|---|
| `d3_w2_c32b18_e2e-cond-norep_e60` | 101 786 864 | −10.81% | −11.68% | −13.1% |
| `d3_e17x40k_c128b18_2st-cond_e9best` | 102 557 416 | −10.13% | −10.84% | −10.0% |

**⇒ ★★ 子集一致性**：把全腿结果按尺子 5 000 切出来 = **10 311 760**（与尺子独立跑**完全相同**）✓
⇒ **尺子对全腿无偏**（差 0.3–0.9 pp），**全腿只在需要排除抽样质疑时跑** ✓

### 14.7 ★★★★★ 分桶 vs 全带：**测量必须记录的口径**（2026-12-01 补）

> **为什么单列**：replay 与空中 gNB **共用同一份后端 PUSCH 链**（`pusch_depth3_receiver_impl`），
> 所以"这次跑的是桶还是全带"由**同一个开关**决定，不是 replay 自己的参数。此前 runbook 没有这一条，
> 同一 bundle 既能跑桶又能跑全带，却没有一行记录 —— 2026-12-01 的 #3/#4/C 对照就是靠临时删 `buckets/` 才分开的。

**开关与优先级**（`pusch_depth3_receiver_impl.cpp:588-660`）：

| 控制 | 行为 |
|---|---|
| ★ **`OCUDU_DEPTH3_BUCKETS=none` / `full` / `0`** | **强制全带**：只用 `.mlmodelc`，所有接收跑 612 |
| ★ **`OCUDU_DEPTH3_BUCKETS=a,b,c`** | 只用**显式列出**的桶文件（逗号分隔；调试/只留某个宽度）|
| **未设置（默认）** | 探测 `<model>.mlmodelc` **同级 `buckets/`** 的 `base_w{108,180,252,324,396,468,540,612}.mlmodelc`；能加载的绑定；**目录不存在/名字不对 → 静默全带** |

`measure_arm.py` **不设置**这个变量：只传 `--model` 路径，环境从 shell 继承：

```bash
# 跑桶（默认）：bundle 目录里带 buckets/
python3 measure_arm.py units.txt corpus B/M.mlmodelc out_bucket.csv

# 跑全带（推荐显式关闭，最不容易错）
OCUDU_DEPTH3_BUCKETS=none python3 measure_arm.py units.txt corpus B/M.mlmodelc out_full.csv

# 等价做法：同一 bundle 拷一份、删掉 buckets/（2026-12-01 的 *_full 做法）
```

**启动日志必须核对**（`measure_arm.py` 的 stderr / gNB 日志）：

| 日志行 | 含义 |
|---|---|
| `narrow-band buckets bound: 108 180 … subcarrier(s); …` | 分桶生效 |
| `narrow-band bucketing DISABLED (OCUDU_DEPTH3_BUCKETS=none)` | 强制全带 |
| `no narrow-band buckets bound (N path(s) tried): every reception uses the full-band bundle` | 没找到桶 → 全带（**静默陷阱**）|

**两个例外**（`pusch_depth3_receiver_impl.cpp:1121`）：`narrow_expert` 与 `early_exit_fast` 都**不走桶**——
窄带专家在这个原型里按主模型的全带几何绑定；Fast/Deep 复用同一几何。只有"单 Deep、无窄带专家"的普通路径才按桶选。

**已验证的对口径结论（2026-12-01，203，1,956 个 256QAM≤8 单元）**：

| 模型 | SE | 全带 | 带桶 | 差 | 差异单元 |
|---|---|---|---|---|---|
| #3 `Ce36_e120d`（36 块）| **无** | 6,186,856 | 6,181,864 | **−0.08%** | 3 个（5 PRB）|
| #4 `depth3_ce120d_1128`（Ce，18 块，已部署）| **无** | 6,169,392 | 6,174,384 | **+0.08%** | 1 个（5 PRB）|
| C（18 块，混合微调）| **有** | 6,186,824 | 5,332,328 | **−13.2%** | 216 个（4–5 PRB）|

**⇒ 规则**：
1. **无 SE 的模型**：桶与全带差 0.08%（1–3 个 5-PRB 边界单元）⇒ **桶可放心用**（与 2026-11-06 的 c32 逐位等价一致）；
2. **有 SE 的模型**：桶可能掉 13.2%（216 个 4–5 PRB 单元、854,496 bit）⇒ **入库/部署前必须先跑这条 1,956 单元对照**；SE 的全局平均是根因，4 PRB 余量救不了；
3. **每一行测量结果都必须记录**：`OCUDU_DEPTH3_BUCKETS` 的值（unset / none / a,b,c）＋ 启动日志的 `bound` / `DISABLED` 行（§14.4 已加该字段）；否则"桶 vs 全带"会再次混在一起；
4. **replay 与 gNB 同口径**：飞行时 `--expert_phy.pusch_receiver_model` 指向带 `buckets/` 的 bundle 就是桶，指向不带的就是全带；判据同上那行日志。

---

## 15. ★★★★★ 2026-11-06：**203 的一级工作目录统一为 `~/ai_depth3/`**

> **规则**：**203 上所有与本工作相关的东西都放在 `~/ai_depth3/` 下面**，不再散落在 `~` 根目录 ✓
> 旧的 `~/gate_data`、`~/probe`、`~/replay_bits_1102`、`~/replay_cap` **已全部移入**（2026-11-06）✓

### 15.1 统一后的布局

| 路径（203）| 内容 |
|---|---|
| ★ `~/ai_depth3/bin/` | **只放包装器 ＋ 主机路径**：`probe_env.sh`（本机路径）与指向仓库的 `*.sh` 包装器 ✓<br>★★ **工具本体在仓库**：`doc_chinese/depth3_llr_ai/work_tmp/`（按用途分：`corpus_pipeline/` `dataset_build/` `measurement/` `analysis/` `training/` `benchmarks/`）（见 §15.3）|
| ★ `~/ai_depth3/gate_ai_models/bundles/` | 所有可用 **`.mlmodelc`**（c32／c128／两段式／E4 等）|
| ★ `~/ai_depth3/replay_bits_1102/corpus/` | **尺子 5 000** 的捕获（20 000 文件）＋ 历史测量 CSV ＋ `run_arm_ext.py` |
| ★ `~/ai_depth3/corpus/s2_amc_ping_1102a/` | **全腿 50 000** 的捕获（200 002 文件 / 8.6 GB）|
| `~/ai_depth3/probe/` | 当前模型快照（`.keras`）与其探针产物 |
| `~/ai_depth3/probe_1105/` | 旧探针产物（`epoch_0050_periodic`；历史）|
| `~/ai_depth3/gate_data/` | 历史模型（`E4.keras`、`E14.keras`、`E17.keras`）与 **attach 数据**（2.7 GB）|
| `~/ai_depth3/replay_cap/` | 小规模捕获样本（`cap40`，历史）|
| `~/ai_depth3/runs/`、`~/ai_depth3/clean_cpu.csv`、`units_probe_500.txt` | 结果与参考 |

**⇒ ★★ 维护 `probe_env.sh` 里的两条路径**（移动后已更新）：
```
CORPUS=$HOME/ai_depth3/replay_bits_1102/corpus
RUN_ARM=$HOME/ai_depth3/replay_bits_1102/e17_1104/run_arm_ext.py
```

### 15.3 ★★★★★ 工具放仓库，数据放 `~/ai_depth3/`（用户 2026-11-06 规则）

| 类别 | 位置 | 理由 |
|---|---|---|
| ★★ **开发工具**（探针、尺子/全腿脚本、飞行包装、备份驱动、宽度扫描…）| ★ **仓库 `doc_chinese/depth3_llr_ai/work_tmp/`（按用途分：`corpus_pipeline/` `dataset_build/` `measurement/` `analysis/` `training/` `benchmarks/`）** | 工具是**代码**：要**可 grep、可版本化**，并和文档放一起 ✓ |
| ★ **大数据/多文件产物**（采集、数据集、dump、bundle、日志）| `~/ai_depth3/`（两台机器各一份）| 这些是**数据**：体积大、文件多，放在仓库外 ✓ |
| ★ **主机差异配置** | `~/ai_depth3/bin/probe_env.sh` | 每台机器的解释器/corpus 路径不同 ✓ |
| **兼容入口** | `~/ai_depth3/bin/*.sh` 是**3 行包装器**，`exec` 仓库里的本体 | 旧命令与旧文档照常可用 ✓ |

**⇒ ★★ 飞行用 `work_tmp/training/fly.sh <腿名> [config] [model] [秒数]`**（★ **腿名第一，且只有它是必填**）：
**console 与文件同时输出**（用 `script` 分配 pty，避免管道缓冲导致"看起来没输出"）；日志落
`~/ai_depth3/flight_logs/<leg>/`；**停止请只按一次 Ctrl-C** 并等 `Stopping...` —— 阶段时延与块表在**退出时**打印，
按第二次会杀掉进程、日志里就没有测量数据了（脚本事后会检查 `[ul_pipeline]` 并警告）✓

**⇒ ★★ 收益（用户指出的）**：`~/ai_depth3` 里有几万个文件，**放脚本会让 grep 变慢且无法版本化** ✓
**⇒ 工具清单见** `doc_chinese/depth3_llr_ai/work_tmp/README.md` ✓

### 15.2 规则

1. ★ **新东西只往 `~/ai_depth3/` 里放**；`~` 根目录不再新增工作目录 ✓
2. ★ 删除任何东西前**先确认不属于上面任何一类**；本工作流**从不自动删除**（用户授权才删）✓
3. ★ 本机（Mac）的对应布局：`~/ai_depth3/` 同样是工作根目录（`probe/`、`corpus/`、`gate_ai_models/`、`exp_bits_1102/`）✓

---

## 16. ★★★★★ 2026-11-14 更新：**203 的现状、今天真正可用的命令、实测计时、三个坑与校验规程**

> §0 与 §3 写于 2026-11-04（广州，203＝`192.168.0.228`）。**今天 203 的地址与可跑通的命令都变了**，以本段为准。

**(a) 现状**

| 项 | 值 |
|---|---|
| ★ 203 地址 | ★ **`192.168.100.105`**（用户 `jiachengwang`，Apple **M2**，8 核）|
| 回放二进制 | `~/dev/ocudu/build/lib/phy/upper/channel_processors/metal/ul_chain_replay`（`BIN_SHA 12f55d11…`）|
| ★ 尺子单元 | ★ `~/ai_depth3/ruler_s2_amc_5000_units.txt`（5 000 行）|
| ★ 尺子语料 | ★ `~/ai_depth3/corpus/s2_amc_ping_1102a`（**200 002 个文件**；`measure_arm.py` 里写死的是
  `~/dev/ocudu/lib/phy/upper/ai_signal_processors/test/ruler_s2_amc_5000_corpus`，已用软链指过去）|
| ★ 测量脚本 | ★ **`~/ai_depth3/measure_arm.py`**（3 个参数：units / model / out.csv）|

**(b) ★ 今天可用的两条命令**

```bash
# 尺子 5 000（回放机 203）
cd ~/ai_depth3
python3 measure_arm.py ~/ai_depth3/ruler_s2_amc_5000_units.txt \
        w2v3c_c32_XLA_e40/w2v3c_c32_XLA_e40.mlmodelc \
        ~/ai_depth3/ruler_<臂>.csv
# 输出一行：ruler_<臂>.csv: n=5000 OK=<k> bits=<K>

# 探针 500（一键：export → compile → calibrate → replay → 打分）
NAME="<臂名>" ~/ai_depth3/bin/probe_snapshot.sh <snapshot.keras | user@host:/path/snapshot.keras> 500
```

★ **bundle 目录必须同时含** `<名字>.mlmodelc` **和** `depth3_scales.txt`（后者由 `calibrate_depth3.py --write-scales` 生成；
探针目录 `~/ai_depth3/probe/<tag>/` 里两样都有，直接 `cp -R` 出来即可）。

**(c) ★ 实测计时（2026-11-14，203 M2）**

| 尺度 | 耗时 | 说明 |
|---|---|---|
| 探针 500 | **约 3 分钟** | ★ 大部分是 **export ＋ coremlcompiler 编译**（~2.5 min），回放 500 单元本身约 1 分钟 |
| ★ 尺子 5 000 | ★ **8 分 42 秒**（e60 实测）| 每单元约 **104 ms**；**不是 1 分钟** |

**(d) ★★★ 三个坑（都真实踩过）**

| 现象 | 原因 | 处理 |
|---|---|---|
| ★ 尺子报 `OK=0 bits=0`，跑满 5 000 单元才暴露 | ★ `measure_arm.py` 的第三个参数必须是 **`.mlmodelc` 的路径**，给**父目录**时静默失败 | 传 `.../x.mlmodelc`，不要传 `.../x/` |
| ★ `run_arm_ext.py` 在 203 上 `ok=0`（§0/§3 的写法）| 当前的 bundle/scales 布局与它期望的不一致 | ★ 今天用 `measure_arm.py`（已验证可复现 PK 数字）|
| AI 臂数字"变好" | 忘了 `OCUDU_DEPTH3_FALLBACK=none`（经典链在帮忙）| `measure_arm.py` 已设 PURE；自己写脚本时要显式设 |

**(e) ★ 校验规程（跑完任何尺子都要做一次）**

1. **复跑一个已知模型**，与 PK 记录逐位比对 —— 今天用 `w2c32_b18_e60`：
   实测 **`OK=3705 / 10 214 096`**，与 PK 的 `10 214 096 / 3 705` **完全一致** ✓；
2. 同一模型跑**两次**，结果必须逐位相同（e40 已复核：`4 099 / 11 490 416` 两次一致）；
3. 记录 `BIN_SHA` 与 `UNITS_SHA`（探针脚本会打印），不同二进制之间**不可直接比较**（见脚本头部注释）。

**(f) 与旧章节的关系**

| 旧内容 | 现状 |
|---|---|
| §0 ③ / §3 的 `run_arm_ext.py --arm ai …` | 保留作参考；**今天改用 `measure_arm.py`** |
| §0 的 203 IP `192.168.0.228` / `192.168.31.203` | ★ **已过时**，现在是 `192.168.100.105` |
| §1.3 从分片 tar 还原尺子 | 仍然有效（不依赖语料）|
| ★ 训练集**不得**含 `s2_amc_ping_1102a` | 见 `corpus_to_training_to_measurement_db_manual.md` **§17**（评测腿保留规则）|

**(g) ★ 2026-11-14 22:30 网段迁移补记（地址全换）**

整个实验室换了网段，旧的 `192.168.100.x` / `192.168.0.228` / `192.168.31.203` **全部作废**：

| 机器 | ★ 新地址 | 备注 |
|---|---|---|
| ★ 本机（Mac，开发/编译）| ★ **192.168.0.231**（2026-11-17 广州）| 探针脚本、coremlcompiler、`ai_ce_work/venv` 都在这 |
| ★ 203（M2，回放机）| ★ **192.168.0.228**（2026-11-17 广州）| ★ **ICMP 被挡，ping 不通但 ssh 正常**；`probe_snapshot.sh`、`corpus/s2_amc_ping_1102a`、`ruler_s2_amc_5000_units.txt` 都在原位 |
| 107（ASUS，3060 Laptop）| **192.168.0.121**（2026-11-17 广州）| 训练机 |
| 126（Lenovo，GTX 1070）| **192.168.0.102**（2026-11-17 广州）| 训练机 |
| 153（eGPU 宿主）| — | ★ **已留在北京，不在本网段** |

★ 其余流程不变：`measure_arm.py <units> <model>.mlmodelc <out.csv>`（§16(b)）、`.mlmodelc` 不能传父目录（§16(d)）、
跑完先复跑 `w2c32_b18_e60` 校验（§16(e)，期望 `OK=3705 / 10 214 096`）。

**(h) ★ ★ 2026-11-17 22:30 广州网段（地址又换了一次）**

| 机器 | ★ 新地址 |
|---|---|
| 本机 Mac | ★ **192.168.0.231** |
| 203（M2 回放机）| ★ **192.168.0.228** |
| 107（ASUS）| **192.168.0.121** |
| 126（Lenovo）| **192.168.0.102** |

★ 提示：**ping 对某些机器被挡（如 126）**，以 `ssh` 是否通为准；地址表以本节为最新。

**(j) ★ 2026-11-20：训练用监控集换成 `datasets_monitor_1102a`**

| 项 | 值 |
|---|---|
| 路径（各训练机需同步）| `~/ai_depth3/datasets_monitor_1102a`（108 样本，13.7 MB）|
| ★ 与训练集/探针/尺子 | ★ **交集全为 0**（旧 `monitor_w2` 与训练集重叠 **37%**）|
| 标准参数 | `--val <上面路径> --no-val --monitor-every 5 --bler-samples 24 --select-on none` |
| ★ 用途 | ★ **健康检查**；**不用它排名**（实测与尺子的 Spearman 仅 −0.62、n=5 不显著）|

**(k) ★ 2026-11-20 10:50 统一目录约定（本机与 203 已按此建好）**

**动机**：训练机用 `~/work/ai_phy_train/{data,lib,runs}`，而 Mac/203 用 `~/ai_depth3/...` 与 `~/dev/ocudu/lib/...`，
同一条命令在两处跑要改路径 ⇒ 已在本机与 203 建立**同名链接**，四台机器路径一致。

| 路径 | 本机 / 203（新增）| 106 / 126 / 107（原有）|
|---|---|---|
| ★ `$HOME/work/ai_phy_train/data` | ★ **符号链接 → `$HOME/ai_depth3`** | 真实目录（含 datasets_*）|
| ★ `$HOME/work/ai_phy_train/lib` | ★ **符号链接 → `$HOME/dev/ocudu/lib`** | 真实目录（代码副本）|
| ★ `$HOME/work/ai_phy_train/runs` | ★ **符号链接 → `$HOME/ai_depth3/runs`** | 真实目录 |

**⇒ 于是四台机器可以跑**同一条命令**（例：`--val $HOME/work/ai_phy_train/data/datasets_monitor_1102a`）。**

**施工记录**：本机与 203 原有的 `data` 目录已改名为 `data_old_20261120`（**未删除**，内容仍在；本机上它是 0 B 的空壳＋旧的部分拷贝）。

**(l) ★★★★★ 2026-11-20 16:10 训练慢的真正原因：**数据准备是单线程瓶颈（GIL），不是内存、不是 GPU**

**先纠正我先前的错误诊断**：我看了 `free` 的 `used 3 GB / cache 12 GB` 就判"内存压力 + swap 换页"，
**这是错的**。htop 实测 **2.79 GB / 15.3 GB 在用**，swap 虽满（2/2 GB）但已**停止活跃换页**。
**⇒ 内存不是瓶颈。**

**真正的证据链（106，2026-11-20 16:05）**

| 观测 | 值 | 结论 |
|---|---|---|
| 单轮耗时 | ~1 500 s（25 min）| 183 624 样本 ⇒ **约 120 样本/s** |
| GPU 利用率 | 13%（TF **确实在用 GPU**：`Created device …GPU:0 6164 MB`、XLA CUDA）| ★ **GPU 在饿着** |
| 进程 CPU | ~155%（≈1.5 核 / 16 核）| ★ 只有约 1 个线程真正在工作 |
| ★ `sample()` 单样本成本 | ★ **5.4–6.5 ms** | ★ 183 624 × 6.5 ms ≈ **20 min/轮** ⇒ 与实测吻合 |
| ★ **6 线程 vs 串行** | ★ **0.80×（更慢！）** | ★ **`sample()` 是 GIL 绑定** ⇒ `--workers 6` **完全不起作用** |

**剖析（cProfile，30 样本，0.195 s）**

| 热点 | 占比 |
|---|---|
| ★ `dd_label.modulate`（每样本算 LLR 标签）| ★ **52%（3.4 ms/样本）** |
| `data_re_mask` / `data_re_indices` / `uci.data_positions`（**同一几何被反复重算**）| ~20% |
| `label_plane_cond` / `loss_weights_cond` / `llr_valid_mask_cond` | ~14% |
| `respaciate` | ~4% |

**⇒ 结论：所有训练（106/107/126）都被这条单线程数据管线卡住，GPU 空闲 60–85%。**
（107 的 21 min/轮、126 的 22 min/轮 也来自同一个上限，不是机器差异。）

**⇒ 可行的改法（按性价比）**

| 序 | 改法 | 预期 | 风险 |
|---|---|---|---|
| ★ 1 | **按几何键缓存** `data_re_mask`/`data_re_indices`/`data_positions`（几何只有少数几种组合）| ~20% | 低 |
| ★ 2 | **把 `modulate` 向量化到整批**（现在按样本算）| 再 ~40% | 中 |
| ★ 3 | **用进程池代替线程池**（绕开 GIL）| ★ **最多 ~5×** | 中高（内存/序列化） |
| 4 | 预计算并落盘"已标签化"的数据集 | 大 | 大（存储翻倍） |

**(m) ★ 2026-11-20 16:00 调度规则（基于上面的真实原因修订）**

1. ★ **106 与 107/126 的 c32 速度差主要来自 CPU 单核性能与磁盘，不是"106 内存不足"**；
   ⇒ 之前的"c32 不要放 106"**降级为经验建议**（106 实测 25 min/轮，107 约 21，126 约 22），不再作为硬规则。
2. ★ **真正的优化点是数据管线**（上表 1–3）；在修好它之前，**所有 run 的 ETA 都按 ~120 样本/s 估**。
3. ★ 106 上的 D 单独 run **不打断**，按原样跑完（e11/40，预计 ~03:30）。

**(m) ★ 2026-11-20 16:00 决定：106 上的 D 单独 run **不打断**，按原样跑完（e11/40，预计 ~03:30）**

**(n) ★★★★★ 2026-11-20 16:40 数据管线修复：**`sample()` 从 5.4–6.5 ms 降到 0.65–0.97 ms（约 10×）**

| 项 | 修复前 | ★ 修复后 |
|---|---|---|
| 单样本成本 | 5.4–6.5 ms | ★ **0.65–0.97 ms** |
| 端到端装载吞吐（2 000 样本）| ~120 样本/s | ★ **1 200–1 530 样本/s** |
| 6 线程相对串行 | **0.80×（更慢）** | 0.9–1.1×（≈无收益，现已不必加 workers）|
| 预计单轮（183 624 样本）| 1 500 s（25 min）| ★ **装载 ~150 s，且可与 GPU 重叠 ⇒ 由 GPU 决定** |

**两处改动（都在 `depth3/ai_train/`）**

1. ★ **`fast_label.modulate`**：把 `dd_label.modulate` 的"逐符号 Python 循环"改成整块 NumPy 运算
   （原实现占 `sample()` 的 **52%**，且**持有 GIL** ⇒ 多线程无效）。
   **逐位等价**：`fast_label.verify_agreement()` 对四种调制各 20 组随机比特验证，**最大误差 0.0**。
   ★ 原 `dd_label.py` **未修改**（它仍是数据生成的权威来源）。
2. ★ **几何缓存**（`depth3._cached`）：`data_re_mask` / `data_re_indices` / `loss_weights_cond` /
   `llr_valid_mask_cond` / `allocated_subcarriers` 只依赖 `(allocation, DM-RS, 调制, UCI)`，
   而后者在 183k 样本里只有少数组合 ⇒ 按哈希键记忆化；返回的数组设为**只读**，防止调用方改写共享副本。

**★ 使用建议**

- ★ **`--workers` 现在给 0–2 即可**（0 实测最快：1 530 样本/s）；多线程已无收益。
- ★ 新的 ETA 估算：**以 GPU 为准**，装载不再是瓶颈（除非数据集不在本地 NVMe 上）。

**仍可继续的加速方向（按需）**

| 序 | 方式 | 预期 | 备注 |
|---|---|---|---|
| 1 | **进程池替代线程池** | 若将来单样本成本又变高才需要 | 现在不必（装载已不是瓶颈）|
| 2 | **更大 batch（32/64）** | 减少每批开销、提高 GPU 占用 | 需看显存 |
| 3 | **`tf.data` + `interleave`** | 与 GPU 更细粒度重叠 | 改动大 |
| 4 | **把标签计算搬到 GPU** | 彻底移除 CPU 侧成本 | 改动大，且当前已够快 |
| 5 | 预计算数据集落盘 | 装载≈0 | 存储 2–3 倍，暂不需要 |

**(o) ★★★ 2026-11-20 17:25 修复后的实测：106 从 1 490 s/轮 降到 **约 900 s/轮（1.7×）**，瓶颈已转到 GPU 步本身**

| 机器 | 修复前 | ★ 修复后（实测）| 说明 |
|---|---|---|---|
| **106**（D 单独，batch 16）| 1 490 s/轮 | ★ **约 900 s/轮（15 min）** | e14 16:57 → e15 17:12 |
| 107 / 126 | 1 372 / 1 700 s | 待确认（本轮刚重启）| — |

**为什么不是 10×**：装载已不再是瓶颈（≈180 s/轮且可与 GPU 重叠），
★ **剩下的是 GPU 步本身：约 0.08 s/batch（batch 16）** ⇒ **c32 这个小模型的 GPU 效率很低**（算子多、张量小、XLA 开销）。
⇒ **后续要更快，方向不是"再优化装载"，而是"让每步更值"：**

| 序 | 方式 | 预期 |
|---|---|---|
| ★ 1 | **batch 32/64**（每步算更多样本，摊薄固定开销）| 可能 1.5–2× |
| 2 | `tf.data` 静态形状 + 融合 | 中 |
| 3 | 减少每步的算子数（例如把 label 平面改成在损失里按需构造）| 中 |

**★ 2026-11-20 17:10 三个 run 已全部"新代码 + 断点续训"重启**（`--resume`），并把 `--bler-samples` 从 24 降到 **0**
（训练内的 LDPC 解码会让某个监控轮额外占用数十分钟；健康检查改用离线的 `analyse_llr_profile.py`）。

**(p) ★ 2026-11-21 23:05 HARQ：AI 臂也能做重传合并，且必须做对等比较**

| 项 | 说明 |
|---|---|
| ★ 工具支持 | `ul_chain_replay --also <donor> --harq-chain`：把同一 HARQ 进程的多次传输**合并软比特**，与后端无关 |
| ★ 我们的历史数据 | **全部是 self-only（没用 HARQ）** ⇒ "vs CPU+HARQ" 是不对等比较 |
| ★ 新脚本 | `work_tmp/measurement/measure_harq.py <index_harq_only.csv> <bundle> <out.csv> <corpus> [limit]` |
| CPU 基线口径 | self = 114 122 976；+HARQ = **124 839 376**（3 496 个 HARQ-only 单元贡献 10 716 400）|
| ★ 对等比较 | **AI self ＋ AI(HARQ-only units) vs 124 839 376** |

