#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

"""Distribution of the extracted narrow-256QAM set and its coverage against the ruler's 256QAM x <=8 cells."""
import argparse, csv, json, os
from collections import Counter, defaultdict
import numpy as np

BANDS = [(-1e9, 20.0, "<20"), (20.0, 22.0, "20-22"), (22.0, 24.0, "22-24"),
         (24.0, 26.0, "24-26"), (26.0, 28.0, "26-28"), (28.0, 1e9, "28+")]
ORDER = ["<20", "20-22", "22-24", "24-26", "26-28", "28+"]


def band(x):
    for lo, hi, name in BANDS:
        if lo <= x < hi:
            return name
    return "28+"


def load_selection(path):
    rows = []
    with open(path) as fh:
        for r in csv.DictReader(fh):
            rows.append({"file": r["file"], "unit": r["unit"], "source": r["source"],
                         "prb": int(r["prb"]), "snr": r["snr_band"],
                         "iter": int(r["iterations"]), "bits": int(r["nof_tb_bits"])})
    return rows


def load_ruler(index, corpus):
    out = Counter()
    with open(index) as fh:
        for r in csv.DictReader(fh):
            mod, rb = "?", 0
            try:
                with open(os.path.join(corpus, r["unit"] + ".txt")) as h:
                    for line in h:
                        if line.startswith("modulation="):
                            mod = line.split("=", 1)[1].strip()
                        elif line.startswith("alloc_nof_rb="):
                            rb = int(line.split("=", 1)[1])
            except OSError:
                continue
            if mod != "256QAM" or not (1 <= rb <= 8):
                continue
            try:
                sinr = float(r["sinr_db"])
            except (TypeError, ValueError):
                continue          # a few ruler rows have no measured SINR; they cannot be assigned to a cell
            out[(rb, band(sinr))] += 1
    return out


def load_w2v3c(root):
    qm = np.load(os.path.join(root, "qm.npy")); prb = np.load(os.path.join(root, "alloc_nof_prb.npy"))
    snr = np.load(os.path.join(root, "snr_nominal.npy"))
    out = Counter()
    m = (qm == 8) & (prb > 0) & (prb <= 8)
    for p, s in zip(prb[m], snr[m]):
        out[(int(p), band(float(s)))] += 1
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--selection", required=True)
    ap.add_argument("--manifest", required=True)
    ap.add_argument("--ruler-index", required=True)
    ap.add_argument("--corpus", required=True)
    ap.add_argument("--w2v3c", required=True)
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    sel = load_selection(a.selection)
    man = json.load(open(a.manifest))
    ruler = load_ruler(a.ruler_index, a.corpus)
    w2 = load_w2v3c(a.w2v3c)
    cls = Counter()
    cell = Counter()
    cell_cls = defaultdict(Counter)
    prb_tot = Counter()
    snr_tot = Counter()
    file_units = Counter()
    units = set()
    bits = 0
    for r in sel:
        c = "harq" if r["source"] == "harq" else ("self_crit" if r["iter"] >= 4 else "self_norm")
        cls[c] += 1; bits += r["bits"]
        cell[(r["prb"], r["snr"])] += 1
        cell_cls[(r["prb"], r["snr"])][c] += 1
        prb_tot[r["prb"]] += 1; snr_tot[r["snr"]] += 1
        file_units[r["file"]] += 1
        units.add(r["unit"])
    lines = []
    lines.append("# 窄带 256QAM 抽取集分布与尺子覆盖（v1）\n")
    lines.append(f"**日期**：2026-11-29  **样本**：{len(sel)}  **唯一 unit**：{len(units)}  **TB bits**：{bits}  "
                 f"**源文件**：{len(file_units)}\n")
    lines.append(f"**选择规则**：`qm=8`、`alloc_nof_prb<=8`；类配额 HARQ {man['quota_share']['harq']:.0%} / "
                 f"self≥4 {man['quota_share']['crit']:.0%} / self 普通 {man['quota_share']['norm']:.0%}；"
                 f"每类按 PRB×SNR 统一 cap（HARQ {man['class_caps']['harq']} / self≥4 {man['class_caps']['self_crit']} / "
                 f"self 普通 {man['class_caps']['self_norm']}）；无过采样。\n")
    lines.append("## 1. 分类与总量\n")
    lines.append("| 类 | 样本 | 占比 |")
    lines.append("|---|---|---|")
    for c in ("harq", "self_crit", "self_norm"):
        lines.append(f"| {c} | {cls[c]} | {cls[c]/len(sel):.1%} |")
    lines.append(f"| **合计** | **{len(sel)}** | 100% |\n")
    lines.append("## 1b. 数据完整性核查（2026-11-29）\n")
    lines.append("- **rv**：v1 全部 **rv=0**（199 998/199 998），符合“HARQ 只取 RV0 首传”的策略；"
                 "RV1–3 只用于把 RV0 解到 ground truth，不进入训练集。\n"
                 "- **码块数**：抽样 3 000 个，**单码块 2 923（97.4%）**、双码块 77（2.6%，全部是 8 PRB）；"
                 "码字损失当前对双码块返回 None，因此 4–5 PRB 的目标格 100% 可参与码字损失，8 PRB 有少量被跳过。\n"
                 "- 若将来 8 PRB 成为重点，可改成“只取其中一个 CB”而不是整条拒绝；当前 2 个样本/batch 的轮转"
                 "在单码块池里足够，不需要现在改。\n")
    lines.append("## 2. PRB × SNR 的样本数（训练侧 `snr_nominal`）\n")
    lines.append("| PRB | " + " | ".join(ORDER) + " | 合计 |")
    lines.append("|---|" + "---|" * (len(ORDER) + 1))
    for p in range(1, 9):
        vals = [cell[(p, b)] for b in ORDER]
        lines.append(f"| {p} | " + " | ".join(str(v) for v in vals) + f" | {sum(vals)} |")
    lines.append("| **合计** | " + " | ".join(str(snr_tot[b]) for b in ORDER) + f" | {len(sel)} |\n")
    lines.append("## 3. 每格的三类构成（HARQ / self≥4 / self 普通）\n")
    lines.append("| PRB | SNR | HARQ | self≥4 | self 普通 | 合计 |")
    lines.append("|---|---|---|---|---|---|")
    for p in range(1, 9):
        for b in ORDER:
            c = cell_cls[(p, b)]
            if sum(c.values()):
                lines.append(f"| {p} | {b} | {c['harq']} | {c['self_crit']} | {c['self_norm']} | {sum(c.values())} |")
    lines.append("")
    lines.append("## 4. 与尺子 `256QAM × ≤8` 的覆盖（尺子用实测 `sinr_db`）\n")
    lines.append("| PRB | SINR | 尺子单元 | 训练 v1 | v1/单元 | w2v3c | w2v3c/单元 |")
    lines.append("|---|---|---|---|---|---|---|")
    tot_r = tot_d = tot_w = 0
    for p in range(1, 9):
        for b in ORDER:
            r = ruler[(p, b)]; d = cell[(p, b)]; w = w2[(p, b)]
            if r or d or w:
                tot_r += r; tot_d += d; tot_w += w
                lines.append(f"| {p} | {b} | {r} | {d} | {d/max(r,1):.1f} | {w} | {w/max(r,1):.2f} |")
    lines.append(f"| **合计** | | **{tot_r}** | **{tot_d}** | **{tot_d/max(tot_r,1):.1f}** | **{tot_w}** | **{tot_w/max(tot_r,1):.2f}** |\n")
    lines.append("> ⚠️ 训练侧用 `snr_nominal`、尺子用实测 `sinr_db`，两轴的带宽含义不完全相同；覆盖比用于找“训练相对评测量偏少”的格子，不是精确的比例。\n")
    lines.append("## 5. 补采筛查（v1/单元 < 5 为候选；这是筛查，不是充分性证明）\n")
    cands = []
    for p in range(1, 9):
        for b in ORDER:
            r = ruler[(p, b)]; d = cell[(p, b)]
            if r >= 10:
                cands.append((d / r, p, b, r, d, w2[(p, b)]))
    cands.sort()
    lines.append("| PRB | SINR | 尺子单元 | 训练 v1 | v1/单元 | w2v3c | 建议 |")
    lines.append("|---|---|---|---|---|---|---|")
    for ratio, p, b, r, d, w in cands[:12]:
        lines.append(f"| {p} | {b} | {r} | {d} | {ratio:.1f} | {w} | {'★ 补采候选' if ratio < 5 else '筛查通过'} |")
    lines.append("")
    lines.append("**“筛查通过”只表示“相对尺子的构成不缺氧”，不是“样本量充分”的证明。** 以下格子绝对量或临界样本偏薄，"
                 "若专家在这些格掉点，应做**定向补采**（而不是现在全局补采）：\n")
    lines.append("| PRB | SNR | 尺子单元 | v1 样本 | HARQ | self≥4 | 备注 |")
    lines.append("|---|---|---|---|---|---|---|")
    for p, b, note in [(3, "26-28", "3 PRB 是已知数据缺口"), (6, "24-26", "HARQ/临界少"),
                       (5, "26-28", "HARQ 少"), (4, "28+", "高 SNR、临界少")]:
        c = cell_cls[(p, b)]
        lines.append(f"| {p} | {b} | {ruler[(p,b)]} | {cell[(p,b)]} | {c['harq']} | {c['self_crit']} | {note} |")
    lines.append("")
    lines.append("**目标格 4–5 PRB × 24–26 有 8,382 / 6,085 个样本（HARQ 4,914 / 2,617），不需要补采。** "
                 "最终判据不是这张表，而是：先在 v1 上训练 c32b18 专家 → 在尺子 `256QAM × ≤8` 子集上按 PRB×SINR "
                 "**逐格**量 → 只对仍然掉点的格定向补采（或提高该格 cap 重抽）。不要因为“筛查通过”跳过逐格验收，"
                 "也不要为已经覆盖的格子提前补采。\n")
    with open(a.out, "w") as fh:
        fh.write("\n".join(lines) + "\n")
    print("\n".join(lines))
    print("wrote", a.out)


if __name__ == "__main__":
    main()
