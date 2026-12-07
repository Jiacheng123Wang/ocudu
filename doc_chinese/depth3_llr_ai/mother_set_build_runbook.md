# 建库 runbook：从 dump ＋ 原始采集到「全库母集」

> **用途**：给定一条已 dump 的腿（`tb_<leg>/`）和它的原始采集（`<leg>/`），一路做到
> `<leg>_<MOD>_<self|harq>.npz`，并用**六项判据**验收；然后把同样的事重复 100 条腿，得到一个可抽取的全库母集。
> **本文是这条流水线的唯一操作入口**：照抄即可复现，不需要再读别的文档。
> **上位文档**：`corpus_to_training_to_measurement_db_manual.md` §7（母集的定义与"为什么不用 select_by_bin"）、
> `single_leg_dump_runbook.md`（dump 从 tar.gz 到 `index.csv`/`tb/`，本文的前一步）、
> `dump_workflow_memo.md`（dump 侧的实测账）。
> **实测日期**：2026-11-27（本机 Apple M4 Pro，14 核／64 GB／macOS；T7 APFS；母集写 Eaget_HD APFS）。
> **实测腿**：`s2_amc_iperf_1103i`（50 000 接收，AMC，dump 解码上限 20）。
> ★ 本文的每个数字都是那一天实测；数字随腿而变，**判据不变**。
> 占位符：`<leg>` ＝ 腿名，`<dump>` ＝ `…/tb_<leg>`，`<cap>` ＝ `…/<leg>`（原始采集目录），`<out>` ＝ 母集根。

---

## 0. 一分钟版（单腿，复制即可跑）

```bash
# ── 变量区：换腿只改第一行 ──────────────────────────────────────────────
LEG=s2_amc_iperf_1103i
REPO=/Users/jiachengwang/dev/ocudu
CORPUS=/Volumes/T7_Corpus/corpus              # 原始采集 + dump 都在这里
OUT=/Volumes/Eaget_HD/datasets_full_s2_amc    # 母集根（一条腿 8 个 npz，平铺）
PY=$HOME/ai_ce_work/venv/bin/python
TOOL=$REPO/lib/phy/upper/ai_signal_processors/depth3/ai_train/build_mother_set.sh
DUMP=$CORPUS/tb_$LEG
mkdir -p ~/ai_depth3/logs_build_full_s2_amc          # tee 的目标目录

# ① 输入验收（三条判据；不等就不要往下跑）
python3 - "$DUMP" <<'PY'
import sys, os, csv
out = sys.argv[1]
us = [l.strip() for l in open(os.path.join(out, "units.txt")) if l.strip()]
with_bin = sum(1 for u in us if os.path.exists(u[:-4] + ".bin"))
rows = sum(1 for _ in open(os.path.join(out, "index.csv"))) - 1
lab = [r["label_from"] for r in csv.DictReader(open(os.path.join(out, "index_harq.csv")))]
print(f"units={len(us)} with_bin={with_bin} index_rows={rows} "
      f"self+harq={sum(1 for x in lab if x in ('self','harq'))} tb={len(os.listdir(os.path.join(out,'tb')))}")
PY
# 本腿预期：units=50000 with_bin=50000 index_rows=50000 self+harq=42749 tb=42749

# ② 记基线（建库会重跑 backfill，理论上不改这些文件；事后用它对账）
( cd "$DUMP" && md5 -r index.csv index_self.csv index_harq_only.csv index_ko.csv units.txt chain_iters.csv ) \
  > /tmp/${LEG}_dump_md5_before.txt

# ③ 建库（约 38 分钟／腿；REQUIRE_ITERATIONS=1 见 §2.3）
cd "$REPO"
TRAIN=$REPO DUMP_ROOT=$CORPUS CORPUS_ROOT=$CORPUS OUT=$OUT PY=$PY \
JOBS=1 CHUNK=8000 REQUIRE_ITERATIONS=1 \
  bash "$TOOL" "$LEG" 2>&1 | tee ~/ai_depth3/logs_build_full_s2_amc/$LEG.log
# ★ 2026-12-07 起 builder 默认带「观察级质量闸」（§4.6）：日志会多一行
#    "N sample(s) rejected by the observation-level quality gate"；
#    这批拒绝已计入 ④ 的 rejected 总数（§5.2）。

# ④ 验收（六项里的 1–3 项：个数 / 样本数 / 字段；第 5 项见 §5.5 的 md5 diff）
python3 - "$OUT" "$LEG" "$DUMP" <<'PY'
import sys, os, glob, csv, numpy as np
out, leg, dump = sys.argv[1], sys.argv[2], sys.argv[3]
files = sorted(glob.glob(os.path.join(out, leg + "_*.npz")))
tot = 0; bad = []
for p in files:
    d = np.load(p, allow_pickle=True); n = len(d["X"]); tot += n
    miss = {"iterations", "iterations_max", "unit"} - set(d.files)
    unk = (int((d["iterations"] < 0).sum()) + int((d["iterations_max"] < 0).sum())) if "iterations" in d.files else 2 * n
    if miss or unk:
        bad.append(f"{os.path.basename(p)} missing={sorted(miss)} unknown_iterations={unk}")
self_rows = len(list(csv.DictReader(open(os.path.join(dump, "index_self.csv")))))
harq_rows = len(list(csv.DictReader(open(os.path.join(dump, "index_harq_only.csv")))))
print(f"files={len(files)} samples={tot} | index self={self_rows} harq_first={harq_rows} | "
      f"rejected={self_rows + harq_rows - tot}")
for line in bad: print("  BAD " + line)
print("OK" if files and not bad else "FINDINGS — 见 §9")
PY
# 本腿预期：files=8 samples=41987 | index self=37599 harq_first=4436 | rejected=48（★ 带建库闸后 rejected 会略增：质量闸拒的样本另计，见 §4.6/§5.2），且没有 BAD 行

# ⑤ 审计（第 4 项；预期末尾是 "--- findings ---" 紧跟 "none"）
~/ai_ce_work/venv/bin/python lib/phy/upper/ai_signal_processors/depth3/ai_train/check_depth3_dataset.py \
  --dir "$OUT" 2>&1 | tail -6
```

**收尾**（§7）：确认 `<out>` 里只有 `*.npz` 与两个库级文件（`_LIBRARY.md`、`_manifest_<leg>.csv`），
没有 `stage/`、`rows/`、`*_part*.npz`。

---

## 0.1 与手册 §7 的差异（**以本文为准**）

| 手册 §7 / §8 的说法 | 现在的事实（2026-11-27 实测） |
|---|---|
| `OUT=~/ai_depth3/datasets_full_s2` | 库根是**可配置**的；本批全库在 `/Volumes/Eaget_HD/datasets_full_s2_amc` |
| 单腿（单调制）22 min、峰值 11.4 GB | **8 个 (调制×群体) 一条腿 38 min 12 s**；`CHUNK=8000` 时**单进程峰值 2.17 GiB**（实测 2 328 526 848 B）|
| §8.1b「母集 npz 目前没有 `iterations`，builder 必须改」 | **已改完**：npz 现在有 `iterations`/`iterations_max`（共 **25 个成员**），抽屉也已有 `--w-critical/--w-critical5/--keep-unit` |
| `census_s2_mother.py` | 文件名是 **`census_mother_set.py`** |
| 建库第 1 步「`harq_backfill.py` 打 self/harq 标」 | 它还会读 `chain_iters.csv`（合并解码的迭代数）并写 `index_ko.csv` |
| dump 产物「另有 `stage/`、`rows/` 草稿，可删」 | dump 已经**随跑随删**（memo §10）；建库只读契约产物，见不到草稿 |
| 判据只有 `findings: none` | 本文用**六项**（§5），其中"样本数对账"和"dump 未被改动"是新增的 |
| §7 的 `TRAIN` 只用于 PY 默认值 | 仍然对，但 `TRAIN` 必须是**同时含 `build/` 与 `lib/` 的仓库根**，否则 builder 拒绝 import（`build_mother_set.sh:59`）|

---

## 1. 机器、路径与角色

### 1.1 五处路径

| 角色 | 位置 | 内容 |
|---|---|---|
| **原始采集** | `/Volumes/T7_Corpus/corpus/<leg>/` | `cap_*.txt/.bin/_h.bin/_ce.txt` ＋ **`tb_live/`** ＋ `logs/`（一条腿 ≈ 9.6 GB／29 万文件）|
| **dump** | `/Volumes/T7_Corpus/corpus/tb_<leg>/` | `index.csv`、`tb/`、五个群体索引、`chain_iters.csv`、`dump_meta.txt`（≈ 184 MiB）|
| **母集** | `/Volumes/Eaget_HD/datasets_full_s2_amc/` | `<leg>_<MOD>_<self\|harq>.npz`，平铺（本腿 8 个／2.3 GB）|
| 代码仓 | `/Users/jiachengwang/dev/ocudu` | `build_mother_set.sh`、`build_depth3_dataset.py`、`check_depth3_dataset.py`、`census_mother_set.py` |
| Python | `~/ai_ce_work/venv/bin/python`（3.11.15）| numpy 足够；不需要 GPU |
| 归档机 211 | `jwang@192.168.31.211:/mnt/corpus/s2_amc_corpus_tarballs/<leg>.tar.gz` | 原始采集归档，**102 个包**（95 ping ＋ 7 iperf）；采集被删后从这里恢复 |

约定：`build_mother_set.sh` 按 `DUMP=$DUMP_ROOT/tb_$LEG`、`CAP=$CORPUS_ROOT/$LEG` 找输入（`:65-66`），
**两个根可以不同**（本机现在都在 T7；历史上 dump 在 `~/ai_depth3/dump_s2*`，捕获在 T7）。

### 1.2 一条腿的容量预算（实测）

| 阶段 | 占用 | 说明 |
|---|---|---|
| 原始采集 | **9.6 GB** | 293 510 文件；50 000 个接收 × 4 文件 ＋ `tb_live` 93 507 ＋ `logs` 3 |
| dump | **184 MiB** | `tb/` 42 749 块 172 MiB ＋ 索引 5.2 MiB ＋ `units.txt` 3.4 ＋ `chain_iters` 0.43 |
| 母集 | **2.3 GB** | 8 个 npz；见 §1.3 |
| 建库临时 | **≈ 1.4 GB** | `QPSK_self` 分 3 片时，3 个 `_part*.npz` 同时存在（443+449+440 MB），合并后即删 |
| 峰值 | **≈ 12.5 GB** | 开跑前 T7 留 12 GiB、母集盘留 5 GiB 即可（不是 20 GiB）|

### 1.3 产物构成（本腿实测）

| npz | 样本 | 体积 | 备注 |
|---|---|---|---|
| `QPSK_self` | 21 358 | 1.33 GB | 分 3 片建（7 120/7 120/7 118），流式合并 |
| `QPSK_harq` | 166 | 9.2 MB | |
| `16QAM_self` | 6 894 | 360 MB | |
| `16QAM_harq` | 158 | 9.2 MB | 候选 160，2 个无迭代数被丢 |
| `64QAM_self` | 7 473 | 364 MB | 候选 7 476，3 个 DM-RS 拒 |
| `64QAM_harq` | 1 246 | 73 MB | 候选 1 255，5 个 DM-RS ＋ 4 个无迭代数 |
| `256QAM_self` | 1 862 | 69 MB | 候选 1 871，9 个 DM-RS 拒 |
| `256QAM_harq` | 2 830 | 148 MB | 候选 2 839，7 个 DM-RS ＋ 2 个无迭代数 |
| **合计** | **41 987** | **2.3 GB** | self 37 587 ＋ harq 4 400 |

---

## 2. 步骤 0：代码、Python 与三个开关

### 2.1 为什么先做

`build_mother_set.sh` 只负责**编排**（打标 → 数调制 → 逐对建 → 审计），真正的样本由
`build_depth3_dataset.py` 产出。三件事容易在别的机器上漏，且**都不会报错**：

| 漏了 | 症状 |
|---|---|
| `TRAIN` 不是含 `build/` ＋ `lib/` 的仓库根 | builder 直接拒绝 import（有守卫，会报错，算幸运的）|
| `PY` 指到没有 numpy 的解释器 | 同上，报错 |
| `REQUIRE_ITERATIONS` 没设 | 少数字段为 `-1` 的样本混进母集（**静默**，见 §2.3）|

### 2.2 前置检查（一条命令一批）

```bash
cd /Users/jiachengwang/dev/ocudu
git log -1 --format='%h %ad %s' --date=iso          # 记下这个提交 = 本批库的代码版本
~/ai_ce_work/venv/bin/python -c "import numpy; print('numpy', numpy.__version__)"
bash -n lib/phy/upper/ai_signal_processors/depth3/ai_train/build_mother_set.sh && echo "script ok"
df -h /Volumes/T7_Corpus /Volumes/Eaget_HD | tail -2   # T7 ≥ 12 GiB、母集盘 ≥ 5 GiB
ls -d /Volumes/T7_Corpus/corpus/tb_<leg> /Volumes/T7_Corpus/corpus/<leg>   # 两个输入都在
```

### 2.3 四个开关（决定产物内容，不只是速度）

| 变量 | 本批取值 | 作用 | 不这么设会怎样 |
|---|---|---|---|
| **`REQUIRE_ITERATIONS`** | **1** | 丢掉 `iterations`/`iterations_max` 为 `-1`（未知）的样本 | 母集里混入"难度未知"的样本；抽屉把 `-1` 当**容易**，加权会偏 |
| **`CHUNK`** | **8000** | 单进程最多组装 8 000 样本，超出就切片 ＋ 流式合并 | 一条腿单进程峰值 ~11–25 GB；多腿并行会 OOM |
| **`GAP_SLOTS`** | 200（默认）| 传给 `harq_backfill.py` 的链间隙护栏 | 调小会切断真链，harq 变少（文档注明：规则本身没有间隙护栏，这里故意放宽到"惰性"）|
| ★ **`--no-quality-gate`**（builder 参数，**默认开**）| **不传** | ★ **观察级质量闸**：按 8 段 SNR 的 `pilot_ls_ratio` 下界 ＋ `sigma2`/SNR 残差 ≥ **−12 dB**，把**明显 TB/采集配对错**的样本挡在母集之外（§4.6）| 传了它就回到 2026-12-07 之前：坏样本可进入母集，只能靠抽取闸事后过滤 |

`JOBS` 是**一条腿内几对同时建**；本批用 **1**（并行放在腿之间，见 §6）。

### 2.4 哪些情况会产出 `-1`

| 情况 | 会不会进母集 |
|---|---|
| dump 是 **7 列**的旧索引（2026-11-26 之前，**没有 `iterations_max`**）| 两列都**按列名**解析 ⇒ `iterations_max = -1` ⇒ `REQUIRE_ITERATIONS=1` 下**一个样本都建不出来**（`no samples produced` 失败 —— 这是**好事**，逼你换新 dump）|
| self 样本 | 永远有值（自己解出）|
| harq 样本的**合并解码**没被记录：标签来自空中链 `tb_live`，离线链回放没解出，且采集早于 `dd_meta` 的迭代列 | **丢弃**（本腿 8 个，占 0.02%）|
| 重传单元（`new_data=0`）| 它们本来就不是样本（`no-buffer`），在 `index_ko.csv` 里 |

---

## 3. 步骤 1：输入验收

### 3.1 dump 的三条判据（与 dump runbook §6 相同）

```bash
DUMP=/Volumes/T7_Corpus/corpus/tb_<leg>
python3 - "$DUMP" <<'PY'
import sys, os, csv
out = sys.argv[1]
us = [l.strip() for l in open(os.path.join(out, "units.txt")) if l.strip()]
with_bin = sum(1 for u in us if os.path.exists(u[:-4] + ".bin"))
rows = sum(1 for _ in open(os.path.join(out, "index.csv"))) - 1
ok = sum(1 for l in open(os.path.join(out, "index.csv")) if ",OK," in l)
print(f"units={len(us)} with_bin={with_bin} index_rows={rows} crc_ok={ok}")
PY
```

| # | 判据 | 不等的含义 |
|---|---|---|
| 1 | `index.csv` 行数 ＝ 有 `.bin` 的单元数 | 有单元没跑完／清单与语料不符 |
| 2 | `index.csv` 行数 ＝ `units.txt` 行数 | 拼装丢了行 |
| 3 | 通过 1、2 且 `crc_ok > 0` | 整腿全 KO ⇒ 配置/二进制/解包有问题 |

本腿：`units=50000 with_bin=50000 index_rows=50000 crc_ok=37599`。

**另外必看一眼索引的表头**（决定"能不能建出带难度标签的母集"）：

```bash
head -1 "$DUMP/index.csv"
# 必须是：unit,tb_bits,crc,sinr_db,iterations,iterations_max,slot,tbs_bytes   ← 8 列
# 7 列（没有 iterations_max）的是 2026-11-26 之前的 dump：建库会被 REQUIRE_ITERATIONS=1 全部拒绝（§2.4）
```

★ **再看一眼 `dump_meta.txt` 的 `binary_mtime`**：早于 **2026-11-27 20:57:54** 的 dump，其 harq 行可能带
`iterations=0` —— 真实含义是"均值不足 1 轮"（旧 replay 把 float 均值截断了），不是"没解出来"。建库会把
CRC-OK 的 0 夹到 1，不需要额外处理；但**直接拿这种 dump 做分析**时要知道这个口径（§9 坑 #22）。

### 3.2 采集目录必须**同一条腿、且含 `tb_live/`**

`build_mother_set.sh` 需要 `<cap>` 做三件事：读 `.txt` 侧车决定**调制/带宽/邻道**（census）、
读 `.bin`/`_h.bin` 建平面、读 `tb_live/` 给 **harq 找 donor**。缺了会怎样（本腿实测）：

| 输入状态 | self | harq 首传 | ko | 说明 |
|---|---|---|---|---|
| dump ＋ 采集（含 `tb_live/`）| 37 599 | **4 436** | 7 251 | 标准 |
| dump ＋ 采集，但**删掉 `tb_live/`** | 37 599 | **4 425**（−11）| 7 612 | 少掉的 11 个正好是"只能靠 live 解码、离线链回放没复现"的那批 |
| 只有 dump（没有采集目录）| — | — | — | 脚本直接 `SKIP: no capture directory`，一步都建不了 |

⇒ **建库要在原始采集还在盘上的时候做**。2026-11-27 12:45 起 dump 批处理**保留**采集（`dump_workflow_memo.md` §15），
但 T7 只有 660 GiB、放不下 102 条腿的采集，所以操作者会在"该腿建库完成"之后才删。
如果发现采集已被删（或该腿从未解包），先按 `single_leg_dump_runbook.md` §3.2 从 211 重新解包（**2–4 分钟/腿**），再建库。

### 3.3 记录 dump 基线（证明建库不改 dump）

`build_mother_set.sh` 第 1 步会**在 dump 目录上重跑** `harq_backfill.py`（写 `index_self.csv`、
`index_harq_only.csv`、`index_harq.csv`、`index_ko.csv`）。这是幂等的（本腿 7 个文件 md5 前后**逐字节相同**），
但要留证据：

```bash
( cd "$DUMP" && md5 -r index.csv index_self.csv index_harq_only.csv index_ko.csv units.txt chain_iters.csv ) \
  > /tmp/<leg>_dump_md5_before.txt
# 建库后
diff <(sort /tmp/<leg>_dump_md5_before.txt) <(cd "$DUMP" && md5 -r index.csv index_self.csv index_harq_only.csv index_ko.csv units.txt chain_iters.csv | sort) \
  && echo "dump unchanged"
```

> ★ 若 `index_*.csv` 变了，先看是不是 dump 目录里缺 `chain_iters.csv`（缺了会把 harq 的合并迭代数**抹掉**、
> 退回"首传失败值"）。它必须和 `index.csv` 同目录。

### 3.4 `dump_meta.txt` 的 `ldpc_iterations`：这是"这份库能不能用来测量"的标记

| 值 | 含义 | 能用它做什么 |
|---|---|---|
| **6** | 与空中链（`pusch_dec_max_iterations`）一致＝**参考判决** | 训练 ＋ 门控/尺子/验收对比 |
| **20**（本批默认）| 更强的解码器：多出空中链解不出的样本 | **训练可以**；**不能**拿去和经典链做门控/尺子对比 |

本腿是 `ldpc_iterations=20`：比 cap 6 多 **852** 个有 ground truth 的样本（其中 824 个从"借 donor 标签"升级为"自己解出"）。
这份母集因此**不适合**做"AI vs 经典链"的测量数据集；测量要用 cap 6 的 dump 重新建的那一份。

---

## 4. 步骤 2：跑建库

### 4.1 命令（本腿实跑的那条）

```bash
cd /Users/jiachengwang/dev/ocudu
TRAIN=$PWD \
DUMP_ROOT=/Volumes/T7_Corpus/corpus \
CORPUS_ROOT=/Volumes/T7_Corpus/corpus \
OUT=/Volumes/Eaget_HD/datasets_full_s2_amc \
PY=$HOME/ai_ce_work/venv/bin/python \
JOBS=1 CHUNK=8000 REQUIRE_ITERATIONS=1 \
bash lib/phy/upper/ai_signal_processors/depth3/ai_train/build_mother_set.sh <leg> \
  2>&1 | tee ~/ai_depth3/logs_build_full_s2_amc/<leg>.log
```

建议在 `tmux` 里跑；单腿 38 分钟，中途断网/锁屏都不影响（纯本地 CPU＋磁盘）。

### 4.2 环境变量表

| 变量 | 本批取值 | 作用 | 坑 |
|---|---|---|---|
| `TRAIN` | 仓库根 | 默认值来源 ＋ builder 的"仓库根"判据 | 必须是含 `build/` 与 `lib/` 的目录；否则 builder 拒绝 import |
| `DUMP_ROOT` | `/Volumes/T7_Corpus/corpus` | dump 在 `$DUMP_ROOT/tb_<leg>` | 给错＝`SKIP: no index.csv` |
| `CORPUS_ROOT` | `/Volumes/T7_Corpus/corpus` | 采集在 `$CORPUS_ROOT/<leg>` | 给错＝`SKIP: no capture directory` |
| `OUT` | `/Volumes/Eaget_HD/datasets_full_s2_amc` | 母集根（**平铺**）| ★ 不要给成"每条腿一个子目录"：下游 `draw_train_set_w2.py` 用 `glob(*.npz)` 扫平铺目录 |
| `PY` | `~/ai_ce_work/venv/bin/python` | 解释器 | 默认是 `$TRAIN/.venv/bin/python`，仓库里没有 `.venv` |
| `JOBS` | **1** | 一条腿内几对同时建 | 并行放在腿之间更划算（§6），腿内并行只省墙钟、不改内容 |
| `CHUNK` | **8000** | 单进程样本上限 | 0 = 不限（峰值可到 11–25 GB）|
| `REQUIRE_ITERATIONS` | **1** | 丢无迭代数的样本 | 见 §2.3 |
| `GAP_SLOTS` | 200 | 链间隙护栏 | 调小会切断真链 |
| `MODS` | 默认四种 | 只建指定的调制 | 调试用；正常不要设 |

### 4.3 脚本内部做五步（每步都有判据）

| 步 | 做什么 | 判据／产物 |
|---|---|---|
| 1 | `harq_backfill.py`：按 HARQ 链给每个单元打 **self / harq / none**；donor 取 live 优先、链回放兜底；合并迭代数按 **live > 链回放 > donor 自解** 的优先级填 | 打印 `self=… harq=… ko=…`；写出四个索引 |
| 2 | 扫 `cap_*.txt` 侧车统计**实际存在的调制**（★ 不从腿名推）| `modulations present:` 列出几种 ⇒ 就建几种 × 2 个群体 |
| 3 | 每个 (调制, 来源) 直接调 `build_depth3_dataset.py`（**不走 `select_by_bin`/配额**）| 每个 npz 写出；`--count-only` 先算片数 |
| 4 | `check_depth3_dataset.py` 只审计**本腿**的 npz | **`findings: none`** |
| 5 | `write_manifest.py` 写 `_manifest_<leg>.csv`（逐 (调制,群体) 的 samples／index_rows／rejected）| 12 行表格 ＋ `wrote …csv`。★ 必须在**采集还在盘上**时写：调制只存在于每单元的 PDU 侧车，`index.csv` 里没有 |

> ★ **为什么不走 `select_by_bin.py`**：它是**抽样**工具（按箱配额），而且"无限配额"曾经静默沿用抽样账本、
> 不报错地浪费过数小时。母集要**全量**，所以脚本从不碰配额机制。
>
> ★ **第 5 步失败只告警、不使建库失败**：npz 才是产物，重跑一次脚本就能重建 manifest。但**采集一旦被回收，
> manifest 就补不出来了**（除非重新解包）—— 这也是 watcher 在 `rm -rf <cap>` 之前必须先跑完建库的原因。

### 4.4 进度怎么看

日志里每 25 个单元一行 `... N/M units, N samples`；每个 npz 写完一行 `wrote …: N samples`。
不想盯日志就看目录（npz 出现＝该对完成）：

```bash
watch -n 30 'ls -lh /Volumes/Eaget_HD/datasets_full_s2_amc/*.npz | tail -5; echo; ls /Volumes/Eaget_HD/datasets_full_s2_amc/*_part*.npz 2>/dev/null | wc -l'
```

### 4.5 典型耗时（本腿实测，`JOBS=1 CHUNK=8000`）

| 阶段 | 耗时 | 备注 |
|---|---|---|
| 打标 ＋ 调制普查 | **≈ 1 min** | 读 5 万个 PDU 侧车 |
| `QPSK_self`（3 片）| **≈ 16 min** | 7 120 样本/片；单片 8 000 样本实测 **229.6 s**、峰值 **2.17 GiB** |
| 其余 7 对 | **≈ 21 min** | QPSK_harq 11:57 → 256QAM_harq 12:18 |
| 审计 ＋ 合并 | **< 1 min** | |
| **合计** | **38 min 12 s**（11:40:55 → 12:19:07）| 41 987 样本 ⇒ **≈ 54 ms/样本**（含空转与 I/O）|

---

### 4.6 ★★ 观察级质量闸（2026-12-07 起，默认开）

建库时对**每个 real 样本**做一次保守检查，把"明显异常"的样本挡在母集之外；细标定仍由**抽取闸**
（`quality_gates.py` v2，见 `s2w2v1_dataset_extraction_memo.md` §21/§22）负责，两层互补：

| 规则 | 值 | 作用 |
|---|---|---|
| `pilot_ls_ratio` 下界 | 按 **8 段 SNR**：`<0` 0.75、`0-5` 0.82、`5-10` 0.91、`10-15` 0.96、`15-20` 0.985、`20-25` 0.99、`25-30` 0.995、`≥30` 0.997 | 拒 TB/采集配对错（高 SNR 的 0.80–0.92）而**不误杀**低 SNR 的正常样本（0.85–0.97）|
| `pilot_ls_ratio` 上界 | 1.05 | 拒异常偏高 |
| `delta_db = −10·log10(sigma2/r²) − snr_nominal` | **≥ −12 dB**（且 ≤ +40）| 残差超过 CE 隐含噪声 ~16× ⇒ TB/采集错 |

- **怎么读日志**：`N sample(s) rejected by the observation-level quality gate, first few:` ＋ 前几条原因
  （`pilot_ls_ratio 0.87 < 0.99 at 20-25 dB` / `sigma2/SNR residual −20.9 dB < −12.0 dB ...`）；
- **正常腿的量级**：母集实测总拒绝率 **0.66%**；高 SNR 腿 ~0.3–0.8%，低 SNR 腿（`<0` 占多）~5–10%；
- ★ **异常信号**：某条腿拒绝率 **>5%（高 SNR 腿）** 或日志里成批 `pilot_ls_ratio … < …` ⇒ 该腿的 **TB/采集配对**
  可能有问题，**先查上游**（w2 的 `1030a/1030d`、s2 的 `1103f/g/d` 就是例子：2 PRB 的坏行 100% 被拒）；
- **回退**：`--no-quality-gate` 只在复现 2026-12-07 之前的母集时用；正常建库不要关；
- **与抽取闸的关系**：建库闸是"第一层"（保守、绝对阈值），抽取闸是"第二层"（按 (mod,width,seg) 细标定）；
  旧母集是建库闸之前建的，所以抽取闸仍必须保留。

---

## 5. 步骤 3：六项验收

### 5.1 契约：npz 个数 ＝ 2 × 调制数

```bash
ls /Volumes/Eaget_HD/datasets_full_s2_amc/<leg>_*.npz | wc -l
grep -A6 'modulations present' ~/ai_depth3/logs_build_full_s2_amc/<leg>.log
```

本腿：4 种调制 ⇒ **8 个**。某调制**没有 harq** 时脚本容忍（`no samples produced` 不算失败），
这时会少一个文件 —— 以日志里的 `populations:` 行和 `no samples produced` 为准。

### 5.2 样本数对账（**新增判据，最容易发现"建少了"**）

样本数必须等于该 (调制, 群体) 的 index 行数，**减去**两类被拒：

| 类别 | 本腿 | 原因 |
|---|---|---|
| DM-RS 一致性检查 | **40** | `the pilot LS does not match the data-aided channel`（信道与导频的自洽检查；§18(c) 记过）|
| 无迭代数（`REQUIRE_ITERATIONS=1`）| **8** | 见 §2.4 |
| ★ **观察级质量闸**（2026-12-07 起）| 视腿而定（正常 ~0.3–0.8%，低 SNR 腿 ~5–10%）| §4.6；日志 `N sample(s) rejected by the observation-level quality gate` |

```bash
python3 - /Volumes/Eaget_HD/datasets_full_s2_amc /Volumes/T7_Corpus/corpus/tb_<leg> <leg> <<'PY'
import sys, os, glob, csv, numpy as np
out, dump, leg = sys.argv[1], sys.argv[2], sys.argv[3]
built = {}
for p in glob.glob(os.path.join(out, leg + "_*.npz")):
    mod = [m for m in ("QPSK","16QAM","64QAM","256QAM") if m in os.path.basename(p)][0]
    pop = "harq" if p.endswith("_harq.npz") else "self"
    built[(mod, pop)] = len(np.load(p, allow_pickle=True)["X"])
# index 里每种调制有多少行：读侧车（builder 也是这么判的）
def mod_of(unit):
    with open(os.path.join(os.path.dirname(dump.rstrip("/")), leg, unit + ".txt")) as h:
        for line in h:
            if line.startswith("modulation="):
                return line.strip().split("=", 1)[1]
manifest = []
for pop, idx in (("self", "index_self.csv"), ("harq", "index_harq_only.csv")):
    rows = list(csv.DictReader(open(os.path.join(dump, idx))))
    per = {}
    for r in rows:
        try: m = mod_of(r["unit"])
        except OSError: continue
        per[m] = per.get(m, 0) + 1
    for m, n in sorted(per.items()):
        got = built.get((m, pop), 0)
        print(f"{m:6s} {pop:4s} index={n:6d} built={got:6d} rejected={n - got:3d}")
        manifest.append([leg, m, pop, got, n, n - got])
print("total built:", sum(built.values()))
path = f"/tmp/{leg}_manifest_recheck.csv"     # 独立复算，写到 /tmp，再与库里的那份逐行比
with open(path, "w", newline="") as fh:
    w = csv.writer(fh); w.writerow(["leg","modulation","population","samples","index_rows","rejected_total"])
    w.writerows(manifest)
print("wrote", path)
PY
# 本腿：41987（self 37587 = 37599−12；harq 4400 = 4436−28−8）
# 与建库自己写的那份必须逐行相同：
diff /tmp/<leg>_manifest_recheck.csv /Volumes/Eaget_HD/datasets_full_s2_amc/_manifest_<leg>.csv \
  && echo "manifest matches"
```

判据：**每个 `rejected` 都应是"DM-RS 拒 ＋ 无迭代数 ＋ 观察级质量闸"的可解释数目**
（日志里有 `N unit(s) skipped` 与 `N sample(s) rejected by the observation-level quality gate` 逐对记录）；
出现无法解释的缺额（例如整片没写）就是失败。

### 5.3 字段验收：每个样本都要有 `iterations`/`iterations_max`/`unit`

```bash
python3 - /Volumes/Eaget_HD/datasets_full_s2_amc <leg> <<'PY'
import sys, os, glob, numpy as np
for p in sorted(glob.glob(os.path.join(sys.argv[1], sys.argv[2] + "_*.npz"))):
    d = np.load(p, allow_pickle=True); n = len(d["X"])
    it, im = d["iterations"], d["iterations_max"]
    print(f"{os.path.basename(p):40s} n={n:6d} members={len(d.files)} "
          f"unknown={int((it<0).sum())}/{int((im<0).sum())} "
          f"zero={int((it==0).sum())}/{int((im==0).sum())} unit={'unit' in d.files}")
PY
# 本腿：8 个文件、25 成员、unknown 与 zero 全 0
```

★ **`zero` 必须为 0**：CRC-OK 的样本不可能"用 0 轮解出来"。0 来自 2026-11-27 之前的 replay 把
float 均值截断（见 §9 坑 #22）；建库现在会把 OK 行的 0 夹到 1，历史 npz 用 `clamp_iterations.py` 修。

**口径**（下游 `draw_train_set_w2.py --w-critical` 依赖）：

| 值 | 含义 |
|---|---|
| 1–20 | 实际 LDPC 迭代数（本批 cap 20）|
| 0 | 解码失败 —— 本库不含 |
| −1 | 未知 —— **本库不含**（`REQUIRE_ITERATIONS=1` 已丢）|

`iterations` 是**码块均值**，`iterations_max` 是**最差码块**的值；后者才能看出"均值掩盖了难码块"。

### 5.4 审计：`findings: none`

```bash
~/ai_ce_work/venv/bin/python \
  lib/phy/upper/ai_signal_processors/depth3/ai_train/check_depth3_dataset.py \
  --dir /Volumes/Eaget_HD/datasets_full_s2_amc 2>&1 | tail -12
```

它检查形状（`(612, 64)`）、dtype（`float16`）、比特平衡（≈0.500）、SNR 合理区间、授权宽度范围。
本腿输出：`shapes {(612, 64)} dtypes {'float16'} findings none`。

### 5.5 dump 未被改动

见 §3.3 的 `diff`。本腿 7 个文件 md5 全同。

### 5.6 分箱盘点 ＋ manifest

```bash
~/ai_ce_work/venv/bin/python \
  lib/phy/upper/ai_signal_processors/depth3/ai_train/census_mother_set.py \
  --dir /Volumes/Eaget_HD/datasets_full_s2_amc --csv /tmp/<leg>_census.csv --caps 2500:250,8000:800
```

本腿：**113/224 箱非空**；均匀抽取投影 **28 469**（2 500/250）／**39 834**（8 000/800）。

**manifest 由建库自己写出**（§4.3 第 5 步）：`<out>/_manifest_<leg>.csv`，列
`leg,modulation,population,samples,index_rows,rejected_total`。本腿 8 行，合计 41 987。
它让"建少了"可见 —— 审计只检查**存在**的样本，不检查**应该存在**的样本。

复核：把 §5.2 的脚本再跑一遍（它独立复算同样的表），输出写到 `/tmp` 再与库里的 manifest 比，**必须逐行相同**。

> ★ 分箱盘点看**母集侧**（只含可解码样本）；捕获侧（`census_bins.py`）用来判断"下一腿该补哪个格子"。
> 抽取时**按箱均匀、不按尺子加权**（手册 §7.1.4 的口径不变）。

### 5.7 与 cap 6 版本的对照（**有截止日期，不要拖**）

211 上留着两份 cap-6 参考，用途不同：

| 参考 | 路径 | 对照的层级 |
|---|---|---|
| cap-6 **dump** 归档 | `/mnt/corpus/s2_amc_tb_tarballs/tb_<leg>.tar.gz` | dump 层（`index.csv` 的 crc / sinr / iterations）|
| cap-6 **母集** | `/mnt/corpus/datasets_full_s2_amc_Cap6Save/`（740 个 npz）| 母集层（成员的 unit／TB 标签／X／H）|

★★ **它们只保留到 cap-20 全库建完为止，之后整体删除**（2026-11-27 定）。⇒ **对照必须在那之前做完**，
删掉之后既不能重建 cap-6 母集，也不能再做 dump 层对照。

**已做的对照（2026-11-27，母集层）**：1103i–o 七条腿，结论是

- cap6 ⊂ cap20，**唯一缺口**是"无迭代数被 `REQUIRE_ITERATIONS=1` 丢弃"的那批（逐腿 8/8/64/122/12/1/1，
  另有 cap6 外的 32 个同上丢弃）；
- 共有样本 **TB 标签 0 处不同**（按 `ceil(nof_tb_bits/8)` 有效字节比 md5，258 142 个共有单元）；
- 群体迁移：harq→self 共 5 336 个。

**做法**（不必搬 2 GB）：只取 cap-6 npz 的 `unit` 与 `tb_bits` 两个**小成员**，与本库逐样本比 md5；
membership 的差集必须**全部**落在 `index_harq_only.csv` 里 `iterations` 为空的那批上，否则就是真缺失。

```bash
# 在 211 上流式取两个小成员（不落整包、不读 X/H）
ssh jwang@192.168.31.211 'python3 - --dir /mnt/corpus/datasets_full_s2_amc_Cap6Save --leg <leg> --out /tmp/cap6_units.csv' < npz_units.py
ssh jwang@192.168.31.211 'python3 - --dir /mnt/corpus/datasets_full_s2_amc_Cap6Save --leg <leg> --out /tmp/cap6_labels.csv' < npz_labels.py
```

> ★ 比 `tb_bits` 时**必须**按 `ceil(nof_tb_bits/8)` 切有效字节：每个文件把行补齐到本文件最宽的块，
> 按 bit 数切会把补零算进哈希，**误报成千上万个"标签不同"**（这个错真的发生过）。

---

## 6. 全库：100+ 条腿怎么跑

### 6.1 全库的边界

| 项 | 值 |
|---|---|
| 211 上的 s2_amc 归档 | **98 条腿**（原始 102 条去掉 4 条评估腿；2026-11-27 已从 211 删除 `1102a` 与 `1121a`／`1121b`／`1121c` 的 `tar.gz`，它们的采集在本机 `~/ai_depth3/full_leg_measurement/corpus/`，是完整全腿）|
| ★ **必须排除（4 条）** | **`s2_amc_ping_1102a`**（ruler 5 000／probe 500／full leg 的唯一来源）＋ **`1121a`／`1121b`／`1121c`**（评估腿，手册 §8.1b(e)：*评估腿绝不能被抽进训练集*）。它们的采集与 cap-6 dump 都在 `~/ai_depth3/full_leg_measurement/`，`dumps/` 里是**只有索引、没有 `tb/`** 的测量 dump，本来就建不出母集 |
| 可建库腿数 | **98**（与 211 上现存归档数一致）|
| 预计体积 | 98 × 2.3 GB ≈ **225 GB**（Eaget_HD 剩 953 GiB）|

### 6.2 顺序：**dump 完成 → 建库 → 回收**（raw 必须留到建库之后）

2026-11-27 12:45 起，dump 批处理**不再自动删**原始采集（`dump_workflow_memo.md` §15）：它在每条腿 dump 完成后保留
`<cap>`，并且在 T7 少于 **20 GiB** 时打印 `WAITING: N GiB free …` **等待**，而不是中止或删除。所以两条流水线可以并行：

```
[211 tar.gz] --解包--> <cap> --dump--> tb_<leg> --build--> 8 npz --回收--> 删 <cap>
```

| 规则 | 说明 |
|---|---|
| dump 一完成就能建库 | 建库只要 `<dump>` 与 `<cap>` 同时存在（§3.2）|
| `<cap>` 只能在**建库完成之后**删 | 它承载 `X`/`H`/`r`/`sigma2` 的原始网格与 `tb_live` 的 harq donor；删早了这条腿就得重新解包 |
| **"建完即删"不是优化，是必需** | 102 腿 × 9.6 GB ≈ 980 GB > T7 的 660 GiB ⇒ 不回收，dump 批处理会停在 `WAITING` |
| 删除命令 | `rm -rf /Volumes/T7_Corpus/corpus/<leg>`（只删采集，**dump 保留**）|

时间账：解包 2–4 分钟＋建库 38 分钟 ⇒ 单腿约 42 分钟（机器独占）。**与 dump 批处理并行时实测 78–103 分钟/腿**（见 §6.3），
所以全库的墙钟时间由两条流水线共享同一块盘这件事决定，不是由并行度决定。

### 6.3 并发与资源（**2026-12-01 重写，实测**）

建库慢的时候先查两件事，按这个顺序：**每进程开了几个线程** → **和 dump 抢没抢同一块盘**。核数几乎从来不是瓶颈。

#### 6.3.1 第一件事：每进程只准 1 个 BLAS 线程

numpy 的 OpenBLAS 按 `nproc` 开线程池。不设环境变量时，**每个建库进程开 nproc 个线程**：

| 机器 | 进程 | 线程 | CPU | load | 结果 |
|---|---|---|---|---|---|
| 126（8 核）修前 | 4 | **32** | 671% | **24.07** | 每进程只拿到约 1/4 核，单腿 73 分钟只出 2 个 npz |
| 126（8 核）修后 | 6 | **6** | 592% | **8.03** | 每进程 ~1 核，正常推进 |

建库里的数组运算都很小，多线程只买上下文切换。`build_mother_set.sh` 现在**默认**把
`OMP_NUM_THREADS` / `OPENBLAS_NUM_THREADS` / `MKL_NUM_THREADS` / `NUMEXPR_NUM_THREADS` 钉成 **1**
（只做默认值，调用方仍可覆盖）。判据：`ps -eo nlwp,pcpu,command | grep build_depth3`，**每个进程的线程数应为 1**。

#### 6.3.2 第二件事：并行单位是"进程"，不是"线程"

| 参数 | 含义 | 谁控制 |
|---|---|---|
| **N**（腿数并行）| 同时建几条腿 | `build_backlog_parallel.sh <N>`；watcher 固定 1（串行）|
| **`JOBS_PER_LEG`** | 一条腿内几个 (调制,群体) 或切片同时建 | `JOBS` 环境变量；`CHUNK=8000` 让大 pair 自动切片补足并行度 |

实测（Mac M4 Pro，14 核，T7 USB SSD，**生产方已停**）：

| 配置 | 样本/秒 | 备注 |
|---|---|---|
| 1 腿 × 6 chunk | **90–109** | `1101a` 49 892 样本 / 554 s；`1101b` 45 690 / 7 min |
| **2 腿 × 6 chunk** | **每条仍 ~109**（总吞吐翻倍）| 12 进程 / 14 核，磁盘仍不是瓶颈 |
| 3 腿 × 4 chunk | 73 | 反例：当时**线程还没钉**（每进程 8 线程 → 96 线程），不可比；钉住线程后未见此现象 |

**推荐值**（`进程数 = N × JOBS` 控制在"核数 − 1~2"以内）：

| 机器 | 核 | N | `JOBS_PER_LEG` | 进程数 | 实测 |
|---|---|---|---|---|---|
| Mac M4 Pro | 14 | **2** | **6** | 12 | 109 样本/秒/腿 |
| 126（NVMe）| 8 | **1** | **6** | 6 | 592% CPU、load 8 |
| 任何机器 | C | N | J | N×J ≤ C−2 | — |

★ `JOBS` 不必超过该腿的 pair 数（最多 8 = 4 调制 × 2 群体）；单 pair 的大腿靠 `CHUNK=8000` 切片获得并行。

**批量驱动 `build_backlog_parallel.sh`**（仓库内，`ai_train/` 下）就是按上表做的：

```bash
# macOS（T7 + Eaget，14 核）：2 腿 × 6，输入/输出按本线覆盖
CORPUS=/Volumes/T7_Corpus/tb_s2_mcs OUT=/Volumes/Eaget_HD/datasets_full_s2_mcs \
LOGD=$HOME/ai_depth3/logs_build_full_s2_mcs PREFIX=s2_mcs JOBS_PER_LEG=6 \
  nohup bash lib/phy/upper/ai_signal_processors/depth3/ai_train/build_backlog_parallel.sh 2 \
  >> $HOME/ai_depth3/logs_build_full_s2_mcs/backlog.out 2>&1 < /dev/null &

# 126（8 核）：1 腿 × 6
CORPUS=$HOME/w2/w2_tb_tarballs OUT=$HOME/w2/datasets_full_w2 LOGD=$HOME/w2/logs \
PREFIX=w2_ JOBS_PER_LEG=6 \
  setsid nohup bash ~/w2/lib/phy/upper/ai_signal_processors/depth3/ai_train/build_backlog_parallel.sh 1 \
  >> $HOME/w2/logs/backlog.out 2>&1 < /dev/null &

# 先看会建哪些腿（不建）
CORPUS=... OUT=... bash .../build_backlog_parallel.sh 2 --dry-run
```

它与 watcher 的关系：watcher 适合"dump 陆续到达、边到边建"（串行、带锁、自动回收）；驱动适合"**一批**已就绪的腿
集中建完退出"（N 腿并行、同样写进度表/删采集/清 trash）。两者都读同一个 `_progress.csv`，`ok` 的腿都跳过，
**不要同时跑**（驱动启动时会拒绝：检测到 `$OUT/_watcher.lock` 里有活着 pid 就退出）。
内存：每进程峰值 ~2.2 GiB ⇒ 12 进程 ≈ 26 GB（64 GB 机器无压力）；126 的 31 GB 机器保持 ≤ 8 进程。

#### 6.3.3 与解包/dump 的**分时段**运行（最重要的一条）

生产方（解包 `tar -xzf` ＋ dump 的 12 个 `ul_chain_replay`）与建库**共用同一块 T7 USB SSD**：

| 条件 | 建库吞吐 | 说明 |
|---|---|---|
| 生产方**停止** | **90–109 样本/秒** | 盘只服务建库与写 npz |
| 生产方**在解包/dump** | **66–73 样本/秒**（慢 1.5–2×）| 盘的随机小读被 replay 与解包分走；dump 本身也被建库拖慢 |

⇒ **策略：生产方在跑时不要建库；等它的批次完全停下再开始。** 判据：

```bash
ps -eo command | grep -E 'tar -xzf|dump_tb\.sh|ul_chain_replay|run_batch\.sh' | grep -v grep
# 输出为空 ⇒ 可以开建（此时建库能拿到 90–109 样本/秒）
```

必须"边 dump 边消费"时（例如盘快满、要靠建库回收采集），把并行压到 **1 腿 × 1–2 chunk**，接受 2× 慢；
不要在生产方跑着的时候开 12 个建库进程 —— 两边都慢，总墙钟反而更长。

#### 6.3.4 回填已经被 dump 做过：`reusing the dump's labels`

`dump_tb.sh` 在写 `finished=` 之前已经跑过 `harq_backfill.py`，所以 `index_self.csv` /
`index_harq_only.csv` / `index_ko.csv` 在 dump 完成时就存在。建库第 1 步现在**先查再跑**：

- 三个文件都在、非空、且都比 `index.csv` 新 ⇒ 跳过，日志写 `reusing the dump's labels (...)`；
- 否则（老 dump 没有这些文件、或文件缺失）⇒ 照旧运行 `harq_backfill.py`。

省下的是建库最慢的一步（要遍历该腿全部 PDU 侧车，几万个文件）。★ 判据不能用"行数对账"：三个分区之和**不等于**
`index.csv` 行数（没有 `.bin` 的单元会被丢掉，`1110a` 是 48 412/50 000）；完整性由 `finished=` 保证 —— dump 只在
自己的回填成功返回后才写它。

#### 6.3.5 磁盘：建库对 T7 的写入只有 ~5.6 MB/腿

| 写什么 | 去哪 | 量 |
|---|---|---|
| 四个索引（`index_self`/`index_harq`/`index_harq_only`/`index_ko`）| dump 目录（T7），**原地重写已有的文件** | ~5.6 MB/腿，净新增 ≈ 0 |
| npz ＋ manifest | `OUT`（母集盘）| 2–3 GB/腿 |
| 日志 | `LOGD`（家目录）| 几十 KB/腿 |

⇒ **T7 不需要为建库预留 GB 级空间**（只要几 MB 能重写那几个文件）；反过来，建库成功后会删掉该腿的采集
（`RECLAIM=1`，7–18 GB/腿），**T7 的占用随建库下降**。这也解释了为什么"盘快满时先建库"能腾空间。

#### 6.3.6 不要 `nice`

`nice -n` 是**叠加**而不是设置：watcher 以 `nice -n 10` 启动、调用建库时又写一次 `nice -n 10`，子进程就成了
**nice 20**（最低优先级）——有前台命令竞争时会被挤到能效核（2026-11-29 的截图：4 个 E 核打满、10 个 P 核闲着）。
现在 watcher 与驱动都以 **nice 0** 启动，调用里不再加 nice。也不要用 `taskpolicy -b`。

### 6.4 幂等与可恢复

| 判据 | 做法 |
|---|---|
| 一条腿"已完成" | 进度表里有 `leg,ok` **且** `ls <out>/<leg>_*.npz` 数量 ＝ 2 × 调制数 |
| 半成品 | 不覆盖、不原地续：把该腿的 npz 移到 `<out>/_trash_<leg>_<时间>/` 再重跑 |
| dump 未就绪 | 跳过并记 `dump-not-ready`，下一轮再跑（批处理会持续产出 dump）|
| 采集未解包 | 自动从 211 解包（`ssh cat | tar -xzf - --exclude '._*'`）|
| 解包不完整 | 若解出的单元数 ≠ dump 的 `units.txt` 行数，**换新目录重解**，不要在半个目录上续解 |

### 6.5 监控

```bash
tail -f ~/ai_depth3/logs_build_full_s2_amc/batch.out
ls /Volumes/Eaget_HD/datasets_full_s2_amc/*.npz | wc -l        # 每腿 8 个 ⇒ 8/16/24…
tail -3 ~/ai_depth3/logs_build_full_s2_amc/<leg>.log
uptime                                                          # load 长期 < 4 = 被压到能效核
grep -c WAITING ~/ai_depth3/logs_s2_amc_batch/batch.out         # dump 批处理在等空间 ⇒ 去删已建完的腿
```

### 6.6 全库收尾

1. `check_depth3_dataset.py --dir <out>` 跑**整库**一次（本腿 8 个文件/2.3 GB 约 **20 s**；101 腿约 235 GB ⇒ 约 **30 min**，可先 `--max-files` 抽查）；
2. `census_mother_set.py --dir <out>` 出全库分箱表，回答"哪些格子还是空的"；
3. 汇总 `_manifest_*.csv` → `_manifest_all.csv`；
4. 抽样复核：随机抽 20 个 npz，各抽 5 个样本，`iterations`/`unit` 与 dump 的 `index.csv` join 对得上；
5. 记录**代码版本**（`git log -1`）与每腿 dump 的 `ldpc_iterations`（要混用 cap 6/20 时尤其重要）。

### 6.7 自动监控：dump 一完成就建库（**串行**）

**判据**（`watch_dumps_build.sh` 实现的就是这四条）：

| # | 检查 | 为什么它能证明"完成" |
|---|---|---|
| 1 | `dump_meta.txt` 里有 `finished=` | 该文件在**开跑时被截断重写**，`finished=` 只在两段回放、`index.csv` 拼装、群体划分**全部做完之后**才追加（`dump_tb.sh:228-237`）|
| 2 | `index.csv` 行数 == `units.txt` 行数 | 每个单元都跑出了判决行 |
| 3 | `tb/` 文件数 == `dump_meta.txt` 的 **`tb_blocks=`** | 每个可训练样本恰好一个比特文件 |
| 4 | `index_ko.csv` 存在 | 它是打标签那一步的产物，只有 harq 段跑完才有 |

★ 第 3 条**不能**写成 `tb == self + harq`：`dump_meta` 的 `self=`/`harq=` 只数**首传**，而 `tb/` 里还有 harq 的
**中间成员**（1103i：42 749 − (37 599 + 4 436) = **714**）。按 `self+harq` 判会**永远判不完成**。

**用法**

```bash
# 常驻（串行；一条建完自动建下一条）
POLL=120 RECLAIM=1 nohup bash lib/phy/upper/ai_signal_processors/depth3/ai_train/watch_dumps_build.sh \
    >> ~/ai_depth3/logs_build_full_s2_amc/watch.out 2>&1 &

# 试跑：只列出"现在会建哪些腿"，不建
bash lib/phy/upper/ai_signal_processors/depth3/ai_train/watch_dumps_build.sh --dry-run

# 停止：按锁里的 pid 杀（不要用 pkill -f，见下）
kill "$(cat /Volumes/Eaget_HD/datasets_full_s2_amc/_watcher.lock/pid)"
```

★ **单实例锁**：启动时在 `<out>/_watcher.lock/` 写自己的 pid；已有活着的实例就拒绝启动，锁里的 pid 已死则接管。
原因是一次真实的操作失误：重启时用 `pgrep -f watch_dumps_build.sh` 取"第一个匹配"，命中的是
`bash -c … nohup bash watch_dumps_build.sh` 那个**包装 shell**，真正的 watcher 没被杀掉，结果**同时跑了两个**。
两个实例会挑同一条腿、写同一批文件名。⇒ 停止一律用锁里的 pid。

★ **循环里先做便宜检查**：`done_leg`／`failed_twice`（各一次 awk）先判，`dump_finished`（要 `ls tb | wc -l`，
42 000 个文件、约 6 秒/腿）最后判。反过来写的话，每个周期都会把**所有已建完的腿**重新验一遍，
两条腿之间的间隔会随库增长从几秒涨到几分钟（98 条腿时约 10 分钟/周期）。

| 行为 | 说明 |
|---|---|
| 扫描 | 每 `POLL`（默认 120 s）扫一次 `$CORPUS/tb_s2_amc_*`（前缀过滤，不会碰 mcs/w2 的 dump）|
| 跳过 | `EXCLUDE` 里的四条评估腿（`1102a`、`1121a/b/c`）、进度表里 `ok` 的腿、**失败两次**的腿 |
| 并发 | **一次只建一条**（§6.3 的结论）；建库期间不扫盘，建完立刻扫下一轮 |
| 回收 | 建库成功后删该腿的采集（`RECLAIM=1`）——dump 批处理在 20 GiB 守卫处等空间，这是唯一能放行它的动作 |
| 失败 | 半成品 npz 移到 `_trash_<leg>_<ts>/`，记 `failed`；连败两次停下等人 |
| 状态 | `<out>/_progress.csv`（`leg,status,seconds,files,samples,finished_at`）＋ `watch.log` |

★ **手工建过的腿要补一行 `ok`**：监控只认进度表，不认磁盘上的 npz。1103i 是手工建的，补一行
`s2_amc_iperf_1103i,ok,…,8,41987,…` 才不会重跑（重跑会覆盖 2.3 GB、白费 40 分钟）。

★ `EXCLUDE` 是**空格分隔的列表**，判据必须逐个比：`[ "$leg" = "$EXCLUDE" ]` 拿单条腿和整串比，**永远不会命中**
（这个 bug 真的写出来过，坑 #21）。

### 6.8a 换一组输入/输出路径跑 watcher

`watch_dumps_build.sh` 的每个路径都能用环境变量覆盖（默认值仍是 s2 那条线）：

| 变量 | 含义 | 默认 |
|---|---|---|
| `CORPUS` | 同时放 `<leg>/` 与 `tb_<leg>/` 的根（设了它 `DUMP_ROOT`/`CAPTURE_ROOT` 跟着它）| `/Volumes/T7_Corpus/corpus` |
| `DUMP_ROOT` / `CAPTURE_ROOT` | 两半不在一起时分别指定（例如 w2 那种布局也一样能用）| `$CORPUS` |
| `OUT` | 母集输出目录 | `/Volumes/Eaget_HD/datasets_full_s2_amc` |
| `LOGD` | 日志与 `watch.log` | `~/ai_depth3/logs_build_full_s2_amc` |
| `PY` | 带 numpy 的 python | `~/ai_ce_work/venv/bin/python` |
| `PREFIX` / `EXCLUDE` | 腿名前缀 / 不建的腿（空格分隔）| `s2_amc_` / 评估腿 |
| `REMOTE` / `TARDIR` | 采集缺失时从哪里 ssh 重取（`REMOTE=` 空＝不重取）| `jwang@192.168.31.211` / … |
| `JOBS` / `POLL` / `RECLAIM` | 并行 pair 数 / 轮询秒数 / 建完删采集 | 6 / 120 / 1 |

```bash
# 换一条线（输入、输出都不同）
CORPUS=/Volumes/X/corpus OUT=/Volumes/X/datasets_full_xxx LOGD=~/logs_xxx \
  nohup bash ~/ai_depth3/watch_dumps_build.sh >> ~/logs_xxx/watch.out 2>&1 < /dev/null &

# 先确认它会看到什么（不建库）
CORPUS=... OUT=... bash ~/ai_depth3/watch_dumps_build.sh --dry-run
```

★ **一个 `OUT` 只能有一个 watcher**（`$OUT/_watcher.lock` 是锁）。换线时记得用新的 `OUT`，否则会和旧的抢锁。

**当前各线的状态（2026-12-01 12:20）**

| 线 | 输入 | 输出 | 状态 |
|---|---|---|---|
| `s2_amc` | `/Volumes/T7_Corpus/tb_s2_amc`（原 `corpus/`）| `/Volumes/Eaget_HD/datasets_full_s2_amc` | **完成**：98/98 腿、712 npz / 179 GB |
| `s2_mcs` | `/Volumes/T7_Corpus/tb_s2_mcs` | `/Volumes/Eaget_HD/datasets_full_s2_mcs` | **已建 58 腿 / 2 342 098 样本 / 114 GB，0 待建**；生产方在解包 MCS08+MCS10（32 条）与校验 MCS06（15 条），**建库等它停止后再开** |
| `w2` | 126 的 `~/w2/w2_tb_tarballs` | 126 的 `~/w2/datasets_full_w2` | 33 腿 ok；126 盘曾满，已清理并续建（单线程 BLAS 修复后）|

★ **`s2_mcs` 的"等生产方停下"是策略不是意外**：两者共用 T7 这一块 USB SSD，实测同时跑建库只有 66–73 样本/秒
（独占时 90–109）。生产方这一轮是"逐条解包 32 条 + 12 worker 逐条 dump"，全部结束后再启动建库。

```bash
# 生产方是否已完全停下（输出为空＝可以开建）
ps -eo command | grep -E 'tar -xzf|dump_tb\.sh|ul_chain_replay|run_batch\.sh|unpack_then_dump' | grep -v grep

# s2_mcs 恢复建库（2 腿 × 6）
CORPUS=/Volumes/T7_Corpus/tb_s2_mcs OUT=/Volumes/Eaget_HD/datasets_full_s2_mcs \
LOGD=$HOME/ai_depth3/logs_build_full_s2_mcs PREFIX=s2_mcs JOBS_PER_LEG=6 \
  nohup bash ~/ai_depth3/build_backlog_parallel.sh 2 \
  >> $HOME/ai_depth3/logs_build_full_s2_mcs/backlog.out 2>&1 < /dev/null &
```

`_progress.csv` 里已 `ok` 的 58 条会被跳过；新腿按 dump 完成顺序建，建成即删该腿采集、保留 dump。

`s2_mcs` 的暂停/恢复（生产方 dump 与建库抢同一块 T7 USB SSD，实测建库被拖慢 2–7 倍）：

```bash
# 暂停（当前状态）
kill "$(cat /Volumes/Eaget_HD/datasets_full_s2_mcs/_watcher.lock/pid)" && rm -rf /Volumes/Eaget_HD/datasets_full_s2_mcs/_watcher.lock

# 恢复：dump 攒够之后
cd ~/ai_depth3 && CORPUS=/Volumes/T7_Corpus/tb_s2_mcs \
  OUT=/Volumes/Eaget_HD/datasets_full_s2_mcs \
  LOGD=/Users/jiachengwang/ai_depth3/logs_build_full_s2_mcs \
  PREFIX=s2_mcs EXCLUDE= TARDIR=/mnt/corpus/s2_mcs_corpus_tarballs \
  JOBS=6 RECLAIM=1 POLL=120 \
  nohup bash watch_dumps_build.sh >> /Users/jiachengwang/ai_depth3/logs_build_full_s2_mcs/watch.out 2>&1 < /dev/null &
```

暂停期间生产方会继续解包（~8 GB/腿，采集在建成前不回收）；T7 剩 630 GiB，够约 70 条腿。

### 6.8 w2 全库（**在 126 上跑**）

w2 的目录布局与 s2 不同：**一条腿的采集和 dump 在同一个父目录下**。2026-11-28 起这条线在 **126** 上跑
（211 的 USB 盘是 exFAT＋5400 转 SMR，见 memo §18，已不适合）。

| 角色 | 路径（126）|
|---|---|
| 采集 ＋ dump | `~/w2/w2_tb_tarballs/<leg>/`（采集）＋ `~/w2/w2_tb_tarballs/tb_<leg>/`（dump）|
| 母集输出 | `~/w2/datasets_full_w2/` |
| 日志 | `~/w2/logs/{watch.log, <leg>.log}`；进度表 `~/w2/datasets_full_w2/_progress.csv` |
| 生产方 | 另一个工作流负责把采集＋dump 放进 `~/w2/w2_tb_tarballs/` |
| 消费方 | `~/w2/watch_dumps_build.sh`（即 `ai_train/watch_dumps_build_w2.sh`，5 处路径覆盖）|

**126 的部署**（一次性）：Ubuntu 24.04、8 核／31 GB／NVMe；`~/w2/venv`（python3.12 ＋ numpy 2.5.5，
系统 python 没有 numpy）；工具两棵树都要在，缺一不可 ——
`~/w2/lib/phy/upper/ai_signal_processors/depth3/ai_train/` **和**
`~/w2/lib/phy/upper/signal_processors/channel_estimator/metal/ai_train/`（后者提供 `dmrs`／`synth`／
`dd_label`／`ldpc_decode`／`nr_ldpc`／`build_labels`／`pusch_uci`，`depth3_paths.add_ce_shared()` 会检查）；
另建空目录 `~/w2/build/`（`build_mother_set.sh` 的仓库根判据）。

```bash
# 启动（单实例锁、一次一条腿）
cd ~ && setsid nohup nice -n 10 bash ~/w2/watch_dumps_build.sh >> ~/w2/logs/watch.out 2>&1 < /dev/null &
kill "$(cat ~/w2/datasets_full_w2/_watcher.lock/pid)"     # 停
```

| 判据 | 说明 |
|---|---|
| **dump 完成** | `finished=` ＋ `index.csv` 行数 ＝ `units.txt` ＋ `tb/` **≥** `tb_blocks=` ＋ `index_ko.csv` 存在（§6.7 的四条，`tb ≥` 是 1029c 教的：重跑会在 `tb/` 里留下旧块）|
| **采集齐全** | `~/w2/w2_tb_tarballs/<leg>/` 里 `cap_*.txt`（去掉 `_ce.txt`）的数量 **≥** dump 的 `units.txt` 行数。★ 只看 dump 不看采集会让 watcher 在采集还没到时开建（真的发生过：0 样本 manifest ＋ 一批 `failed` 行）|
| 建完清理 | 成功后 `rm -rf <leg>/`（采集）；**dump 不删**（还没归档）。归档在 211 的 `w2_corpus_tarballs/`，要重建就再解包 |
| 解码强度 | w2 的 dump 是 **cap 20**（`ldpc_iterations=20`）⇒ 训练可用、不能拿去做与经典链可比的测量 |

★ **126 上的实测**：`w2_harq_16QAM_ping_1029c`（7 602 样本）**13 分钟**（≈4 单元/秒，吃满一个核），
对比 211 的 exFAT 盘是 0.5–2 秒/样本。

## 7. 收尾与交接

一条腿的目录里**只应有**：

| 产物 | 性质 |
|---|---|
| `<leg>_<MOD>_<self\|harq>.npz`（1–8 个）| 母集本体 |
| `_manifest_<leg>.csv` | 逐文件样本数／index 行数／被拒数 |
| `_LIBRARY.md`（库级，只写一次）| 语义、出处、重建命令、下游用法 |

**不该有**：`*_part*.npz`（合并后应删）、`stage/`、`rows/`、`.DS_Store`。
归档前：

```bash
find /Volumes/Eaget_HD/datasets_full_s2_amc -name '.DS_Store' -delete
find /Volumes/Eaget_HD/datasets_full_s2_amc -name '*_part*.npz' -print    # 应为空
```

---

## 8. 时间与容量总账（单腿，本机实测）

| 阶段 | 命令 | 耗时 | 增量占用 |
|---|---|---|---|
| 输入验收 ＋ 基线 md5 | 两条 python/md5 | 秒级 | — |
| 打标 ＋ 调制普查 | `build_mother_set.sh` 第 1–2 步 | ≈ 1 min | 索引 5.2 MiB |
| 建 8 个 npz | 第 3 步（`CHUNK=8000`）| **≈ 37 min** | 2.3 GB（＋临时 1.4 GB）|
| 审计 ＋ 合并 | 第 4 步 | < 1 min | — |
| **合计** | — | **38 min 12 s** | 峰值 ≈ 12.5 GB |
| 全库（101 腿，**串行**，与 dump 并行）| — | 每腿 78–103 min ⇒ **≈ 130–175 h**；dump 批处理结束后回落到 ≈ 38 min/腿 | ≈ 235 GB |

---

## 9. 坑与排查（全部真实发生过）

| # | 现象 | 原因 | 处置 |
|---|---|---|---|
| 1 | `SKIP: no index.csv` | `DUMP_ROOT` 给错，或该腿还没 dump | 确认 `<DUMP_ROOT>/tb_<leg>/index.csv`；没 dump 就先跑 dump runbook |
| 2 | `SKIP: no capture directory` | 采集已被删（建完某腿后清理过头 / 该腿从没解包）| 从 211 重解包（2–4 min）|
| 3 | harq 比预期少十几个 | 采集目录里**没有 `tb_live/`** | 本腿实测 4 436 → 4 425；重新解包带 `tb_live` 的那份 |
| 4 | 母集里 `iterations` 全是 −1 | 用了 2026-11-26 之前的旧 dump（7 列索引）| 用新 dump；`REQUIRE_ITERATIONS=1` 会当场失败提醒你 |
| 5 | 少数 harq 样本 `iterations = -1` | 标签来自 live、链回放没解出、采集早于 `dd_meta` 迭代列 | 本批政策：**丢弃**（`REQUIRE_ITERATIONS=1`）；不要填 6 冒充 |
| 6 | `no samples produced` 且 rc≠0 | 该 (调制, 群体) 真的没有候选 | harq 空是正常的（脚本容忍）；self 空要查 index/侧车 |
| 7 | 某腿少建了一个调制 | 腿名不决定调制，**侧车才决定** | 看日志 `modulations present:`，以它为准 |
| 8 | 一个进程 RSS 涨到 10 GB+ | `CHUNK=0`（不限）| 设 `CHUNK=8000`；多腿并行时**必须**设 |
| 9 | 两条腿同时写同一个 `OUT` 时串了 | 同名文件互相覆盖（同名才可能）| 每条腿的 npz 名字带腿名，正常不会撞；**不要**同一腿并行两次 |
| 10 | `findings` 不是 none | 形状/比特平衡/SNR 越界 | 先看二进制与 dump 版本；再看是否解包不全 |
| 11 | 建库后 `index_*.csv` 变了 | dump 目录缺 `chain_iters.csv`（合并迭代数被抹）| 从 dump 归档恢复 `chain_iters.csv`；或重跑 dump 第二段（≈40 s/腿）|
| 12 | T7 满、dump 批处理停在 `WAITING` | 采集 9.6 GB/腿 留太多（102 腿放不下），或 `_part` 没删 | `rm -rf /Volumes/T7_Corpus/corpus/<已建完的腿>`；确认没有残留 `*_part*.npz` |
| 13 | 负载 40、两边都慢 | 建库进程 + dump 的 12 个 replay 抢 14 核 | 建库并行降到 2；不要 `taskpolicy -b` |
| 14 | 1102a 混进母集 | 图省事 `for leg in $(ls 211)` | 驱动脚本里**显式排除**（附录 C 的 `EXCLUDE`），使它连 npz 都不存在 |
| 15 | 抽取时 `glob` 到评估腿 | 1102a 曾建在同一目录 | 目录层面就排除（本批根本不建它）|
| 16 | `_part0.npz` 留在目录里 | 合并失败（某片 rc≠0）| 看日志 `FAILED: … has a failed chunk; not merging`，重跑该腿 |
| 17 | 用了 cap 20 的母集做尺子对比 | **852** 个样本空中链（cap 6）解不出 | 测量另建 cap 6 的母集；`dump_meta.txt` 的 `ldpc_iterations` 是标记 |
| 18 | 旧 7 列 dump 建出来的 `iterations_max` 等于 slot | 以前按**列位置**读第 5 列，而旧索引的第 5 列是 `slot`（`REQUIRE_ITERATIONS` 也拦不住：slot 是正数）| **已改为按列名解析**；旧 dump 现在得到 `-1` 并被拒绝。遇到 7 列索引就换 dump，不要绕过 |
| 19 | 监控**永远不启动**建库 | 完成判据写成 `tb == self + harq`，漏了 harq 中间成员（1103i 差 714 个）| 用 `tb_blocks=`；四条判据见 §6.7 |
| 20 | 手工建过的腿被监控重跑 | 进度表里没有它（监控只认进度表）| 补一行 `ok`（§6.7 末）|
| 21 | 监控把评估腿也建了 | `EXCLUDE` 是列表，却用 `[ "$leg" = "$EXCLUDE" ]` 整串比较 | 逐个比较（`is_excluded`）；评估腿清单见 §6.1 |
| 23 | 按 `snr_nominal` 分箱时趋势是反的 | 该字段原取自采集的 `_ce.txt snr=`（**另一个估计器**）：与 dump 的 `sinr_db` 在 92% 样本上差 ≤3 dB，但 p5 差 −9.4 dB，且 **0.01–2.4%** 的样本算出**负 dB**（CRC-OK 块不可能） | 2026-11-28 起 `snr_nominal` 改取 dump 的 **`sinr_db`**；旧 npz 用 `refill_snr.py` 就地替换该成员（zip 改写，秒级、不动 X/H）。★ 分箱/分析一律以 dump 的 `sinr_db` 为准 |
| 25 | 腿的 dump 早就完成了，却迟迟不建；采集一直留着 | watcher 的 `for d in "$CORPUS"/tb_*` **每轮只展开一次**：轮次开始时还没完成的腿，等它后来完成了，本轮也已经走过它的位置，只能等下一轮；而如果后面的腿不断完成，这一轮能连续跑几小时。`1103b` 就这样等了 3 小时（19:19 完成 dump，18:53 开始的那一轮早已走过它，之后 1121j/1121k/1121l 一直有活，轮次结束不了）| 每建完一条腿就 `break` 出内层循环，强制下一轮**从列表头部重新展开**（`watch_dumps_build.sh` 已改）。★ 重启 watcher 才会生效 —— 运行中的 bash 不会重载脚本 |
| 26 | 某条腿的 dump 明明在那，watcher 却当它不存在（心跳数字看起来还正常）| 判据 `index.csv 行数 == units.txt 行数` 不成立：解包残片让采集里出现**只有 0 字节 `.txt`、没有 `.bin`** 的单元，replay 跳过它们不写索引，而 `dump_tb.sh` 结束时按目录列 `units.txt`，于是多出几行（`1124o` 多了 9 行）| 先 `wc -l units.txt` 与 `index.csv` 行数比；不等就找"只有 `.txt` 没有 `.bin`"的单元，确认是 0 字节后删掉、并从 `units.txt` 去掉对应行（留 `.bak`）；判据恢复相等后 watcher 下一轮就会建 |
| 24 | dump 跑到一半报 `syntax error near unexpected token 'done'` | **改脚本改到了正在跑的 bash**：bash 边读边执行，文件被改写后按旧偏移读到新内容。2026-11-27 22:49 就因此毁了 `s2_amc_ping_1103b` 的 dump（`rc=2`、`index.csv` 只剩表头、采集白留 9.2 GB）| 改 `dump_tb.sh`／`build_mother_set.sh` 这类长脚本前，**在所有可能跑它的机器上** `pgrep -fa` 确认无实例（当时只查了 211，漏了 Mac 的 s2 批处理）；补救＝挪开残留 dump、用原参数重跑（本案 24 分钟出 `finished=`）|
| 22 | 少量样本 `iterations=0` 却 `iterations_max≥1` | replay 把 float 均值**截断**成整数：真实均值落在 [0,1) 就记成 0，而 0 在 dump 里表示"没解出来" | **三层**：① replay 改为四舍五入且 CRC-OK 时 ≥1（2026-11-27 20:57:54 重链接，影响之后的 dump）；② 建库把 OK 行的 0 夹到 1（覆盖修源码之前已 dump 的腿 1102b–r、1103i–o）；③ `clamp_iterations.py` 修已建成的 npz（32 个文件 / 3 481 个值，`X` 不变）。★ 受影响 dump 的判据：`dump_meta.txt` 的 `binary_mtime` 早于 2026-11-27 20:57:54；那些 dump **不重跑**，口径记在 §3.1 |

---

## 10. 本次实测指纹（2026-11-27，腿 `s2_amc_iperf_1103i`）

| 项 | 值 |
|---|---|
| 输入采集 | 293 510 文件 / 9 576 543 376 B / 50 000 单元 / `tb_live` 93 507 |
| 输入 dump | `units=50000 with_bin=50000 index_rows=50000 crc_ok=37599`；`self=37599 harq=4436 ko=7251 tb=42749`；`ldpc_iterations=20` |
| 代码 | `7e810b23db` ＋ 工作区两处未提交改动：`--require-iterations`、难度两列**按列名**解析 |
| 命令 | `JOBS=1 CHUNK=8000 REQUIRE_ITERATIONS=1 build_mother_set.sh s2_amc_iperf_1103i` |
| 耗时 | **38 min 12 s**（11:40:55 → 12:19:07）|
| 产物 | 8 个 npz、**41 987** 样本（self 37 587／harq 4 400）、**2.3 GB**、每个 **25 成员** |
| 被拒 | 候选 42 035 → DM-RS 40 ＋ 无迭代数 8 ⇒ 41 987 |
| 字段 | `iterations`/`iterations_max`/`unit` 缺失 **0**；直方到 20 |
| 审计 | `findings: none` |
| dump 完整性 | 建库前后 7 个索引 md5 **逐字节相同** |
| 分箱 | 113/224 非空；投影 28 469（2 500/250）、39 834（8 000/800）|
| 单片基准 | 8 000 样本：**229.6 s**、**2.17 GiB**、产物 498.4 MB |
| 并发基准 | 3 路并行实测 **78–103 min/腿**（单腿独占 38 min）⇒ 定为**串行**；内存 2.17 GiB/腿不是约束 |

---

## 附录 A — npz 字段字典（25 个成员）

| 成员 | dtype / 形状 | 含义 |
|---|---|---|
| `X` | f16 `(N,612,64)` | 契约输入平面（绝对窗口，含保留信道）|
| `H` | f16 `(N,612,14,2)` | 估计信道（复数按实部/虚部）|
| `bits` | u8 `(N,max_bytes)` | 打孔后的码字比特（按 `nof_bits` 截断，其余补零）|
| `tb_bits` | u8 `(N,max_tb)` | TB 比特（按 `nof_tb_bits`）|
| `r` `sigma2_over_r2` `pilot_ls_ratio` | f32 | 噪声与信道拟合量 |
| `nof_bits` `nof_tb_bits` | i32 | 有效比特数 |
| `alloc_first_prb` `alloc_nof_prb` `qm` `rv` `dmrs_bitmap` | u8/u16 | 分配与调制信息 |
| `snr_nominal` | f32 | dump 侧的 SNR 观测（dB；real 样本不另外注入噪声）|
| `rnti` `n_id` | u16 | 标识 |
| `uci_nof_harq_ack` `uci_ack_re` `uci_ack_rvd_re` `uci_csi1_re` | i32 | UCI 位置 |
| `source` | u8 | 0 = real（本库全部为 0）|
| **`iterations`** | i64 | 解出该 TB 的 LDPC 迭代数（码块均值）|
| **`iterations_max`** | i64 | 最差码块的迭代数 |
| **`unit`** | object | `cap_…@natural`；去掉 `@…` 即 dump 单元名 |

## 附录 B — 下游接口（本库就是为它们服务的）

```bash
LIB=lib/phy/upper/ai_signal_processors/depth3/ai_train
OUT=/Volumes/Eaget_HD/datasets_full_s2_amc

# ① 分箱盘点
$PY $LIB/census_mother_set.py --dir $OUT --csv /tmp/census.csv --caps 2500:250,8000:800

# ② 抽训练集（难度加权；保持每箱 cap 不变）
$PY $LIB/draw_train_set_w2.py --in $OUT --out <目标>/datasets_train \
    --self-cap 2500 --harq-cap 250 --seed 20261103 --w-critical 4 --w-critical5 8 --keep-unit

# ③ 抽 monitor（同源、不同种子、小 cap）
$PY $LIB/draw_train_set_w2.py --in $OUT --out <目标>/datasets_monitor \
    --self-cap 15 --harq-cap 3 --seed 20261104 --keep-unit

# ④ 六项验收（抽取侧）
$PY $LIB/verify_train_set_w2.py --draw <目标>/datasets_train --mother $OUT
```

★ 抽取纪律（手册 §8.1b(e)）：评估腿不得进训练集；按箱均匀、不按尺子加权；临界加权只在**箱内**做、cap 不变。

## 附录 C — 批量驱动（可直接存成 `~/ai_depth3/run_mother_set_batch.sh`）

```bash
#!/usr/bin/env bash
# 101 条 amc 腿：解包（缺则从 211 取）→ 建库 → 回收采集，每 CONC 条一组、组间 wait 作屏障。
# 幂等：进度表里 ok 的腿跳过；dump 未就绪的腿记一笔、下轮再跑。
# 采集在该腿建库成功后才删（T7 放不下 102 条腿的 raw；dump 批处理的 20 GiB 守卫会等这个空间）。
# 本驱动在 T7 少于 MIN_FREE_GIB(60 GiB) 时中止（不是等待）：删掉已建完的腿再重跑，进度表可续。
set -uo pipefail

REPO=/Users/jiachengwang/dev/ocudu
CORPUS=/Volumes/T7_Corpus/corpus
OUT=/Volumes/Eaget_HD/datasets_full_s2_amc
PY=$HOME/ai_ce_work/venv/bin/python
TOOL=$REPO/lib/phy/upper/ai_signal_processors/depth3/ai_train/build_mother_set.sh
REMOTE=jwang@192.168.31.211
TARDIR=/mnt/corpus/s2_amc_corpus_tarballs
LOGD=$HOME/ai_depth3/logs_build_full_s2_amc
PROGRESS=$OUT/_progress.csv
CONC=${CONC:-3}
MIN_FREE_GIB=${MIN_FREE_GIB:-60}
RECLAIM=${RECLAIM:-1}      # 建库成功后删掉该腿的 raw（重建时从 211 再解包即可）
# 评估腿：永不入库（手册 §17 / §8.1b(e)）
EXCLUDE="s2_amc_ping_1102a s2_amc_ping_1121a s2_amc_ping_1121b s2_amc_ping_1121c"

mkdir -p "$LOGD" "$OUT"
[ -f "$PROGRESS" ] || echo "leg,status,seconds,files,samples,finished_at" > "$PROGRESS"
done_leg() { awk -F, -v l="$1" '$1==l && $2=="ok"{f=1} END{exit !f}' "$PROGRESS"; }
mark()     { echo "$1,$2,$3,$4,$5,$(date '+%Y-%m-%dT%H:%M:%S')" >> "$PROGRESS"; }
# "findings: none" 是这一行（5 个空格 + none），紧跟在 "--- findings ---" 之后
findings_ok() { awk '/--- findings ---/{getline; if ($0 ~ /none/) ok=1} END{exit !ok}' "$1"; }
is_excluded() { local x; for x in $EXCLUDE; do [ "$1" = "$x" ] && return 0; done; return 1; }

one_leg() {
  local leg=$1 start=$SECONDS rc n
  local cap="$CORPUS/$leg" dump="$CORPUS/tb_$leg" log="$LOGD/$leg.log"

  if [ ! -f "$dump/index.csv" ]; then mark "$leg" dump-not-ready 0 0 0; return 0; fi
  if [ ! -d "$cap" ]; then
    echo "[$(date +%H:%M:%S)] $leg: extracting"
    ssh "$REMOTE" "cat $TARDIR/$leg.tar.gz" | tar -xzf - -C "$CORPUS" --exclude '._*' || {
      mark "$leg" extract-failed 0 0 0; return 1; }
    # 解包完整性：单元数必须与 dump 的 units.txt 一致
    local got want
    got=$(find "$cap" -maxdepth 1 -name '*.txt' ! -name '*_ce.txt' ! -name '._*' | wc -l | tr -d ' ')
    want=$(wc -l < "$dump/units.txt" | tr -d ' ')
    [ "$got" = "$want" ] || { echo "$leg: extracted $got units, dump has $want"; mark "$leg" extract-short 0 0 0; return 1; }
  fi

  nice -n 10 env TRAIN="$REPO" DUMP_ROOT="$CORPUS" CORPUS_ROOT="$CORPUS" OUT="$OUT" PY="$PY" \
      JOBS=1 CHUNK=8000 REQUIRE_ITERATIONS=1 bash "$TOOL" "$leg" > "$log" 2>&1
  rc=$?
  n=$(ls "$OUT/${leg}"_*.npz 2>/dev/null | wc -l | tr -d ' ')
  local samples
  samples=$("$PY" - "$OUT" "$leg" <<'PY'
import sys, glob, os, numpy as np
print(sum(len(np.load(p, allow_pickle=True)["X"]) for p in glob.glob(os.path.join(sys.argv[1], sys.argv[2] + "_*.npz"))))
PY
)
  if [ "$rc" -eq 0 ] && findings_ok "$log"; then
    mark "$leg" ok $((SECONDS - start)) "$n" "$samples"
    # 建库成功 = 该腿的 raw 不再被需要；删掉它，dump 批处理才会被放行
    [ "$RECLAIM" = "1" ] && rm -rf "$cap"
  else
    mark "$leg" failed $((SECONDS - start)) "$n" "$samples"
  fi
}

legs=$(ssh "$REMOTE" "ls $TARDIR" | sed 's/\.tar\.gz$//' | sort)
[ -n "$legs" ] || { echo "no legs from $REMOTE"; exit 2; }

group=()
for leg in $legs; do
  is_excluded "$leg" && { echo "[skip] $leg (eval-reserved)"; continue; }
  done_leg "$leg" && { echo "[skip] $leg (done)"; continue; }
  free=$(df -g "$CORPUS" | awk 'NR==2{print $4}')
  [ "${free:-0}" -lt "$MIN_FREE_GIB" ] && { echo "ABORT: ${free} GiB free on $CORPUS"; exit 3; }
  group+=("$leg")
  if [ "${#group[@]}" -ge "$CONC" ]; then
    for l in "${group[@]}"; do one_leg "$l" & done
    wait
    group=()
  fi
done
for l in "${group[@]:-}"; do [ -n "$l" ] && one_leg "$l" & done
wait
echo "batch done $(date '+%Y-%m-%d %H:%M:%S')"
```

用法：

```bash
nohup nice -n 10 bash ~/ai_depth3/run_mother_set_batch.sh >> ~/ai_depth3/logs_build_full_s2_amc/batch.out 2>&1 &
```
