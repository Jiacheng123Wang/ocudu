#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 Jiacheng Wang
# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

#
# WHAT THIS IS (2026-09-27): the OCUDU_* environment knobs this tree reads, with the facts a reader needs
# before flying a leg - the DEFAULT each one resolves to (read off its guard expression, not off prose),
# where it is read, how many sites read it, and HOW MANY LEGS HAVE ACTUALLY FLOWN IT.
#
# WHY IT EXISTS. The tree keeps accumulating knobs without a single list: the record names them one at a
# time, in the section that introduced each, and two questions kept being asked by hand - "is this switch
# part of the delivery shape (default ON) or a measurement arm?" and "has anyone ever flown this?".
# Both are mechanical, so they are generated. The leg column is the load-bearing one when leg logs exist: a
# knob that no leg has ever carried is either a new instrument or a retired one, and the two look identical
# in the source.
#
# The classification is a HEURISTIC on the guard, and it says so per row (`?` = read the comment). It is
# generated output: regenerate rather than edit. Curated prose for sections 1-2 lives in this generator;
# the longer appendix (current semantics, removed knobs, build controls) is maintained in the .md after the
# generated part.
#
# 2026-10-01 REPAIR (four defects, each found by comparing the output against the source):
#   * SELF-REFERENCE: doc_mentions() walked doc_chinese/** including THIS SCRIPT'S OUTPUT, and the inventory
#     lists every knob by construction - so every knob counted as "mentioned in the record" from the second
#     generation onwards and section 3.1 (the retirement list) could only ever shrink to 0. It read 0 for
#     the 8 offline arms that the previous generation had itself listed. The output file is now skipped.
#   * WINDOW OVERRUN: the 10-line window runs past this knob's read into the NEXT knob's read, so
#     OCUDU_CE_EDGE_CHECK (a diagnostic, default OFF) was classified ON on the guard of the knob 9 lines
#     below it and printed in section 1 - the delivery-shape whitelist. The window is now cut at the first
#     read of a DIFFERENT knob.
#   * VARIABLE NAME: the boolean shapes assumed the value is held in `env`; OCUDU_DFT_WAIT_PER_SLOT holds it
#     in `arm`, and OCUDU_DFT_RELEASE_BLOCK's guard is `if (env == nullptr) { return true; }` (default ON
#     since 5.9.49, per its own warning text) which the crude early-return rule called OFF. Both shapes are
#     recognised now, bound to the identifier this knob's own getenv() is assigned to.
#   * VALUE DEFAULTS: a knob whose default is a plain number (`= 8`) or a string (`= "vdsp"`) reported `?`.
#     Recognised in the ternary and strcmp forms; `?` remains for the "set = on" inline predicates, which are
#     deliberately NOT read as ON - section 1 is a whitelist and a probe must never enter it.
#
# usage:  python3 doc_chinese/phy_latency/wip/gen_knob_inventory.py > doc_chinese/ocudu_env_knobs_inventory_and_leg_whitelist.md

import collections
import os
import re
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", ".."))
LOGDIR = os.path.join(ROOT, "doc_chinese", "phy_pipeline_gpu", "wip", "logs")
# WHERE THE LEGS ARE. TWO roots since 2026-10-05, and this is the difference between a correct inventory and a
# misleading one: the macos_thread_priority workstream writes its own legs under its own wip/logs, while
# phy_pipeline_gpu/wip/logs keeps the history it grew up with. Scanning one root silently reports every knob the
# other workstream flew as "never flown" - and the flight column is the one column this file exists for (the
# source cannot tell a new instrument from a retired one). Both readers of the whitelist (leg_gate.sh,
# milestone_audit.sh) were pointed at both roots for the same reason on the same day.
# ... plus EVERY workstream's (2026-10-06): the pair above was written when there were two, and the
# metal_kernel_fusion workstream opened a third - a leg flown into it was invisible to the "legs flown" column,
# which is the one column this file exists for. Discovered, so the next workstream needs no edit here.
LOGDIRS = [LOGDIR, os.path.join(ROOT, "doc_chinese", "macos_thread_priority", "wip", "logs")]
import glob as _glob
for _d in sorted(_glob.glob(os.path.join(ROOT, "doc_chinese", "*", "wip", "logs"))):
    if _d not in LOGDIRS:
        LOGDIRS.append(_d)
SELF = os.path.join(ROOT, "doc_chinese", "ocudu_env_knobs_inventory_and_leg_whitelist.md")  # own output
SRC_EXT = (".cpp", ".h", ".mm", ".metal")

READ_RX = re.compile(r'getenv\(\s*"(OCUDU_[A-Z0-9_]+)"\s*\)')
# Not every read is a literal getenv("OCUDU_*'): several helpers take the name as an argument.  Missing these
# made the old inventory claim "every OCUDU_* knob" while omitting the CE compute-unit tier, the paced-commit
# timings, the stage-repeat probes and the handoff/probe test harness knobs.  The helper names below are the
# complete set of such calls in this tree (checked by diffing every OCUDU_ string literal against the table).
HELPER_RX = re.compile(r'(?:env_us|env_unsigned|stage_repeat|compute_units_from_env)\(\s*"(OCUDU_[A-Z0-9_]+)"')

# Effective defaults that the guard-expression heuristic cannot read correctly.  Each value below was checked
# against the current code, not inferred from history.  The generated table calls these out instead of printing a
# misleading OFF or ? for a knob whose real default is a value, a mode, or a consumer-dependent policy.
DEFAULT_OVERRIDES = {
    # Consumer-dependent tri-state: unset follows the factory's path requirement (the fused gpu lane needs no host
    # copies; the AI arm and CPU-equalizer paths do); OCUDU_CE_HOST_SCALARS=0/1 is an explicit override.
    "OCUDU_CE_HOST_SCALARS": "AUTO",
    # Returned when the env is unset; this is a string default, not a boolean.
    "OCUDU_CE_LANE_ORDER": '= "merged"',
    # Depth-3: effective defaults imposed by the receiver / npu translator / input-plane helper.
    "OCUDU_DEPTH3_BUCKETS": "AUTO",
    "OCUDU_DEPTH3_COMPUTE_UNITS": '= "cpu_ne"',
    "OCUDU_DEPTH3_DOMAIN_GATE": '= "none"',
    "OCUDU_DEPTH3_FALLBACK": "AUTO",
    "OCUDU_DEPTH3_FAST_LLR_THRESHOLD": "= 6",
    "OCUDU_DEPTH3_FAST_MODEL": "OFF",
    "OCUDU_DEPTH3_GATE_REPORT": "OFF",
    "OCUDU_DEPTH3_IGNORE_REPORTING_HEADS": "OFF",
    "OCUDU_DEPTH3_MIN_PRB": "= 1",
    "OCUDU_DEPTH3_NARROW_MAX_PRB": "= 8",
    "OCUDU_DEPTH3_NARROW_MODEL": "OFF",
    "OCUDU_DEPTH3_PREPARE_FULL_PLANE": "OFF",
    "OCUDU_DEPTH3_PREPARE_ON_SYMBOL": "OFF",
    "OCUDU_DEPTH3_SHARED_ENGINE": "ON",
    "OCUDU_DEPTH3_SHARED_SINR_CAL": "AUTO",
    "OCUDU_DEPTH3_SINR": "OFF",
    "OCUDU_DEPTH3_TIMING": "OFF",
    # Depth-4: unset model leaves every codeblock on the classical decoder; sample=1 and units=all are the defaults
    # the helper logs and the code uses.  Current code dumps interesting calls to /tmp/depth4_dump when the env does
    # not name a directory (the source comment in pusch_depth4_decoder.cpp is stale on that point).
    "OCUDU_DEPTH4_COMPUTE_UNITS": '= "all"',
    "OCUDU_DEPTH4_DUMP_DIR": '= "/tmp/depth4_dump"',
    "OCUDU_DEPTH4_MODEL": "OFF",
    "OCUDU_DEPTH4_SAMPLE": "= 1",
    # Capture: LLR capture is off unless selected; RV unset means all redundancy versions, not OFF.
    "OCUDU_UL_DUMP_LLR": "OFF",
    "OCUDU_UL_DUMP_RV": "ALL",
    "OCUDU_UL_RX_HALF_SLOT": "OFF",
    # Knobs read through helpers, not a literal getenv("...").  Values are the helpers' fallbacks; stage_repeat()
    # returns 1 and clamps [1,64], Core ML's helper defaults to all, and the paced wait is half the period.
    "OCUDU_CE_COMPUTE_UNITS": '= "all"',
    "OCUDU_CE_CORR_REPEAT": "= 1",
    "OCUDU_CE_INV_REPEAT": "= 1",
    "OCUDU_CE_W_REPEAT": "= 1",
    "OCUDU_CE_REFORMAT_REPEAT": "= 1",
    "OCUDU_CE_LSE_REPEAT": "= 1",
    "OCUDU_CE_CFO_REPEAT": "= 1",
    "OCUDU_CE_SMOOTH_REPEAT": "= 1",
    "OCUDU_CE_SIGMA2_REPEAT": "= 1",
    "OCUDU_CE_POWER_REPEAT": "= 1",
    "OCUDU_CE_EPRE_REPEAT": "= 1",
    "OCUDU_UL_PACED_THREADS": "= 1",
    "OCUDU_UL_PACED_COMMIT_LEAD_US": "= 0",
    "OCUDU_UL_PACED_COMMIT_WAIT_US": "AUTO",
    "OCUDU_UL_PACED_COMMIT_THREADS": "= 1",
    "OCUDU_UL_LANE_GRID_LEAD_US": "= 200",
    "OCUDU_HANDOFF_RE": "= 204",
    "OCUDU_HANDOFF_SYMBOLS": "= 12",
    "OCUDU_HANDOFF_THREADS": "= 1",
    "OCUDU_HANDOFF_ROUNDS": "= 3",
    "OCUDU_PROBE_SYMBOLS": "= 14",
    "OCUDU_PROBE_K": "= 7",
    "OCUDU_PROBE_ITERS": "= 20",
    "OCUDU_PROBE_LAYERS": "= 1",
    "OCUDU_PROBE_PORTS": "= 1",
}


def tracked_files():
    # `utils` joined the roots on 2026-10-01: the compat layer (utils/macos_compat) is where the macOS scheduling
    # knobs live, and a scope that skipped it would report "the whole tree" while missing exactly the switches the
    # thread-stability workstream adds (OCUDU_SCHED_VERBOSE / _ATTR_QOS / _SKIP_POSIX_RT).
    out = subprocess.run(["git", "-C", ROOT, "ls-files", "lib", "apps", "include", "tests", "utils"],
                         capture_output=True, text=True, check=True).stdout
    return [p for p in out.split("\n") if p.endswith(SRC_EXT)]


def classify_default(window):
    """ON / OFF / AUTO / ? - read off the guard expression, in the three shapes this tree uses.
    `window` is the 4 source lines around the getenv() (or a string)."""
    w = " ".join(("\n".join(window) if isinstance(window, (list, tuple)) else window).split())
    # The window is 10 lines, so it can run past this knob's read into the NEXT knob's read (two knobs a few
    # lines apart are common). A guard that belongs to the next knob must not be read as this knob's default:
    # cut at the first read of a DIFFERENT knob - reading the same knob twice in one window is fine.
    first = re.search(r'getenv\(\s*"(OCUDU_[A-Z0-9_]+)"', w)
    if first:
        for m in re.finditer(r'getenv\(\s*"(OCUDU_[A-Z0-9_]+)"', w[first.end():]):
            if m.group(1) != first.group(1):
                w = w[:first.end() + m.start()]
                break
    # The variable that holds THIS knob's value is not always called `env` (OCUDU_DFT_WAIT_PER_SLOT uses `arm`),
    # so the boolean shapes below are bound to the identifier that this knob's own getenv() is assigned to.
    name = first.group(1) if first else None
    bound = [m.group(1) for m in re.finditer(r'(\w+)\s*=\s*(?:std::)?getenv\(\s*"(OCUDU_[A-Z0-9_]+)"', w)
             if m.group(2) == name] or ["env"]
    # default ON: `(v == nullptr) || (strtoul(v, nullptr, 10) != 0)`
    # default OFF written positively: `(v != nullptr) && (strtoul(v, nullptr, 10) != 0)`
    # default OFF written negatively: `(v == nullptr) || (strtoul(v, ...) == 0)`
    # ... and the fourth combination.
    strtoul_shapes = [("==", r"\|\|", "!=", "ON"), ("!=", "&&", "!=", "OFF"),
                      ("==", r"\|\|", "==", "OFF"), ("!=", "&&", "==", "ON")]
    for null_cmp, glue, zero_cmp, verdict in strtoul_shapes:
        for v in bound:
            pattern = (re.escape(v) + r"\s*" + null_cmp + r"\s*nullptr\)\s*\(?\s*" + glue + r"\s*\(?\s*"
                       + r"(?:std::)?strtoul[^;]*" + zero_cmp + r"\s*0")
            if re.search(pattern, w):
                return verdict
    if re.search(r"return\s+0\s*;\s*//\s*AUTO", w) or re.search(r"//\s*AUTO", w):
        return "AUTO"
    # default OFF written as an early return: `if (getenv("X") == nullptr) { ... return; }` (void), and the
    # mirror of it that returns a VERDICT: `if (env == nullptr) { return true; }` is ON - that is
    # OCUDU_DFT_RELEASE_BLOCK's shape, whose default has been ON since 5.9.49 ("using the default (armed)"
    # in its own warning text). The crude `== nullptr) {` + `return` rule below would call that OFF.
    for v in bound + ["env"]:
        m = re.search(r"if\s*\(\s*" + re.escape(v) + r"\s*==\s*nullptr\s*\)\s*\{[^{}]*?\breturn\s+(true|false)\b", w)
        if m:
            return "ON" if m.group(1) == "true" else "OFF"
    if re.search(r"==\s*nullptr\)\s*\{", w) and re.search(r"\breturn\b", w):
        return "OFF"
    # the knob read as a PREDICATE: `return std::getenv("X") != nullptr;` (set = on) / `== nullptr;`
    if re.search(r"return\s+(?:std::)?getenv\([^)]*\)\s*!=\s*nullptr", w):
        return "OFF"
    if re.search(r"return\s+(?:std::)?getenv\([^)]*\)\s*==\s*nullptr", w):
        return "ON"
    # a VALUE default rather than a boolean: `x = (env == nullptr) ? 1U : strtoul(env, ...)`. The unset case IS
    # the default a leg runs with, so report the value instead of giving up (the knob inventory's job is what a
    # reader needs before flying; `?` for a knob whose default is a plain number hides it).
    m = re.search(r"env\s*==\s*nullptr\)\s*\?\s*([0-9]+)[uU]?\s*:", w)
    if m:
        return f"= {m.group(1)}"
    for v in bound:
        m = re.search(re.escape(v) + r"\s*==\s*nullptr\)\s*\?\s*([0-9]+)[uU]?\s*:", w)
        if m:
            return f"= {m.group(1)}"
    # a STRING default: `(name == nullptr) || (std::strcmp(name, "value") == 0)` - unset means this value,
    # i.e. the same shape as the boolean predicate above with one string comparison instead of strtoul
    # (OCUDU_DFT_BACKEND). The variable is not always named `env`, and the platform `#if` that guards the
    # whole expression can sit above the read window, so the row is the VALUE and the note says where it
    # applies.
    m = re.search(r"(\w+)\s*==\s*nullptr\)\s*\|\|\s*\(?\s*(?:std::)?strcmp\(\s*\1\s*,\s*\"([^\"]+)\"\s*\)\s*==\s*0", w)
    if m:
        return f'= "{m.group(2)}"'
    # a VALUE default in the ternary form: `const char* e = getenv("X"); ... (e != nullptr) ? strtoul(e,...) : 8U`.
    # The identifier that holds the getenv result has to be the one the ternary tests, so a ternary on some
    # OTHER variable inside the same window (OCUDU_LANE_ABLATE_EVERY) is not mistaken for the default.
    for name in set(re.findall(r"(\w+)\s*=\s*(?:std::)?getenv\(", w)):
        # `[^;]*?` rather than `[^:;]*`: the "then" branch usually contains `std::` (a colon of its own), so the
        # separator has to be found by backtracking from the FIRST literal after a colon.
        m = re.search(r"\(\s*" + re.escape(name) + r"\s*!=\s*nullptr\s*\)\s*\?\s*[^;]*?:\s*"
                      r"([0-9][0-9.eE+-]*[uUfF]?|\"[^\"]*\")\s*[;),]", w)
        if m:
            return f"= {m.group(1).rstrip('uUfF')}"
        # the mirrored form: the default is the THEN branch - `(mode_override == nullptr) ? "auto" : ...`
        m = re.search(r"\(\s*" + re.escape(name) + r"\s*==\s*nullptr\s*\)\s*\?\s*"
                      r"([0-9][0-9.eE+-]*[uUfF]?|\"[^\"]*\")\s*:", w)
        if m:
            return f"= {m.group(1).rstrip('uUfF')}"
    # LAST, so that every more specific shape above still wins: the same OFF written as a COMPOUND guard,
    # `if ((env == nullptr) || (env[0] == '\0') || ...) { return; }` - the "set = on, unset = off" idiom the macOS
    # scheduling knobs use. Placed before the value rules it would have read OCUDU_DFT_BACKEND's
    # `(name == nullptr) || (strcmp(name, "vdsp") == 0)` as OFF and hidden its real default; the first attempt did
    # exactly that, which is why the rule lives here (2026-10-01, with the three OCUDU_SCHED_* knobs).
    # The `return` has to be the VOID one: the old OCUDU_UL_RX_POOL_DROP shape (`return (v == nullptr) || (atoi(v) != 0);`,
    # removed from the tree) meant the OPPOSITE (unset = ON), so a rule that fired on any `return` would have replaced
    # its honest `?` with a wrong OFF. Both were tried while adding these knobs.
    if re.search(r"==\s*nullptr\s*\)\s*\|\|", w) and re.search(r"\breturn\s*;", w):
        return "OFF"
    return "?"


def default_of(sites, knob=None):
    """The first site whose guard this script recognises. Sites are not equal: the first read of a knob is
    often a predicate helper (`return getenv("X") != nullptr;`) rather than the guard that decides the
    default, and either one answers the question - so the first RECOGNISED shape wins.

    A small set of current knobs have defaults that are values, modes or consumer-dependent policies; those are
    listed in DEFAULT_OVERRIDES above and win over the heuristic."""
    if (knob is not None) and (knob in DEFAULT_OVERRIDES):
        return DEFAULT_OVERRIDES[knob]
    for _, _, win in sites:
        d = classify_default(win)
        if d != "?":
            return d
    return "?"


def scope_of(path):
    """Where the first read lives. `test` = an offline harness/unit test (its arms never fly on air, which
    is why they have no leg and no record - that is normal, not dead code)."""
    if path.startswith("tests/") or "/test/" in path:
        return "test"
    return path.split("/")[0]


def module_of(path):
    parts = path.split("/")
    if len(parts) >= 4 and parts[0] == "lib" and parts[1] == "phy":
        return "/".join(parts[:4]) if parts[2] in ("upper", "lower", "generic_functions", "metal") else "/".join(parts[:3])
    return "/".join(parts[:2])


def doc_mentions():
    """How often the RECORD names each knob (dev doc + memos + the plan). The `knob :` registration line
    only exists in the newer legs - measured 2026-09-27: 3 of the 108 `s`-series legs carry it - so the
    logs alone would report a knob flown in the s-series as never used. The record covers the history.

    THIS FILE'S OWN OUTPUT IS NOT THE RECORD (fixed 2026-10-01): the inventory lists every knob by
    construction, so counting it made every knob 'mentioned' from the second generation onwards and the
    retirement list of section 3.1 could only ever shrink to 0 - a self-reference, not a measurement."""
    counts = collections.Counter()
    files = collections.Counter()
    for base, _, names in os.walk(os.path.join(ROOT, "doc_chinese")):
        for n in names:
            if not n.endswith(".md"):
                continue
            path = os.path.join(base, n)
            if os.path.abspath(path) == SELF:
                continue
            try:
                txt = open(path, errors="replace").read()
            except OSError:
                continue

            for k in set(READ_RX.findall(txt)) | set(re.findall(r"OCUDU_[A-Z0-9_]+", txt)):
                c = txt.count(k)
                if c:
                    counts[k] += c
                    files[k] += 1
    return counts, files


def legs_per_knob():
    """How many legs carried each knob, from the `knob : NAME=VALUE` lines run_leg.sh prints into stderr.
    This is the column that separates 'new instrument' from 'retired': the source cannot tell them apart.
    Both log roots are scanned (see LOGDIRS) - a leg is evidence wherever the workstream that flew it writes."""
    counts = collections.Counter()
    values = collections.defaultdict(set)
    for logdir in LOGDIRS:
        if not os.path.isdir(logdir):
            continue
        for name in os.listdir(logdir):
            if not name.endswith(".log.stderr"):
                continue
            try:
                with open(os.path.join(logdir, name), errors="replace") as fh:
                    head = fh.read(262144)  # the knob lines are in the report header
            except OSError:
                continue
            for m in re.finditer(r"^knob\s*:\s*(OCUDU_[A-Z0-9_]+)=(\S*)", head, re.M):
                counts[m.group(1)] += 1
                values[m.group(1)].add(m.group(2))
    return counts, values


def leg_log_count():
    """How many `.log.stderr` leg headers are available in the configured log roots. Zero means the leg column
    and section 3.1's 'never seen' split cannot be interpreted as evidence about the code; the generator says so
    rather than letting missing logs masquerade as retired knobs."""
    total = 0
    for logdir in LOGDIRS:
        if os.path.isdir(logdir):
            total += sum(1 for name in os.listdir(logdir) if name.endswith(".log.stderr"))
    return total


def main():
    hits = collections.defaultdict(list)
    for path in tracked_files():
        try:
            with open(os.path.join(ROOT, path), errors="replace") as fh:
                lines = fh.read().splitlines()
        except OSError:
            continue
        for i, line in enumerate(lines):
            for m in READ_RX.finditer(line):
                hits[m.group(1)].append((path, i + 1, lines[i:i + 10]))
            for m in HELPER_RX.finditer(line):
                hits[m.group(1)].append((path, i + 1, lines[i:i + 10]))
    # A few production knobs are also read by tests whose path sorts earlier.  "First read site" is meant to
    # tell the reader where the live behaviour is read; prefer a production site over a test site when both exist.
    for rows in hits.values():
        rows.sort(key=lambda row: 0 if scope_of(row[0]) != "test" else 1)
    leg_counts, leg_values = legs_per_knob()
    leg_logs = leg_log_count()
    doc_counts, doc_files = doc_mentions()

    head = subprocess.run(["git", "-C", ROOT, "rev-parse", "--short=10", "HEAD"],
                          capture_output=True, text=True).stdout.strip()

    print("# OCUDU_* 环境旋钮清单 + 验收腿白名单（**生成物** + 人工判读）\n")
    print("> 范围是**整棵树**（`lib/`、`apps/`、`include/`、`tests/`、`utils/`）：直接 `getenv(\"OCUDU_*\")`，以及通过 `env_us`、"
          "`env_unsigned`、`stage_repeat`、`compute_units_from_env` 等 helper 传入变量名的读取。")
    print("> 2026-10-01 从 `phy_latency/knob_inventory.md` 上移到本目录并改名（旧路径只作历史）。")
    print()
    print("> 生成方式：`python3 doc_chinese/phy_latency/wip/gen_knob_inventory.py > doc_chinese/ocudu_env_knobs_inventory_and_leg_whitelist.md`")
    print(f"> 本次生成：commit `{head}`。**不要手改正文**——改生成器或改人工判读小节。")
    print("> ⚠ 这条重定向命令只输出 §1–§3；§4–§8 是人工判读节，重新生成后必须从旧文件接回，切勿让重定向直接覆盖。")
    print("> （生成器把**生成那一刻的 HEAD**写进这一行；要把这一行也追平 HEAD，就重跑生成器再提交一次——那一次是纯文档差异。）")
    print(">")
    print("> **读取点**默认取交付代码中的首个读取点；若同一旋钮同时被 test 与交付代码读取，显示交付代码的那一处。")
    print("> **默认值**是**从守卫表达式读出来的**（`ON` = 不设或非 0 都开；`OFF` = 必须显式置 1；`AUTO` = 由别处推导；"
          "`= 14` / `= \"vdsp\"` = 默认是一个**值**而不是开关，腿不设它时用的就是这个值；`?` = 需要读注释）。")
    print("> 生成器只认**本旋钮自己那次读取**的守卫（窗口在下一个旋钮的读取处截断），并且只认几种写法："
          "`?` 里绝大多数是「置位即开」的探针/实验选择器（`static const bool x = (std::getenv(\"X\") != nullptr);`），"
          "生成器**故意不把它们判成 `ON`** —— §1 是验收腿白名单，**宁可漏，不可错**。")
    print("> 少数默认值是值/模式或消费方决定的（如 `OCUDU_CE_HOST_SCALARS`、depth-3 的 gate/compute-units/fallback、depth-4 的 model/sample），"
          "生成器用 `AUTO`/具体值覆盖；覆盖清单是 `gen_knob_inventory.py` 的 `DEFAULT_OVERRIDES`，每项都按当前代码核对。")
    print("> 「记录提及」统计的是**其它文档**的引用，**不含本文件自身**（避免清单列出后自我证明）；因此人工判读节中的补充说明不会改变该列。")
    print("> **飞过的腿数**来自所有工作流日志根（`doc_chinese/*/wip/logs`，含最初的 `phy_pipeline_gpu/wip/logs` 与 `macos_thread_priority/wip/logs`）里 `*.log.stderr` 顶部的 `knob : NAME=VALUE` 登记行 —— 这是**唯一能区分「新仪器」与「已退役」的一列**，"
          "源码里两者长得一样；只扫一个根会把另一条工作线飞过的旋钮报成「从没飞过」✗。"
          "**什么叫一条 leg**（本表这一列的计量单位）：**一次空口运行 + 一份配置** = 一个 arm、一对日志、一份 `.protocol.txt`，"
          "是本工作流的**证据原子**（要么可引用、要么作废重飞）；词源是飞行试验里的一个航段 —— 定义见 `run_leg.sh` 头部与计划文档 11.102 ✓。")
    if leg_logs == 0:
        print("> ⚠ **本次生成时所有 leg 日志根里都没有 `*.log.stderr`**（扫描 `doc_chinese/*/wip/logs`）："
              "下面「飞过的腿」全为 0，§3.1 的「没有腿登记行」只说明没有可核对的日志，**不能据此判定退役**；"
              "历史腿计数见早先提交，恢复日志后重跑生成器即可恢复该列。")
    print()
    n_leg = sum(1 for k in hits if leg_counts.get(k))
    n_doc = sum(1 for k in hits if doc_counts.get(k) and not leg_counts.get(k))
    n_none = sum(1 for k in hits if not leg_counts.get(k) and not doc_counts.get(k))
    n_on = sum(1 for k in hits if default_of(hits[k], k) == "ON")
    n_test = sum(1 for k in hits if scope_of(hits[k][0][0]) == "test")
    print(f"合计 **{len(hits)}** 个旋钮：**{n_on}** 个默认 `ON`"
          f"（`OCUDU_DFT_RELEASE_TOKENS_EARLY` 于 2026-09-28 由 OFF 改为 ON：**理由 = 输入保持**，"
          f"见开发文档 6.157；6.156 当初写的\"吃掉接收尾巴 60-70×\"**已被 6.157 撤回**）"
          f"（= 交付形态的一部分）；"
          f"**{n_leg}** 个有腿登记行、**{n_doc}** 个只在记录里出现过、**{n_none}** 个两处都没有；其中 **{n_test}** 个的首个读取点在 `test/`（离线臂）。"
          f"（本次可扫描 leg 日志 {leg_logs} 个。）")
    print()

    # ---- the curated part: what a reader needs before flying -----------------------------------------
    print("## 1. 交付形态的一部分（默认 `ON`）——**验收腿上不许出现「改成 OFF」的值**")
    print()
    print("| 旋钮 | 默认 | 读取点 | 飞过的腿 | 说明 |")
    print("|---|---|---|---|---|")
    notes_on = {
        "OCUDU_CE_CFO_FUSED": "CE：CFO 估计与应用合并为一条派发（`=0` 回退拆分路径）",
        "OCUDU_CE_CORR_DEV": "CE：相关矩阵在设备端构造（`=0` 回退主机构造）",
        "OCUDU_CE_CORR_FENCED": "CE：相关前缀走带 fence 的路径，避免 K1 读到半写矩阵",
        "OCUDU_CE_CORR_MERGED": "CE：A 与 R_hp 合并到一次派发",
        "OCUDU_CE_CORR_PAIR": "CE：fenced 路径上两组相关矩阵合并构造",
        "OCUDU_CE_DEV_SIGMA2": "CE：噪声方差在设备端计算",
        "OCUDU_CE_DEV_STATS": "CE：设备端计算统计量（RSRP/EPRE 等）",
        "OCUDU_CE_DEV_TA": "CE：定时提前量在设备端计算",
        "OCUDU_CE_DEV_Y": "CE：设备端写出 pilot y 向量，省主机拷贝",
        "OCUDU_CE_EDGE_FUSE": "CE：edge 相关组并入融合 command buffer",
        "OCUDU_CE_GPU_INVERT": "CE：相关矩阵求逆在 GPU/Metal 上执行",
        "OCUDU_CE_HOLD_EXTRACTION": "CE：提取阶段 command buffer 为 weights 阶段保持打开，合并提交",
        "OCUDU_CE_K0A_RATIO_DEV": "CE：K0/A 比值在设备端计算",
        "OCUDU_CE_SIGMA2_EPRE": "CE：噪声方差与 EPRE 求和合并为一条派发",
        "OCUDU_CE_TAIL_DEV": "CE：edge/tail 相关矩阵在设备端构造",
        "OCUDU_EQ_DEFER_ENCODE": "均衡：批量延迟编码（`=0` 回退逐符号）",
        "OCUDU_EQ_DEV_TABLES": "均衡：gather 表在设备端构造",
        "OCUDU_EQ_GATHER": "均衡：符号数据在设备端 gather（`=0` 回退主机 gather）",
        "OCUDU_LANE_FUSE_EQDEMOD": "PUSCH lane：均衡与解映射合并到同一 route/提交（`=0` 回退）",
        "OCUDU_DEPTH3_SHARED_ENGINE": "WP1：默认共享 regular/UCI 的 depth-3 engine stock（8 个 model engine）；`=0`/false/off/no 回退 per-arm（16 个）。以结构收益和无负收益证据设为默认 ON。",
        "OCUDU_DFT_OPEN_BLOCK": "前端一个时隙的变换合成一条派发（P2-B′，V1 −38.7% 的那一刀）",
        "OCUDU_DFT_RELEASE_BLOCK": "D1 交棒：前端块**不提交**就交给车道（融合车道的定义之一，5.9.49 起默认开）",
        "OCUDU_EQ_DIRECT_GRID": "均衡直接读网格（`y_gather` 消失，派发 10→6/跳）",
        "OCUDU_DEMOD_DEFER_ENCODE": "解映射延迟编码（融合车道的分组形状）",
        "OCUDU_CE_Y_DIRECT": "信道估计直接读 y（省一次 gather）",
        "OCUDU_DFT_RELEASE_TOKENS_EARLY": "P2-E：输入令牌在\"最后一个读输入的派发\"之后释放（默认开的理由 = 去掉输入保持；"
                                          "**不是接收尾巴的修复** —— 见开发文档 6.157）",
    }
    on_list = [k for k in sorted(hits) if default_of(hits[k], k) == "ON"]
    for knob in on_list:
        rows = hits[knob]
        site = f"{rows[0][0]}:{rows[0][1]}"
        print(f"| `{knob}` | ON | `{site}` | {leg_counts.get(knob, 0)} | {notes_on.get(knob, '—')} |")
    print()
    print("## 2. 探针、实验臂与消去法（**不是**交付形态；默认 `OFF` 或需要显式给值）")
    print()
    print("| 旋钮 | 默认 | 读取点 | 飞过的腿 | 说明 |")
    print("|---|---|---|---|---|")
    curated_new = {
        "OCUDU_CE_HOST_SCALARS": "**CE host-scalar 显式 A/B/回退（非交付默认）**：不设时跟随工厂的消费方要求——融合 gpu lane 不读 host 副本（交付读取 0/hop），AI arm 与 CPU-equalizer 混合路径需要副本；`=0` 关闭，任何非 0 强制打开。2026-12-30 第 15 轮真实 UE 的 gpu 腿在这个默认下 contract MET；`=1` 是 A/B 而不是交付形状，**不在白名单**。",
        "OCUDU_LANE_ABLATE": "消去法总开关：各阶段的绑定换成 `lane_ablate_noop`（只换 kernel，网格/屏障/提交结构不变）",
        "OCUDU_LANE_ABLATE_EVERY": "**修饰符**（默认 1 = 每跳都消去；只在 `OCUDU_LANE_ABLATE=1` 时有意义）：`=8` = 每 8 跳消去 1 跳，全消去手机接不进来（p79）",
        "OCUDU_LANE_ABLATE_STAGE": "**修饰符**（只在 `OCUDU_LANE_ABLATE=1` 时有意义）：只消去哪一**阶段族**——`front_end`/`ce`/`eq`/`demap`（`|` 或 `,` 组合），不设 = `all` = 历史行为；拼错的名字按 `all` 处理并打 WARNING。族级账单靠它，覆盖度看报告里的 `Q9-F5 ablation coverage`（开发文档 6.162）",
        "OCUDU_METAL_GPU_TIME": "**探针**：给每条 cb 装 GPU 时间戳（per-label 表的来源；验收腿一直带着它）",
        "OCUDU_UL_PHASE_SEGMENTS": "**探针**：上行相位分段读数（验收腿一直带着它）",
        "OCUDU_UL_TIMING_EVENTS": "**探针（新，开发文档 6.240–6.243）**：打印**最慢的 K 次接收等待**与**最迟的 K 次 DL 交接**，各带**宿主墙钟**（`wall=` UTC + `epoch_ms=` + 窗口两端 `began_ms=`/`due_ms=`）、当时的 `load1`，以及**本进程在那个窗口里的 CPU 时间与自愿/非自愿切换增量**（`cpu=`/`ivcsw=`/`nvcsw=`/`base_age=`）—— 用来把 `[ul_rx_wait]` 的尖峰、DL 的迟到和 `.log` 里 `[RF] Real-time failure in RF` 的行对到**同一条时间轴**上。★ 判读只看 **`cpu=` 对窗口**：`cpu ≈ wait` ⇒ 进程一直有 CPU ⇒ 是**电台/USB 侧**晚；`cpu ≈ 0` 或 `ivcsw>0` ⇒ 进程没被调度 ⇒ **宿主调度**。（`load1` 是 60 s 平均，**看不见 10 ms 级事件**，别用它判 —— 纪律 78）",
        "OCUDU_UL_SLOT_TRACE": "**探针**：每**时隙**时间线（`=N` = 最多记 N 个时隙，非数字 = 开且用默认上限）。和上面两个一样被两条闸门当「任意值」接受，但它比相位分段宽得多，**验收腿不需要它**——只在追「某个时隙为什么晚」时开（开发文档 6.145⑹⑴；`=64` 曾打出 512 行，见 `ul_pipeline_probe.h` 的注）",
        "OCUDU_DFT_BACKEND": "前端变换的**后端选择**：`=vdsp`（Apple 上**不设就是它**，所以白名单接受）｜`=generic`（**A/B 对照臂**，n78 p170/p171、n1 p172/p173 用它跑 generic 那一侧）。非 Apple 平台根本不编进这条分支，所以这一行的「默认」只在 Apple 上有意义",
        "OCUDU_DFT_BATCH_SYMBOLS": "前端批量：不设 = `AUTO`（= 一个时隙自己的符号数，n78 上是 **14**）｜`=1` = 每符号对照臂｜`=7`/`=2` 是中间臂。白名单只接受与 AUTO 等价的 `=14`",
        "OCUDU_CE_LANE_ORDER": "信道估计的四种车道顺序：`merged`（**默认**，估计器的派发搭车道共享 cb）｜`event`｜`wait`/`host_wait`｜`burst`（旧名 `OCUDU_CE_FUSED_BURST`）。拼错的值打 error 并按 `merged` 跑（代码里那条 warning 的原文就写着 \"using merged\"）。白名单只接受 `=merged`",
        "OCUDU_UL_RX_HALF_SLOT": "**P3-A 诊断（2027-01-02，默认 OFF；已判无效交付臂）**：非空/非 0 把 UHD 接收块从整槽改为半槽；lower PHY 建立半槽相位。实测固定半槽会切开一个符号，`host sample assembly` FAILED、contract NOT MET，且端到端仅约 7µs 收益；整槽默认不变，不能作为交付。",
        # ---- macOS 线程运行稳定性（doc_chinese/macos_thread_priority/，2026-10-01）--------------------------
        "OCUDU_UL_STABILITY_WINDOWS": "**探针（只打印，白名单可带）**：`=K` 把**本次运行**按时间顺序切成 K 个等样本窗口，逐序列打印每个窗口的 median/p95 与**相对整腿值的最大偏离** —— 这就是本线定义的**运行稳定性**（用户 2026-10-01：稳定性 = *同一次运行内*统计量变化不大；**跨腿**差异是环境造成的，本来就会变）。★ 它**不采新数据**：直接重切探针已经保存的样本向量（本就按时间顺序追加），**报告期零热路径成本**；关着（不设或 `=1`）一个字都不打印。反向臂已实测：把实现改成「先排序再切片」，单测的**交替**输入立刻变红（开发文档 10.20）",
        "OCUDU_SCHED_VERBOSE": "**探针（只打印，白名单可带）**：每个 worker 线程创建后**回读**它真正拿到的调度状态，一行 `[sched] thread=… id=… rt_intent=… req=… eff=… run=… posix=…/…`。★ 它回答的是本线开线时的悬案「我们请求的 QoS 到底生效没有」——**第一次跑就给了答案**：请求 `USER_INTERACTIVE` 的线程回读 `eff=UNSPECIFIED`，而**不调用** `pthread_setschedparam` 的非实时线程回读 `eff=USER_INITIATED`（开发文档 10.5）。两把钥匙：`ENABLE_FLOW_PROBES` 编译 + 本变量非 `0`；两者缺一即**一个字都不打印**（默认关）",
        "OCUDU_UL_WATCHDOG": "**探针（只打印，白名单可带；macos_thread_priority 开发文档 10.47 / 规划 D.1）**：一个 **1 ms 唤醒**的看门狗线程，记录**自己的迟到量**（log2 直方图 + max），并在可疑时**采样**：(a) 系统忙闲用 `host_statistics(HOST_CPU_LOAD_INFO)` 的**每毫秒增量**（不是 `load1`——它 60 s 平均、看不见 10 ms 事件）；(b) 本进程每条线程的 `run_state` 与 **CPU 增量**（`thread_extended_info` + `thread_identifier_info`）。★ 它存在的理由：**三种停顿（进程被挂起 / 阻塞在驱动 / CPU 被抢）留下的指纹完全相同**，而**只有第三类**是调度手段能治的；不知道是哪一类，任何杠杆决策都是盲投，P4 的负结果也只能被记录、无法被解释。判读（规划 D.1）：看门狗自己迟到 + 系统空闲 ⇒ **①被挂起**；迟到 + 系统忙 ⇒ **饱和**；准时 + 目标线程 CPU 冻结且 `WAITING/UNINTERRUPTIBLE` ⇒ **②驱动阻塞**；准时 + CPU 冻结且 `RUNNING`（可运行却没被调度）⇒ **③CPU 被抢**；CPU 在涨 ⇒ **活儿本身慢**。两把钥匙：`ENABLE_FLOW_PROBES` 编译 + 本变量非 0；关着只读一次环境变量（不建线程、不读时钟、不打印）。反向臂已实测：注入 20 ms 迟到必须出现在 max 上，丢掉读数会让单测 3 条断言变红（开发文档 10.47）",
        "OCUDU_SCHED_ATTR_QOS": "**实验臂（改 macOS 调度，**不在**白名单，fail-closed）**：把 QoS 类**声明在线程属性上**（`pthread_attr_set_qos_class_np`），让关键线程**从第一条指令**就在目标档上。默认关 = 历史行为。★ 注意它与 `OCUDU_SCHED_POSIX_RT=1` **不能同时用**：只要那个 POSIX 调用还在（现在只剩对照臂才调用），attr 上声明的档**同样会被抹掉**（实测，开发文档 10.5）。默认已经跳过那个调用，所以这一臂现在才有意义 —— 它买的是「起跑那一刻就在 P 核」",
        "OCUDU_UL_THREAD_CPU": "**探针（只打印，白名单可带；macos_thread_priority 开发文档 10.31）**：每条线程在自己的 **slot 变化**处读一次**自己的**累计 CPU，把两次之间的差值记进本线程的 count/sum/max + 一个 log2 直方图（40 桶），关停时每线程打一行 `[ul_thread_cpu] thread=… slots=… mean=… p99.9<=… max=… -> declare computation >= …`。★ 它存在的理由：**P4（Mach 时间约束）要申报「每 period 需要多少 CPU」，唯一诚实的来源就是线程自己每 slot 烧掉多少** —— 而相位事件的 `tcpu=` 在池线程上是**结构性**的 `-`（工作窃取 ⇒ 开窗与关窗不是同一条线程，`attach_cpu_delta` 只认同线程基线），进程口径的 `cpu=` 又是全进程（窗口 1.3–1.8 ms 却记到 4.4–6.9 ms）。两把钥匙：`ENABLE_FLOW_PROBES` 编译 + 本变量非 0；关着只读一次环境变量就返回，**不读时钟、不注册、不打印**（交付腿逐字节不变）；开着每次地标一次 Mach 调用（为此加了窄接口 `this_thread_cpu_ns()`）。反向臂已实测：把「按 slot 变化记一笔」改成「每次调用记一笔」，单测 3 条断言变红（开发文档 10.31(1)）",
        "OCUDU_SCHED_POSIX_RT": "**对照臂（改 macOS 调度，**不在**白名单，fail-closed）**：`=1` = **恢复历史行为**，即对实时意图线程调用 `pthread_setschedparam(SCHED_FIFO,prio)`。★ **不设它才是新默认**（2026-10-01 用户裁决）：实测 Darwin 上线程**要么**由 QoS 管、**要么**是显式调度，那个 POSIX 调用会把刚设好的 QoS 类**静默抹掉且不可恢复**（再设返回 EPERM）；默认跳过它以后，`[sched]` 回读 `eff=USER_INTERACTIVE`（真腿读数见开发文档 10.15 与本次裁决 10.16）。保留这个臂是为了能**在同一个二进制上**做 A/B 推翻默认，而不是靠重新编译",
        # ---- macos_thread_priority：内联形状与预留（2026-10-05，计划文档 11.72–11.100）------------------
        "OCUDU_UL_INLINE_PUSCH": "**交付形状的一部分（2026-10-05 采纳）**：把 PUSCH 链（时间-频率之后的 CE、均衡、解映射）**内联到产出网格的那条线程**上 ⇒ 网格→lane 的派发消失；**解码仍留在池**（实例数 = 配置的 `max_pusch_and_srs_concurrency` ✓，p288 那次把它一起降到 1 的事故已修）。★ 与 `OCUDU_UL_PACED_LANE` **互斥**（两者都要拥有 `pusch_executor` ⇒ 同时给会 `report_fatal_error` ✓，而不是静默取最后一个写入者）。★ 在 **gpu/融合 lane** 下它会把 **Metal 提交+等待一起搬到调用线程**（实测 680 µs 塞 500 µs 时隙 ⇒ rx 线程必然落后 ✗）⇒ 那里它是**诊断臂**、不是交付形状，横幅会明说这一句（计划文档 11.94）",
        "OCUDU_UL_INLINE_DECODE": "**交付形状的一部分（2026-10-05 采纳）**：LLR→CRC 判决之间也无派发 ⇒ **IQ→CRC OK 全在一个线程上**（= 一个预留主体 ✓）。代价：一个 TB 的码块**串行**解码（`pusch_decoder_executor={}` ✓ 有意为之）—— 在 528 B（单码块）TB 上实测无差别 ✓，大 TB 上才有 ✗。与 `OCUDU_UL_INLINE_PUSCH` **独立**（回答不同问题：一个管到 LLR，一个管到 CRC）",
        "OCUDU_UL_HANDOFF_PROBE": "**探针（只打印，白名单可带）**：两个交接点的延迟直方图 —— `rx_to_ul`（网格压给上行执行器）与 `ul_to_lane`（PUSCH lane 派发），关停时打 `[ul_handoff]`（p50/p90/p99/p99.9/max/mean + `over4ms` 计数 + 32×8 µs 直方图）✓。两把钥匙：`ENABLE_FLOW_PROBES` 编译 + 本变量非 0；关着只读一次环境变量（一个可预测分支 ✓）。★ 它是把「合并 rx+UL 把交接从 9 µs 变成 1 µs」量出来的那件仪器（计划文档 11.6x）",
        "OCUDU_UL_LANE_GRID": "**节拍记账 + 探针（只记录与打印，白名单可带）**：武装 lane 的时隙网格，关停时打 `[lane_grid]`（armed/re-armed/clamped/**late**/unarmed ✓ + **FRONTIER 交付滞后**分布 + 相对最好偏移的**绝对滞后**及其 32 个 1 s 窗口最小值 —— 后者是**棘轮探测器** ✓）。★ 它**本身不改变调度**：消费它的是 `OCUDU_UL_PACED_LANE`/`OCUDU_UL_PACED_COMMIT` 那条臂（默认关 ✓）⇒ 验收腿带着它无害（`run_leg.sh` 的标准 KNOBS 一直带 ✓）。★ 读法：`late` 是「网格时刻已经过去」的跳数 = 该臂的判词 ✓",
        "OCUDU_UL_SLOT_GRID": "**探针（只记录与打印，白名单可带）**：每时隙记一次地标（CE / COMMIT）并打印 `[ul_slot_grid]`（拟合周期 + 残差的 p50/p95/p99/max + 前后半均值漂移 ✓）—— 用来把「抖动」与「漂移」分开 ✓。★ 它是白名单的一次**漏登记**（不是判断）：`fly_leg.sh` 的标准 KNOBS 每条腿都带它，而两条闸门都没列，于是**交付腿自己会被判 FAIL** ✗ —— 2026-10-05 在 p297 上跑闸门时发现并补上 ✓（教训：动过闸门就要拿一条已知好腿回测 ✓）",
        "OCUDU_UL_LANE_GRID_GAIN_SHIFT": "**修饰符**（只在 lane grid 开着时有意义）：网格对到达的增益，默认 `1/65536` 是**设计而非调参** —— 网格必须是到达的**时钟**、不是它的跟随器，否则 `late` 与滞后读数会被它自己吸收掉 ✗（1/64 时 100 µs 的滞后偏移只让网格动 1.5 µs）",
        "OCUDU_UL_RX_POLL_WAIT": "**改行为（不在白名单，fail-closed）**：接收侧的等待策略（轮询 vs 阻塞）。不设 = 交付形态 ✓；只在 Apple 上编进调用点 ✓",
        "OCUDU_PHY_BLOCKING_WAIT": "**改行为（不在白名单，fail-closed）**：四个 lower-PHY worker 的等待策略 —— 不设 = lockfree 队列 + 10/50 µs 轮询（交付默认 ✓）；`=1` = locking 队列 + 条件变量唤醒（**零轮询**，代价是每次唤醒一次系统调用）。启动横幅打印 `Lower PHY worker wait: …`，所以腿自己能证明它拿到的是哪一支 ✓",
        "OCUDU_UL_LANE_CONCURRENCY": "**实验臂（不在白名单）**：覆盖 lane 的并发度（`max_pusch_and_srs_concurrency`）。`=1` = 把 lane **串行化**，用来把「只有一个 worker」与「跑在网格上」这两件事分开 ✓（第一轮带宽扫描把两者混在一起了）",
        "OCUDU_UL_PACED_LANE": "**实验臂（不在白名单）**：把 PUSCH lane 放到它自己的**网格节拍线程**（`pusch_lane`，lead/band 见启动打印 ✓）上。与 `OCUDU_UL_INLINE_PUSCH` **互斥** ✓。配套声明：`OCUDU_SCHED_TIME_CONSTRAINT=pusch_lane=<period>/<computation>/<constraint>`（周期取**实测的 UL 时隙周期**，别假设 ✓）",
        "OCUDU_UL_PACED_COMMIT": "**实验臂（不在白名单）**：把 lane 的**提交**交给网格节拍线程（`lane_commit`）⇒ 提交**时刻**周期化，而 hop 不必在该线程上 ✓（提交只有一行 `[cb commit]`，实测 14–47 µs ✓）",
        "OCUDU_UL_PACED_LEAD_US": "**修饰符**（只在 paced lane/commit 开着时有意义）：节拍线程的 lead（µs）✓",
        "OCUDU_UL_PACED_WAIT_US": "**修饰符**（只在 paced lane/commit 开着时有意义）：节拍线程的等待/band（µs）✓",
        "OCUDU_SCHED_TIME_CONSTRAINT": "**已采纳为交付形状的一部分（2026-10-05），但只接受一个值**：`lower_phy_rx#0=1000/300/500` ✓（与上面两个 INLINE 开关一起构成 UL 延迟的交付形状；该线程实测 duty 16.4–17.7 %，声明 30 % ⇒ 1.7 倍余量 ✓）。语法：不设/`0` = **关**（默认，逐字节不变）｜`1`/`default` = **把 2026-09-01 那一臂原样复现**（每个实时意图 worker 拿到同一个 `1 ms/1 ms/1 ms`，含其作用域）✗ 不许｜`NAME=P/C/K[;NAME=…]` = **逐线程**微秒值，`NAME=*` 匹配所有 worker（**同名精确匹配优先于 `*`**，与书写顺序无关）。畸形请求**一律拒绝且不施用**：`constraint<computation` 是唯一被实测有害的形状（p50 793 µs / max 7.3 ms），`period<constraint` 自相矛盾。★ **代价是必然的：施加它就等于删掉该线程的 QoS 档**（Darwin 上两者双向互斥且不可逆，实测开发文档 10.29）—— 对 rx 线程这笔交易划算 ✓，对池线程**不划算** ✗（见下）。★ **三对独立配对的判决**（计划文档 11.91/11.95/11.96）：rx 线程声明使 **max −8…−24 %**、跨腿 max 离散度 **204 → 10 µs** ✓、最坏线程 CPU 窗口与 watchdog late max **减半** ✓，而 median/p95/p99 与运行内稳定性（最差窗口 1.2–1.4 %）都在噪声内 ✓；**池线程声明一律拒绝** ✗ —— cpu+inline 下池不在 UL 链上（声明只换来 DL 低尾劣化 **2.9 倍**：`below1ms/1k` 7.07 → 20.52、p1 1005 → 975 µs，UL 侧零收益 ✓）；gpu 下池=lane，但它**阻塞在 GPU 等待上，预留对它无效**（UL 侧仍零收益）而 DL 代价照旧 ✗。施加时每个被选中的线程打一行 `[sched_tc]`，且 `[sched]` 行多一个 `tc=` 字段（`tc=none` / `tc=1000/300/500us(duty=30%)` ✓）；`ps -M` 里这些线程读作 `PRI 97R` ⇒ 两套独立读数可互证 ✓",

    }
    for knob, note in curated_new.items():
        rows = hits.get(knob, [])
        site = f"{rows[0][0]}:{rows[0][1]}" if rows else "—"
        dflt = default_of(rows, knob) if rows else "?"
        print(f"| `{knob}` | {dflt} | `{site}` | {leg_counts.get(knob, 0)} | {note} |")
    print()
    print("> ⚠ **验收腿的旋钮白名单**（`milestone_audit.sh` 的 `kNOB_ANY`/`kNOB_EQ` 与 `leg_gate.sh` 的 `KNOB_ANY`/`KNOB_EQ` **就是它**，两边逐字一致）。")
    print("> **任意值**（探针）：`OCUDU_METAL_GPU_TIME`、`OCUDU_UL_PHASE_SEGMENTS`、`OCUDU_UL_SLOT_TRACE`、"
          "`OCUDU_UL_TIMING_EVENTS`（2026-10-01 加入：只**打印**最慢的接收等待 / 迟到交接及其宿主墙钟与进程 CPU 增量，"
          "不改变任何交付决定；关着不读时钟、不打印，开着最多存 64 条事件 —— 见开发文档 6.240/6.241）、"
          "`OCUDU_SCHED_VERBOSE`（2026-10-01 加入：每个 worker 线程**回读一次**自己的 QoS/POSIX 档并打一行，"
          "只打印、不改调度；默认关时一个字都不打印 —— 见 `doc_chinese/macos_thread_priority/` 开发文档 10.5）、"
          "`OCUDU_UL_THREAD_CPU`（2026-10-01 加入：**每线程每 slot CPU 记账**，关停时每线程打一行；"
          "P4 的 `computation` 只能从这个读数来，因为相位事件的 `tcpu=` 在池线程上是结构性的 `-`。"
          "关着不读时钟、不注册、不打印 —— 见该目录开发文档 10.31）、"
          "`OCUDU_UL_HANDOFF_PROBE`（2026-10-05 加入：两个交接点的延迟直方图 + `over4ms` 计数，只打印；"
          "关着只读一次环境变量 —— 计划文档 11.6x）、"
          "`OCUDU_UL_LANE_GRID`（2026-10-05 加入：节拍记账与 `[lane_grid]` 报告（含棘轮探测器），"
          "**本身不改调度** —— 消费它的是默认关的 paced-lane/commit 臂 —— `run_leg.sh` 的标准 KNOBS 一直带着它；"
          "计划文档 11.8x）、"
          "`OCUDU_UL_SLOT_GRID`（2026-10-05 加入，**补的是一次漏登记而不是一次判断**：`fly_leg.sh` 的标准 KNOBS "
          "每条腿都带它，两条闸门却都没列，于是**交付腿自己会被判 FAIL** ✗ —— 在 p297 上跑闸门时发现 ✓）。")
    print("> **视为「等于交付默认」**：`OCUDU_DFT_BATCH_SYMBOLS=14`、`OCUDU_DFT_OPEN_BLOCK=1`、`OCUDU_DFT_RELEASE_BLOCK=1`、`OCUDU_CE_LANE_ORDER=merged`、"
          "`OCUDU_DFT_BACKEND=vdsp`（2026-10-01 加入：Apple 上这就是不设它时的值）；"
          "**`OCUDU_UL_INLINE_PUSCH=1`、`OCUDU_UL_INLINE_DECODE=1`、`OCUDU_SCHED_TIME_CONSTRAINT=lower_phy_rx#0=1000/300/500`**"
          "（2026-10-05 加入：这三个一起**就是** UL 延迟的交付形状 —— IQ→CRC OK 全在一个线程上、该线程拿 30 % duty 的预留。"
          "三对独立配对实测：max −8…−24 % 且跨腿离散度 204 → 10 µs，median/p95/p99 与运行内稳定性在噪声内 ✓ —— 计划文档 11.99）。"
          "其余一律判 FAIL（**fail-closed**）。")
    print("> ⚠ **`OCUDU_SCHED_TIME_CONSTRAINT` 只接受上面那一个值** ✗：`=1`/`=default`（2026-09-01 那一臂）**不许**；"
          "**任何池线程**（`main_pool#*`）的声明也**不许** —— cpu+inline 下池不在 UL 链上（声明只换来 DL 低尾劣化 2.9 倍、"
          "UL 侧零收益），gpu 下池=lane 但阻塞在 GPU 等待上、预留无效而 DL 代价照旧（计划文档 11.95/11.96）。"
          "`OCUDU_PHY_BLOCKING_WAIT`、`OCUDU_UL_RX_POLL_WAIT` 同属**改行为**的旋钮：不在白名单，默认（不设）才是交付形态。")

    print("> `OCUDU_SCHED_POSIX_RT`（改 macOS 调度）与 `OCUDU_SCHED_ATTR_QOS` 同样**故意不**在白名单里（臂，fail-closed）；"
          "`OCUDU_DFT_BACKEND=generic` **故意不**在白名单里：那是一条 A/B **臂**——臂可以满足其余所有判据（p84 就是这样），闸门拦的就是它。")
    print("> 6.215 起交付车道的网格由 **host** 写，所以 `OCUDU_DFT_BATCH_SYMBOLS`/`OCUDU_DFT_OPEN_BLOCK`/`OCUDU_DFT_RELEASE_BLOCK` 对交付腿是 **MOOT**（那个引擎根本不在路上）；**最有力的交付腿是一个旋钮都不设**，白名单只是给「已经设了」的腿留出等于默认的写法。")
    print()

    # ---- the generated part ---------------------------------------------------------------------------
    print("## 3. 全部旋钮（自动生成）")
    print()
    print("| 旋钮 | 默认 | 范围 | 首次读取点 | 站点 | 模块 | 腿登记行 | 记录提及(次/文件) | 腿上出现过的值 |")
    print("|---|---|---|---|---|---|---|---|---|")
    for knob in sorted(hits):
        path, lineno, window = hits[knob][0]
        dflt = default_of(hits[knob], knob)
        n = len(hits[knob])
        vals = ",".join(sorted(leg_values.get(knob, []))[:6]) or "—"
        print(f"| `{knob}` | {dflt} | {scope_of(path)} | `{path}:{lineno}` | {n} | `{module_of(path)}` | {leg_counts.get(knob, 0)} | {doc_counts.get(knob, 0)}/{doc_files.get(knob, 0)} | {vals} |")
    print()
    never = sorted(k for k in hits if not leg_counts.get(k) and not doc_counts.get(k))
    never_delivery = [k for k in never if scope_of(hits[k][0][0]) != "test"]
    never_test = [k for k in never if scope_of(hits[k][0][0]) == "test"]
    if leg_logs == 0:
        print(f"### 3.1 没有腿登记行、也没有记录提及：{len(never)} 个（本次无 leg 日志，不能据此判退役）")
    else:
        print(f"### 3.1 既没有腿登记行、也从未在记录里出现过：{len(never)} 个")
    print()
    print(f"* **离线/测试臂 {len(never_test)} 个**（首个读取点在 `test/`）——它们本来就不上空口，没有腿、没有记录是**正常**的：")
    print()
    print("```")
    for k in never_test:
        print(k)
    print("```")
    print()
    if leg_logs == 0:
        print(f"* ★ **落在交付代码里的 {len(never_delivery)} 个 = 本次无日志、也未被记录提及（可能是新仪器，不能判退役；读注释/历史提交）**：")
    else:
        print(f"* ★ **落在交付代码里的 {len(never_delivery)} 个 = 真正的退役候选**（源码里分不出「新仪器」与「已死」，要读注释再决定）：")
    print()
    print("```")
    for k in never_delivery:
        print(k)
    print("```")


if __name__ == "__main__":
    sys.exit(main())
