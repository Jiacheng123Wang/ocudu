#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

"""Drop rows from an s2w2-style dataset directory, in place.

WHY. A dataset row whose SNR sidecar is missing must be removed, not trained on: one NaN reached
--snr-weight and made a whole run NaN from epoch 1 (memo section 13, 2026-12-06).  This tool deletes
rows from every per-sample array (H/X through a memmap, so the 4-43 GB arrays never hold two full
copies), keeps selection.csv in step, and reduces manifest.json.  It is resumable: arrays already at
N-k are skipped.

Every per-sample array (first axis == N) loses the given indices; selection.csv loses the same
rows (it is written in dataset order); manifest.json's counts are reduced. H.npy is copied in
chunks through a memmap so the 4-19 GB array never has two full copies in RAM.
"""
import csv
import json
import os
import sys

import numpy as np

CHUNK = 2048


def main(dataset, drop):
    drop = sorted(set(drop))
    units = np.load(os.path.join(dataset, "units.npy"), allow_pickle=True)
    n = len(units)
    k = len(drop)
    print(f"{dataset}: N={n} drop={drop} units={[str(units[i]) for i in drop]}")
    assert all(0 <= i < n for i in drop)

    for leftover in [f for f in os.listdir(dataset) if ".drop_tmp" in f]:
        os.remove(os.path.join(dataset, leftover))
    for fname in sorted(os.listdir(dataset)):
        if ".drop_tmp" in fname or not fname.endswith(".npy"):
            continue
        path = os.path.join(dataset, fname)
        try:
            arr = np.load(path, mmap_mode="r")
        except ValueError:
            # object arrays (units.npy) cannot be memory-mapped
            arr = np.load(path, allow_pickle=True)
        if arr.shape[:1] == (n - k,):
            print(f"  skip {fname}: already dropped ({arr.shape})")
            continue
        if arr.shape[:1] != (n,):
            print(f"  skip {fname}: shape {arr.shape} (not per-sample)")
            continue
        keep = np.ones(n, dtype=bool)
        keep[drop] = False
        new_n = n - len(drop)
        tmp = path + ".drop_tmp.npy"
        if arr.nbytes > 2_000_000_000:
            out = np.lib.format.open_memmap(tmp, mode="w+", dtype=arr.dtype, shape=(new_n,) + arr.shape[1:])
            written = 0
            for start in range(0, n, CHUNK):
                block = np.asarray(arr[start:start + CHUNK])
                mask = keep[start:start + CHUNK]
                out[written:written + int(mask.sum())] = block[mask]
                written += int(mask.sum())
            out.flush()
            del out
        else:
            data = np.asarray(arr)
            np.save(tmp, data[keep])
        os.replace(tmp, path)
        print(f"  rewrote {fname}: {arr.shape} -> ({new_n},)+{arr.shape[1:]}")

    # selection.csv, same order as the arrays
    sel = os.path.join(dataset, "selection.csv")
    if os.path.exists(sel):
        rows = list(csv.reader(open(sel)))
        header, body = rows[0], rows[1:]
        if len(body) == n - k:
            print(f"  skip selection.csv: already dropped ({len(body)} rows)")
        else:
            assert len(body) == n, (len(body), n)
            kept = [r for i, r in enumerate(body) if i not in set(drop)]
            with open(sel + ".drop_tmp", "w", newline="") as fh:
                w = csv.writer(fh)
                w.writerow(header)
                w.writerows(kept)
            os.replace(sel + ".drop_tmp", sel)
            print(f"  rewrote selection.csv: {len(body)} -> {len(kept)}")

    man = os.path.join(dataset, "manifest.json")
    if os.path.exists(man):
        m = json.load(open(man))
        for key in ("selected", "target_total"):
            if key in m:
                m[key] = int(m[key]) - len(drop)
        json.dump(m, open(man + ".drop_tmp", "w"), indent=1)
        os.replace(man + ".drop_tmp", man)
        print(f"  updated manifest.json: {m}")

    # verify
    units2 = np.load(os.path.join(dataset, "units.npy"), allow_pickle=True)
    snr = np.load(os.path.join(dataset, "snr_nominal.npy"))
    print(f"  verify: N={len(units2)} non-finite snr={int((~np.isfinite(snr)).sum())}")


if __name__ == "__main__":
    main(sys.argv[1], [int(x) for x in sys.argv[2:]])
