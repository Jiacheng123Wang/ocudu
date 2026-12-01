# 从训练产物到**部署用分桶模型**：导出 runbook（2026-12-01）

> **一句话**：这篇文档只讲一件事 —— **拿到一个已训练好的 `.keras`（或其 SWA），怎么产出一份可以进仓库、可以上实链的 bundle**：
> 612 主图 ＋ 7 个窄带桶 ＋ sidecar，并且**每一步都有可执行的判据**。
>
> **适用对象**：要把某个 checkpoint 变成 `ai_assets/` 里的部署产物的人。**不适用**于改训练、改网络、跑尺子
> （尺子见 `gate_measurement_runbook.md`；模型登记见 `../llr_ai_detection/model_register.md`）。
>
> **为什么单独成文**：这套流程在 2026-11-28 之前**没有文档**，工具本身还带着两个**静默错误**（§6 坑 1、坑 2），
> 结果是"桶能跑、数字好看、但它不是你的模型"。现在工具已修，**流程必须写成可照着做的步骤**，而不是靠记忆。

---

## 0. 产物全景（先认清 8 张图）

一个部署 bundle 目录长这样（以 `depth3_ceb36_e120d_1128/` 为例）：

```
<dir>/
├── <Name>.mlmodelc                        ← ★ 612 全带，是【主产物】，不是桶
├── buckets/
│   ├── base_w108.mlmodelc … base_w540.mlmodelc   ← 7 个窄带图（同一组权重）
│   └── depth3_scales.txt                  ← ★ 侧车副本（read_scales() 读"模型所在目录"）
├── depth3_scales.txt                      ← 侧车（主图用）
├── provenance.txt                         ← run / 快照 sha / SWA sha / 导出命令 / 校验记录
├── export.log                             ← 这次出桶的日志（`bucket arch from source` 必须在内）
└── README.md                              ← 模型卡（声明、证据、时延、限制）
```

| 要点 | 说明 |
|---|---|
| ★ **8 个宽度、8 张图** | 612 ＋ {108,180,252,324,396,468,540}。**612 就是主产物本身**，`buckets/` 里**不放** `base_w612`（放一份只会多 1.4 MB、启动多载一个引擎，功能完全等价） |
| ★ 运行时怎么选 | 取"覆盖 `12×PRB + 96` 的最窄桶"；都不覆盖时**回落到主图**（`bucket_nsc = bound_nsc_`，`pusch_depth3_receiver_impl.cpp:1088-1121`），`[depth3-timing]` 仍记为 `612xN` |
| ★ 启动日志里的 `(1 path(s) did not load)` | 探测 `base_w612` 失败 —— **正常** |
| 权重与宽度无关 | 1×1 / depthwise 的核形状不随宽度变 ⇒ 每个桶的 `weights/weight.bin` 与主图**逐字节相同**（这本身就是 §5 的判据之一） |

---

## 1. 前置条件（一次性）

| 项 | 要求 | 怎么确认 |
|---|---|---|
| 机器 | macOS（Apple Silicon）+ Core ML | —— |
| Python | 带 **TensorFlow ＋ coremltools** 的 venv | `~/ai_ce_work/venv/bin/python -c 'import tensorflow, coremltools; print(tensorflow.__version__, coremltools.__version__)'`（本机：2.21.0 / 9.0） |
| 编译器 | `xcrun coremlcompiler` | `xcrun --find coremlcompiler` |
| 工具 | `coreml_latency_probe`、`depth3_engine_check` 已构建 | `ls build/lib/phy/upper/signal_processors/channel_estimator/metal/{coreml_latency_probe,depth3_engine_check}`（缺则 `cmake --build build --target coreml_latency_probe depth3_engine_check`） |
| 磁盘/时间 | 每个模型 **5–11 MB**（仓库内）；出桶 **2–5 min**（8 次转换） | —— |

---

## 2. 输入：三选一（**别跳过这一步**）

| 来源 | 什么时候用 | 注意 |
|---|---|---|
| ★ **A. SWA `.keras`**（首选） | 有 `e120swa.keras` / `depth3_best.keras` 这类文件 | 先比对 `provenance.txt` 里的 `swa_keras_sha256` |
| **B. 四个尾快照 ＋ `avg_weights.py`** | 只有 `epoch_0117..0120_periodic.keras` | 见 §3.B；本机 TF 可重建 |
| **C. 已有 `.mlmodelc`** | 只作为**参照产物**（"测过的那一份"） | ★ **不能**用来出桶：出桶需要**重建图**，`.mlmodelc` 里没有可重建的 Keras 图 |

**绝对前提**：你出桶用的权重，必须就是**测过尺子/上过实链**的那一份。判据不是 `.keras` 的 sha，而是
**导出后的 `weight.bin` 是否与参照产物逐字节相同**（§5 S3）——因为 Keras 保存会重新序列化归档元数据，
同一个模型两次保存的 `.keras` 文件 sha 可以不同，而权重相同（本机 2026-11-29 实测过）。

---

## 3. 步骤

### S0 —— 选名字与目录

| 项 | 规则 | 例 |
|---|---|---|
| 目录 | `lib/phy/upper/ai_signal_processors/depth3/ai_assets/depth3_<短名>_<MMDD>/` | `depth3_ceb36_e120d_1128`、`depth3_ce120d_1128` |
| 主产物 | `<短名>.mlmodelc` | `CeB36_e120d.mlmodelc`、`Ce120d.mlmodelc` |
| 短名 | 用测量记录里已经在用的短名（`CeB36_e120d` / `Ce120d` / `CeBd120swa` …），并在 README 里写出**规范 run 名** | 命名约定见 `model_naming_convention.md` |

### S1 —— 冻结输入

```bash
shasum -a 256 <e120swa.keras>          # 与 provenance.txt 的 swa_keras_sha256 比对
```

**判据**：sha 一致 ⇒ 继续；不一致 ⇒ 先弄清是哪一份权重，**不要**靠"看起来一样"继续。

### S2 —— 出桶（一条命令）

```bash
cd ~/dev/ocudu
PY=~/ai_ce_work/venv/bin/python bash \
  lib/phy/upper/ai_signal_processors/depth3/ai_train/make_bucket_bundle.sh \
  <e120swa.keras> --name <短名> --out /tmp/export_<短名> \
  --widths 108,180,252,324,396,468,540,612 --snr-range 1.28,34.77 \
  --measure
```

**这条命令内部做的事**（`make_bucket_bundle.sh` → `train_depth3.py --export-only … --export-buckets …`）：

1. `trunk_flags_from_source()` **从源模型自身**反推结构：块数、cv/dw、核、dilations、groups、宽度、输入通道、
   cond、头 stride、SE 及其 ratio、mlp 倍率、**入口直连与可见深度**、fuse_relu、aux/reporting、noise_to_llr、llr_post、cst；
2. 在每个宽度上 `build()` 重建同一张图，**按名字**把权重拷进去（只允许丢"训练专用头"白名单，其余缺失**抛错**）；
3. 每个宽度导出一个 `.mlpackage`；`export_deployment()` 写入声明（`depth3_nsc` / `layout` / `qm_set` / `snr_range`）；
4. `xcrun coremlcompiler compile` 逐个编译；★ **最宽（612）改名为主产物**，其余进 `buckets/base_w<W>.mlmodelc`；
5. sidecar `depth3_scales.txt` 复制进 `buckets/`；★ `--measure` 是**可选开关**（默认关），打开后用
   `coreml_latency_probe` 打印**每个宽度**的 `p50=… us`——★ 若探针路径不可执行它会**静默跳过**（§5 坑 3），
   所以看到没有任何 `p50=` 行时不要以为"时延很好"，去 S7 手动跑。

**判据（三条，缺一不可）**：

| 看什么 | 期望 |
|---|---|
| 日志首行 | ★ 出现 `bucket arch from source: …`（例：`36 blocks, cv k=3, c_hid 32, dilations (1,2,4,8), groups 1, mlp x1, se x8, dense-skip entry/1, cond True, in 16, qm 8`） |
| 丢层 | ★ **不能**出现 `export drops … dproj*` / `se*`；只允许训练专用头 |
| 目录 | 主产物 1 个 ＋ `buckets/base_w{108,180,252,324,396,468,540}.mlmodelc` 7 个 ＋ `buckets/depth3_scales.txt` |

**失败处置**：出现 `the bucket graph is missing N layer(s)` ⇒ 说明导出器重建的图与源不同构（通常是刚加了新杠杆）——
**不要**绕过，去 `train_depth3.py::trunk_flags_from_source()` 把那个杠杆读出来（这一步就是"防止桶是另一个网络"的闸）。

### S3 —— ★ 权重同一性（最关键的一步）

```bash
shasum -a 256 /tmp/export_<短名>/<短名>.mlmodelc/weights/weight.bin
shasum -a 256 <参照.mlmodelc>/weights/weight.bin        # 测过尺子/上过实链的那份
```

**判据**：两行**完全相同**。不同 ⇒ **停**（你导出的不是测过的模型，后面所有数字都无效）。

### S4 —— 检查 8 张图的声明

```bash
python3 - <<'PY'
import json, glob
d = '/tmp/export_<短名>'
for p in [f'{d}/<短名>.mlmodelc'] + sorted(glob.glob(f'{d}/buckets/base_w*.mlmodelc')):
    u = json.load(open(p + '/metadata.json'))[0]['userDefinedMetadata']
    print(f"{p.split('/')[-1]:24s} nsc={u['depth3_nsc']:>4s} snr={u['depth3_snr_range']:>12s} qm={u['depth3_qm_set']}")
PY
```

**判据**：`nsc` 与各自宽度一致；`snr` **8 张全同**（＝训练数据范围，通常 `1.28,34.77`）；`qm=2,4,6,8`；
`layout=modcond`。★ 若出现 11-25 那种"主图 0.00,48.00、兄弟 bundle 1.28,34.77"的不一致，说明 `--snr-range` 没传。

### S5 —— 契约检查（每个宽度都要过）

```bash
for w in 612 108 540; do
  OCUDU_DEPTH3_COMPUTE_UNITS=cpu_ne \
    build/lib/phy/upper/signal_processors/channel_estimator/metal/depth3_engine_check \
    /tmp/export_<短名>/<对应.mlmodelc> 3 $w       # ★ 第 3 个参数是【宽度】，不是 repeats
done
```

**判据**：输出 `PASS`（`llr` 全部写入、非恒定；两头 bundle 会显示 `ch_est/dmrs_noise absent`，这是合法的子集）。

### S6 —— 桶 ↔ 全带的等价性（决定"桶能不能用"）

```bash
python3 doc_chinese/depth3_llr_ai/work_tmp/analysis/bucket_equiv.py \
  /tmp/export_<短名>/<短名>.mlmodelc /tmp/export_<短名>/buckets/base_w108.mlmodelc \
  --dataset ~/ai_depth3/datasets_monitor_1102a --count 3
```

**判据要按臂的类型定预期**（这条最容易误判）：

| 架构 | w108 的 LLR 差（RMS） | 结论 |
|---|---|---|
| ★ **无 SE**（全卷积局部算子） | **≈0.004 LSB** | 桶**精确**（差异只是 fp16 累加顺序） |
| 带 SE（全局池化） | **0.2–0.5 LSB** | 桶是**近似**（SE 对整窗求平均，裁剪改变门控） |

阈值：`rms*20 < 1 LSB`。带 SE 的臂若超过 1 LSB，**不要**入库。

### S7 —— 时延（把"能不能上实链"量出来）

```bash
P=build/lib/phy/upper/signal_processors/channel_estimator/metal/coreml_latency_probe
for w in 108 180 252 324 396 468 540 612; do
  m=/tmp/export_<短名>/buckets/base_w$w.mlmodelc; [ -d "$m" ] || m=/tmp/export_<短名>/<短名>.mlmodelc
  printf 'w%-4s ' $w
  OCUDU_DEPTH3_COMPUTE_UNITS=cpu_ne $P --model "$m" --iterations 40 --warmup 15 2>&1 | grep '^predict'
done
```

**怎么读**：只看 **p50**，且必须 **`warmup` 够**（冷启动会高一倍以上）；同一宽度重复 2–3 次取**最好值**
（本机在负载下 ±20%）。★ **没有一条通用的微秒阈值**——判据是"和已经飞过的臂比"：

| 已飞过的臂 | 108 / 180 / 612（µs） | 空中结果 |
|---|---|---|
| b36（默认，36 块＋SE） | 393 / 519 / 2 974 | ★ 5 分钟腿 32 874 TB、0 RLF、94% 落 108/180 |
| b18（18 块，无 SE） | 195 / 240 / 1 164 | 待飞 |

⇒ **窄带落在 200–550 µs 是已验证舒适的区间**；全带 >2.5 ms 时宽分配（>34 PRB）会成为主要风险（一条腿里 0.5% 的接收）；
★ 真正的瓶颈常常是 **host 负载**（同一条腿 INFO 日志下 84% PUSCH KO），不是单次前向——见 §7 的部署记录。

### S8 —— （可选）桶质量 A/B

拿尺子前 200–500 个单元，跑"带桶 vs 只全带"两臂：

```bash
python3 doc_chinese/depth3_llr_ai/work_tmp/measurement/measure_arm.py <units> <bundle_rel>/<短名>.mlmodelc /tmp/bb.csv
python3 doc_chinese/depth3_llr_ai/work_tmp/measurement/measure_arm.py <units> <bundle_rel>_full/<短名>.mlmodelc /tmp/full.csv
```

`measure_arm.py` 的模型参数是**相对 `~/ai_depth3/gate_ai_models/bundles/` 的路径**，所以先建两个变体目录（带桶 / 只主图）。
**已实测的参考**：b36（SE）500 单元 **−2 单元 / −0.37%**；18 块无 SE 200 单元 **−2 单元 / −0.59%**（≈fp16 噪声级）。

### S9 —— 入库

```bash
A=lib/phy/upper/ai_signal_processors/depth3/ai_assets/depth3_<短名>_<MMDD>
mkdir -p "$A"
cp -R /tmp/export_<短名>/<短名>.mlmodelc /tmp/export_<短名>/buckets "$A/"
cp    /tmp/export_<短名>/depth3_scales.txt "$A/"
cp    /tmp/make_bucket_export.log "$A/export.log"
cp    <来源的 provenance.txt> "$A/provenance.txt"     # 然后【追加】一段本次出桶的记录
```

**`provenance.txt` 必须追加的三件事**（照抄已入库两份的写法）：

1. 输入是谁：`e120dswa.keras` 的 sha（以及它与记录里 `swa_keras_sha256` 的关系）；
2. 怎么出的桶：命令、`--snr-range`、宽度列表；
3. ★ **权重同一性**：`weight.bin` 的 sha 与参照产物**相同**（这一行是"桶属于测过的臂"的唯一凭据）。

**`README.md`（模型卡）至少写**：规范 run 名、参数/结构、声明表、尺子与全腿数字、时延表、
★ **桶的近似程度（按 §S6 的结论）**、如何用参数选它、以及本目录的历史。

### S10 —— 仓库侧验证

```bash
# 契约测试（默认 / 第二模型 / 回滚三条臂都在里面）
cd build && ctest -R ai_signal_processors_depth3

# 绑定冒烟（不起射频也能验路径与桶）
./build/apps/gnb/gnb -c configs/gnb_rf_b200_tdd_n78_20mhz.yml --expert_phy.phy_pipeline npu \
  --expert_phy.pusch_receiver_model <A>/<短名>.mlmodelc --log.all_level warning 2>&1 |
  grep -E "modcond model|buckets bound"
```

**判据**：`5/5 tests passed`；日志出现 `AI depth-3: modcond model '<A>/<短名>.mlmodelc' bound` ＋
`narrow-band buckets bound: 108 … 540`。

> 若这次还要**改默认模型**：`apps/units/flexible_o_du/o_du_low/CMakeLists.txt` 里的
> `OCUDU_DEPTH3_DEFAULT_MODEL` 是 **cache 变量** ⇒ 老 build 目录必须 `cmake -U OCUDU_DEPTH3_DEFAULT_MODEL -S . -B build`
> 才会生效；改完用 `strings build/apps/gnb/gnb | grep <短名>` 确认编进去了。

---

## 4. 判据总表

| 门 | 命令 | 通过标准 |
|---|---|---|
| G1 输入冻结 | `shasum -a 256 <keras>` | ＝ provenance 记录的 sha |
| G2 结构同构 | 导出日志 | 有 `bucket arch from source`；丢层仅白名单 |
| G3 权重同一 | `weight.bin` sha ×2 | **逐字节相同** |
| G4 声明齐全 | `metadata.json` ×8 | `nsc` 各自正确、`snr/qm/layout` 8 张一致 |
| G5 契约 | `depth3_engine_check … <宽度>` | `PASS` |
| G6 等价 | `bucket_equiv.py` | 无 SE ≤0.05 LSB；带 SE ≤0.6 LSB |
| G7 时延 | `coreml_latency_probe` | 与已飞过的臂对比（§S7 的表）：108/180 在 **200–550 µs** 内、612 记下来 |
| G8 入库 | `ctest` ＋ 绑定冒烟 | 5/5；日志有 `bound` ＋ `buckets bound` |

---

## 5. 常见坑（按踩过的顺序）

| # | 坑 | 现象 | 处置 |
|---|---|---|---|
| 1 | ★ 旧导出器**静默丢层** | `--export-buckets` 退出码 0、桶能加载、跑得快，但把 `dproj*`/`se*` 丢了（2026-11-28：108 个张量） | 现在有白名单＋签名校验；**看到 `export drops` 里有杠杆层就是回退到老代码了** |
| 2 | ★ 旧导出器**按位置**拷权重 | 同形状张量错位（结果 NaN 或精度崩），`weight.bin` 大小与参照不同 | 现在按名字拷；G3 会立刻抓到 |
| 3 | `REPO` 层级写错 | `--measure` **静默不测**（`PROBE` 路径不存在） | 已修（六级）；G7 自己跑一遍也行 |
| 4 | `--snr-range` 不传 | 主图 `1.28,34.77`、桶 `-0.18,34.70` | 8 张统一传 `--snr-range 1.28,34.77`（G4 查） |
| 5 | sidecar 没进 `buckets/` | 桶用**默认 scales**、主图用标定的 ⇒ 两臂静默不同 | 脚本已自动复制；入库时确认两处都有 |
| 6 | 多放了 `buckets/base_w612` | 仓库多 1.4 MB、启动多载一个引擎；日志 `(0 paths did not load)` | **不要放**；`(1 path(s) did not load)` 才是正常 |
| 7 | `depth3_engine_check` 参数给错 | 报 `PREDICT_FAIL`（把宽度当成了 repeats） | 第 3 个参数是**宽度** |
| 8 | `bucket_equiv.py` 换算方向 | 把 LSB 当成"除以 s_llr"⇒ 差 400 倍、所有桶都"精确" | 是 **× s_llr(20)**（脚本已修） |
| 9 | 把 SE 臂的桶当"精确" | 期望 0 差，实测 0.2–0.5 LSB，误判为工具坏 | SE 就是**近似**（§6 表）；要精确就选无 SE 臂 |
| 10 | `.keras` sha 与记录不同 | 以为权重变了 | 只有 `weight.bin` 逐字节一致才算同一模型（G3） |
| 11 | 改了默认却"没生效" | `strings gnb` 里还是旧路径 | cache 变量：`cmake -U OCUDU_DEPTH3_DEFAULT_MODEL …` |

---

## 6. 已入库的两个实例（照着它们抄）

| 项 | **b36**（默认） | **b18**（第二模型） |
|---|---|---|
| 目录 | `ai_assets/depth3_ceb36_e120d_1128/` | `ai_assets/depth3_ce120d_1128/` |
| 结构 | 36 块 / dense / `--dense-skip-entry --se` / 496 345 | 18 块 / dense / `--dense-skip-entry` / 243 337 |
| 输入 keras | `e120dswa.keras` sha `29637ac0…` | `e120dswa.keras` sha `d9872918…` |
| 出桶日期 | 2026-11-28（11-29 统一 `--snr-range` 后重导一次） | 2026-11-29 |
| ★ G3 权重同一性 | `f6d8f10c…` | `74855bfc…` |
| ★ G6 等价（w108） | 0.218 LSB RMS（SE ⇒ 近似；500 单元 −0.37%） | 0.004 LSB RMS（无 SE ⇒ 精确） |
| G7 时延 p50 | 108 **393** / 180 **519** / 612 **2 974** µs | 108 **195** / 180 **240** / 612 **1 164** µs |
| 实链 | 5 分钟 32 874 TB / 21.8 MB、0 RLF、94% 落 108/180 | 待飞 |

---

## 7. 与既有文档的关系

| 文档 | 关系 |
|---|---|
| `lib/phy/upper/ai_signal_processors/depth3/ai_train/README.md` §30.5 | 工具侧的简版说明；★ 以本文为准（那里的示例命令早于 `--snr-range 1.28,34.77` 与"结构从源推导") |
| `depth3/ai_assets/*/README.md` | 每份产物的**模型卡**（声明、证据、限制） |
| `ceb36_e120d_npu_live_deployment_plan.md` §11 / §21 / §22 | 这两次出桶与入库的**实测记录**（含坑的原始现象） |
| `gate_measurement_runbook.md` | 尺子/全腿怎么跑、怎么记 |
| `../llr_ai_detection/model_register.md` | 模型代际与"哪一代是默认" |
| `work_tmp/analysis/bucket_equiv.py`、`work_tmp/training/fly_attach_verify.sh` | G6 的测量工具、实链起飞与判定 |

---

★ 状态（2026-12-01）：本流程**已按本文跑过两次**（b36 / b18），产出的两份 bundle 都在 `ai_assets/` 里、契约测试 5/5 通过；
工具侧的三个静默问题（丢层、按位置拷权重、`--measure` 不生效）均已修复。
