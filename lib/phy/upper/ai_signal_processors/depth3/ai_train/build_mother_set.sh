#!/usr/bin/env bash

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

# Build one leg's FULL mother set: every decodable transport block, split by where it came from.
#
# WHY THIS IS NOT queue_build_datasets.sh. That script is the sampling pipeline: it runs select_by_bin.py to
# take a quota per (modulation x width x SNR) bin, 2500 first-transmission and 250 recovered, because a small
# experiment wants a balanced library rather than a faithful one. A mother set wants everything, so this script
# calls build_depth3_dataset.py directly and never touches the sampler.
#
# That distinction is not cosmetic. The queue's own header records that an "unlimited" build once silently
# reused the sampled build's ledger, because the two environment variables were written as plain assignments
# that ran before their default expansion -- and it cost hours, because neither produced an error. The safe
# way to build everything is to not invoke the quota machinery at all.
#
# WHAT IT PRODUCES. One npz per (modulation, source), named <leg>_<MOD>_<self|harq>.npz, matching the w2 set:
#   self  the reception whose first redundancy version decoded on its own
#   harq  one whose first version failed and a later version of the same process recovered
#
# THE MODULATIONS ARE READ FROM THE DATA, not from the leg's name. A leg's grant fixes one modulation, but the
# same slot can carry other traffic at a lower rate -- a w2 leg granted 256-QAM produced captures at 64-QAM,
# 16-QAM and QPSK as well. The census below is what decides how many datasets there are.
#
# Usage: build_mother_set.sh <leg> [<leg> ...]
#   TRAIN (default ~/work/ai_phy_train) holds tb_<leg>/ (the dump), <leg>/ (the captures) and the output.
#   GAP_SLOTS (default 200) is passed to the backfill tool; see the note there before lowering it.
set -u

# ONE BLAS THREAD PER BUILD PROCESS. numpy's OpenBLAS sizes its pool from nproc, so on an eight-core host each
# builder opened eight threads: four pairs meant thirty-two threads on eight cores, load average 24, and every
# process ran at a fraction of a core (measured on 126, 2026-11-30). The arithmetic here is small arrays, where
# those threads cost context switches rather than save time; the parallelism that pays is one process per core.
# Callers that know better can still override: the variables are only defaulted, not forced.
export OMP_NUM_THREADS=${OMP_NUM_THREADS:-1}
export OPENBLAS_NUM_THREADS=${OPENBLAS_NUM_THREADS:-1}
export MKL_NUM_THREADS=${MKL_NUM_THREADS:-1}
export NUMEXPR_NUM_THREADS=${NUMEXPR_NUM_THREADS:-1}

TRAIN=${TRAIN:-$HOME/work/ai_phy_train}
OUT=${OUT:-$TRAIN/datasets_full_s2}
# WHERE THE INPUTS ACTUALLY LIVE. The dumps and the captures need not sit under $TRAIN, and on a machine that
# only builds from a corpus drive they do not: the dump goes wherever dump_tb.sh put it and the captures stay
# on the drive. Both default to the $TRAIN layout so the common case needs no arguments.
DUMP_ROOT=${DUMP_ROOT:-$TRAIN}
CORPUS_ROOT=${CORPUS_ROOT:-$TRAIN}
# The backfill tool orders receptions by frame*20 + slot, but `slot` is a system-slot counter wrapping at
# 20480, so a threshold measured in "slots" is not measured in slots and short gaps cut real chains. The
# documented rule has no gap guard at all, so this is made wide enough to be inert rather than tuned.
GAP_SLOTS=${GAP_SLOTS:-200}
MODS=${MODS:-"QPSK 16QAM 64QAM 256QAM"}
# HOW MANY (MODULATION, SOURCE) BUILDS RUN AT ONCE. The pairs are independent -- each writes its own
# npz -- and every child is one BLAS thread, so this is process-level parallelism: it changes wall
# time, not content, and a leg's total sample memory is the same as when the pairs run serially.
# Default 1 keeps the historical behaviour. A child's exit status is folded into `status`, so a
# pair that dies in the background cannot make the leg look successful.
JOBS=${JOBS:-1}
case "$JOBS" in ''|*[!0-9]*|0) JOBS=1 ;; esac
# REQUIRE_ITERATIONS (default 0) drops the samples whose LDPC iteration count the chain never recorded,
# so every sample in the mother set carries a real difficulty value instead of -1 ("unknown"). A harq
# sample hits this when its label came from the air chain's live dump, the offline chain replay did not
# decode at the current cap, and the capture predates the dd_meta iteration columns: the grid and the
# label are complete, only the measurement is missing. The drawer weights on the number, so leaving -1
# in would make an unmeasured sample look easy. Set to 1 when the mother set feeds difficulty-weighted
# draws (the normal case for the training library).
REQUIRE_ITERATIONS=${REQUIRE_ITERATIONS:-0}
ITER_FLAG=""
[ "$REQUIRE_ITERATIONS" = "1" ] && ITER_FLAG="--require-iterations"
# CHUNK (default 0 = off) caps how many samples one build process assembles. A pair with more
# candidates than this is built as contiguous slices and then stream-merged, because a 100k-sample
# leg peaks at ~25 GB in one process. Contiguous slices concatenated in order reproduce the
# unchunked sample order exactly; the merge streams members, so it does not need the parts and the
# result in memory together. A failed part fails the leg: the merge is skipped, never three quarters.
CHUNK=${CHUNK:-0}
case "$CHUNK" in ''|*[!0-9]*) CHUNK=0 ;; esac
TOOLS=$(cd "$(dirname "$0")" && pwd)
PY=${PY:-$TRAIN/.venv/bin/python}

# build_depth3_dataset.py refuses to import unless it can find a repository root, which it identifies by a
# directory holding both build/ and lib/. A training tree has lib/ only, so give it the empty build/ it looks
# for. Nothing reads it.
[ -d "$TRAIN/build" ] || mkdir -p "$TRAIN/build"
[ -d "$OUT" ] || mkdir -p "$OUT"

status=0

for LEG in "$@"; do
  DUMP="$DUMP_ROOT/tb_$LEG"
  CAP="$CORPUS_ROOT/$LEG"
  echo "=== $LEG  $(date +%H:%M:%S)"

  if [ ! -f "$DUMP/index.csv" ]; then
    echo "  SKIP: no $DUMP/index.csv (the leg has not been dumped)" >&2
    status=1
    continue
  fi
  if [ ! -d "$CAP" ]; then
    echo "  SKIP: no capture directory $CAP" >&2
    status=1
    continue
  fi

  # 1. Mark every unit with where its transport block came from. Writes index_self.csv,
  #    index_harq_only.csv (whose rows carry crc=OK already, which is what the builder wants) and a combined
  #    index_harq.csv carrying the label as a column.
  echo "  marking sources (gap guard inert at $GAP_SLOTS)"
  # --leg is a PATH, not a name: the tool reads each PDU sidecar as os.path.join(args.leg, name + ".txt"),
  # so a bare leg name resolves against the working directory and silently labels nothing when that is not
  # the corpus root. Pass the capture directory itself.
  # THE DUMP ALREADY DID THIS. dump_tb.sh runs the same harq_backfill.py before it writes finished=, so on
  # any dump the watcher accepts, the three partition files are already there and correct. Re-running walks
  # every PDU sidecar in the capture directory -- the slowest step of a build -- to rewrite identical files.
  # Reuse them when they are present, non-empty and newer than index.csv; otherwise run the tool, which is
  # what older dumps (predating the backfill) and any dump whose files are missing need.
  # A row-sum check is not usable: the three partitions do not add up to index.csv's rows, because units with
  # no .bin are dropped (1110a: 48 412 labelled of 50 000). finished= is the guarantee instead -- the dump
  # only writes it after its own backfill returned.
  if [ -s "$DUMP/index_self.csv" ] && [ -s "$DUMP/index_harq_only.csv" ] && [ -s "$DUMP/index_ko.csv" ] \
     && [ "$DUMP/index_self.csv" -nt "$DUMP/index.csv" ] && [ "$DUMP/index_harq_only.csv" -nt "$DUMP/index.csv" ] \
     && [ "$DUMP/index_ko.csv" -nt "$DUMP/index.csv" ]; then
    echo "    reusing the dump's labels (index_self/harq_only/ko present and newer than index.csv)"
  else
    "$PY" "$TOOLS/harq_backfill.py" --leg "$CAP" --index "$DUMP/index.csv" \
        --live-tb "$CAP/tb_live" --out "$DUMP" --max-gap-slots "$GAP_SLOTS" 2>&1 | sed 's/^/    /'
  fi
  for f in index_self.csv index_harq_only.csv; do
    [ -f "$DUMP/$f" ] || { echo "  SKIP: backfill did not write $DUMP/$f" >&2; status=1; continue 2; }
  done

  # 2. Which modulations are actually present. Read from every capture header, because the leg name says what
  #    the grant carries and not what the slot contains.
  # One pass over the headers rather than one pass per candidate modulation: a leg runs to six figures of
  # capture files, and globbing them onto a command line overflows it.
  census=$(grep -rh --include='cap_*.txt' --exclude='*_ce.txt' '^modulation=' "$CAP" 2>/dev/null | sort | uniq -c)
  echo "  modulations present:"
  printf '%s\n' "$census" | sed 's/^/    /'
  present=""
  for M in $MODS; do
    # shellcheck disable=SC2086
    n=$(printf '%s\n' "$census" | awk -v m="modulation=$M" '$2 == m {print $1}')
    [ "${n:-0}" -gt 0 ] && present="$present $M"
  done
  if [ -z "$present" ]; then
    echo "  SKIP: no capture reported a known modulation" >&2
    status=1
    continue
  fi

  # 2b. THE PROVENANCE GATE. A harq row's block must trace to a CRC-OK decode (the member's own, the chain replay's
  #     decoded hop, or a live block of the same transport block), and its size must agree with the index tbs. The
  #     labelling step enforces the first rule, but a dump labelled by an older tree -- or by a path this gate does
  #     not know about -- can still carry a foreign block, and a build trusts what it is handed. Refuse the leg
  #     instead of writing samples whose ground truth is wrong.
  if [ -x "$TOOLS/check_provenance.py" ] || [ -f "$TOOLS/check_provenance.py" ]; then
    # ALLOW_UNPROVEN_DROP=1 rebuilds an OLD dump instead of refusing it: the rows whose block cannot be traced to a CRC-OK
    # decode are dropped (originals kept as *.pre_gate) and the rest is built. Off by default -- a new dump should never
    # need it, and a silent drop would hide a labelling defect that has to be fixed at the source.
    if [ "${ALLOW_UNPROVEN_DROP:-0}" = "1" ]; then
      "$PY" "$TOOLS/check_provenance.py" --dump "$DUMP" --live-tb "$CAP/tb_live" --drop-unproven || {
        echo "  FAILED: provenance gate could not filter this leg's labels" >&2; status=1; continue; }
    elif ! "$PY" "$TOOLS/check_provenance.py" --dump "$DUMP" --live-tb "$CAP/tb_live" --quiet; then
      echo "  FAILED: provenance gate rejected this leg's harq labels" >&2
      status=1
      continue
    fi
  fi

  # 3. One build per (modulation, source). No selection step: this is the mother set. Up to
  #    $JOBS pairs run at once; each child keeps one BLAS thread and writes a different npz, so
  #    this is wall-clock parallelism between processes, not inside one. A child's exit code is
  #    recorded and folded into $status below.
  job_dir=$(mktemp -d "${TMPDIR:-/tmp}/motherset.XXXXXX") || exit 1
  job_n=0
  pair_names=()
  pair_k=()
  for M in $present; do
    for POP in self harq; do
      UNITS="$DUMP/index_self.csv"
      [ "$POP" = "harq" ] && UNITS="$DUMP/index_harq_only.csv"
      NAME="${LEG}_${M}_${POP}"
      k=1
      # A PAIR WITH NO ROWS MUST NOT BE LAUNCHED. build_depth3_dataset exits non-zero when it assembles nothing
      # ("no samples produced"), and an empty SELF pair is counted as a real failure, so one modulation that only
      # ever appears in the harq population marked the whole leg failed -- its npz and manifest were written and its
      # audit was clean, but the driver skipped the archive step. Measured 2026-12-09 on 21_ping_1208k/1208l and
      # 25_ping_1209b: each built fine except an empty 64QAM_self pair. Counting first also keeps the count the
      # chunking needs, so the --count-only pass is not extra work.
      count=$("$PY" "$TOOLS/build_depth3_dataset.py" --units "$UNITS" --tb "$DUMP/tb" \
              --corpus "$CAP" --out "$OUT" --name "$NAME" --source real --modulation "$M" \
              --min-prb 1 --max-units 0 ${ITER_FLAG} --count-only 2>/dev/null | tail -1)
      case "$count" in
        ''|*[!0-9]*)
          echo "  FAILED: could not count candidates for $NAME" >&2
          status=1
          continue
          ;;
      esac
      if [ "$count" -eq 0 ]; then
        echo "  skipping $NAME: no candidate rows"
        continue
      fi
      if [ "$CHUNK" -gt 0 ] && [ "$count" -gt "$CHUNK" ]; then
        k=$(( (count + CHUNK - 1) / CHUNK ))
      fi
      pair_idx=${#pair_names[@]}
      pair_names[$pair_idx]="$NAME"
      pair_k[$pair_idx]="$k"
      for ci in $(seq 0 $((k - 1))); do
        if [ "$k" -gt 1 ]; then PARTNAME="${NAME}_part${ci}"; else PARTNAME="$NAME"; fi
        job_n=$((job_n + 1))
        echo "  building $PARTNAME"
        printf '%s\n' "$POP" > "$job_dir/$job_n.pop"
        printf '%s\n' "$PARTNAME" > "$job_dir/$job_n.name"
        printf '%s\n' "$pair_idx" > "$job_dir/$job_n.pair"
        (
          set -o pipefail
          "$PY" "$TOOLS/build_depth3_dataset.py" --units "$UNITS" --tb "$DUMP/tb" --corpus "$CAP" \
              --out "$OUT" --name "$PARTNAME" --source real --modulation "$M" --min-prb 1 --max-units 0 \
              ${ITER_FLAG} --chunk-index "$ci" --chunk-count "$k" ${GATE_LOG:+--gate-log "$GATE_LOG"} \
              ${KEEP_GATED:+--keep-gated} 2>&1 \
              | tee "$job_dir/$job_n.log" | sed 's/^/    /'
          echo $? > "$job_dir/$job_n.rc"
        ) &
        # Poll the job table instead of `wait -n`: bash 3.2 (macOS) has no `wait -n`, and this
        # form is correct there too. The children are reaped by the `wait` below.
        while [ "$(jobs -rp | wc -l)" -ge "$JOBS" ]; do
          sleep 1
        done
      done
    done
  done
  wait
  for rc_file in "$job_dir"/*.rc; do
    [ -e "$rc_file" ] || continue
    n=${rc_file##*/}; n=${n%.rc}
    rc=$(cat "$rc_file")
    pair=$(cat "$job_dir/$n.pair")
    if [ "$rc" -eq 0 ]; then continue; fi
    # An empty harq population is not a failure: when a modulation has no recoveries there is no
    # retransmission to label, and build_depth3_dataset exits non-zero with this exact message.
    # A non-empty harq pair, or any self pair, that exits non-zero is a real failure.
    if [ "$(cat "$job_dir/$n.pop")" = "harq" ] && grep -q 'no samples produced' "$job_dir/$n.log"; then
      continue
    fi
    echo "  FAILED: $(cat "$job_dir/$n.name") exited $rc" >&2
    status=1
    : > "$job_dir/pair_$pair.failed"
  done
  # Merge only pairs whose every part succeeded; a partial pair is deleted, not merged.
  for pair_idx in "${!pair_names[@]}"; do
    k=${pair_k[$pair_idx]}
    [ "$k" -gt 1 ] || continue
    NAME=${pair_names[$pair_idx]}
    parts=()
    for ci in $(seq 0 $((k - 1))); do parts+=("$OUT/${NAME}_part${ci}.npz"); done
    if [ -e "$job_dir/pair_$pair_idx.failed" ]; then
      echo "  FAILED: $NAME has a failed chunk; not merging" >&2
      rm -f "${parts[@]}"
      continue
    fi
    for part in "${parts[@]}"; do
      if [ ! -f "$part" ]; then
        echo "  FAILED: $NAME is missing $part; not merging" >&2
        status=1
        rm -f "${parts[@]}"
        continue 2
      fi
    done
    if "$PY" "$TOOLS/merge_depth3_parts.py" --out "$OUT/$NAME.npz" "${parts[@]}"; then
      rm -f "${parts[@]}"
    else
      echo "  FAILED: merging $NAME failed" >&2
      status=1
    fi
  done
  rm -rf -- "$job_dir"

  # 5. THE PER-LEG MANIFEST: one row per (modulation, population) with samples built, index rows and
  #    how many were rejected. It is what makes a SHORT build visible -- the audit checks the samples
  #    that exist, not the ones that should exist -- and the binning downstream needs it. It has to run
  #    while the captures are still on disk, because `index.csv` does not carry the modulation: it is in
  #    each PDU sidecar. A failure here is loud but not fatal: the npz are the product, and rerunning
  #    this script recreates the manifest.
  if [ -d "$CAP" ]; then
    echo "=== manifest"
    manifest_log=$(mktemp "${TMPDIR:-/tmp}/motherset-manifest.XXXXXX")
    if "$PY" "$TOOLS/write_manifest.py" --out "$OUT" --dump "$DUMP" --corpus "$CORPUS_ROOT" --leg "$LEG" \
         > "$manifest_log" 2>&1; then
      tail -12 "$manifest_log" | sed 's/^/  /'
    else
      echo "  FAILED: could not write the manifest for $LEG (see below)" >&2
      tail -5 "$manifest_log" | sed 's/^/    /' >&2
    fi
    rm -f "$manifest_log"
  else
    echo "  no $CAP: skipped the manifest (the modulation comes from the capture sidecars)" >&2
  fi
done

# 4. Audit this leg's datasets. The checker reports sample counts, shapes, bit balance and SNR, and
#    "findings: none" is what a good build looks like. Only THIS leg's files are audited: auditing
#    the whole output directory after every leg re-reads every earlier dataset, and the cost grows
#    with the square of the corpus (measured 2026-11-02: 19 GB of output already made each leg's
#    audit minutes long, and it only gets worse). Every dataset is still audited exactly once, by
#    the leg that produced it, and the whole directory is audited again at the end.
echo "=== audit"
audit_dir=$(mktemp -d "${TMPDIR:-/tmp}/motherset-audit.XXXXXX")
ln -s "$OUT"/${LEG}_*.npz "$audit_dir"/ 2>/dev/null || true
"$PY" "$TOOLS/check_depth3_dataset.py" --dir "$audit_dir" 2>&1 | tail -20 | sed 's/^/  /'
rm -rf -- "$audit_dir"

exit $status
