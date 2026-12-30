#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

"""Build C's mixed dataset: w2v3c narrow-256QAM (59 297, 1121) + the v1 narrow-256QAM (199 998, old legs)."""
import json, os
import numpy as np

HOME = os.path.expanduser("~")
W = os.path.join(HOME, "work/ai_phy_train/data/datasets_train_w2v3c")
V = os.path.join(HOME, "work/ai_phy_train/data/datasets_narrow_256QAM")
O = os.path.join(HOME, "work/ai_phy_train/data/datasets_narrow_256QAM_mix")
ARRAYS = ["X", "H", "bits", "tb_bits", "nof_bits", "nof_tb_bits", "alloc_first_prb", "alloc_nof_prb",
          "dmrs_bitmap", "qm", "sigma2_over_r2", "snr_nominal", "rnti", "n_id", "rv",
          "uci_nof_harq_ack", "uci_ack_re", "uci_ack_rvd_re", "uci_csi1_re"]

qm = np.load(os.path.join(W, "qm.npy")); prb = np.load(os.path.join(W, "alloc_nof_prb.npy"))
idx = np.where((qm == 8) & (prb > 0) & (prb <= 8))[0]
nw = int(idx.size)
nv = int(np.load(os.path.join(V, "qm.npy"), mmap_mode="r").shape[0])
print("w2v3c narrow", nw, "v1", nv, "total", nw + nv, flush=True)
os.makedirs(O, exist_ok=True)
for a in ARRAYS:
    wa = np.load(os.path.join(W, a + ".npy"), mmap_mode="r")
    va = np.load(os.path.join(V, a + ".npy"), mmap_mode="r")
    assert wa.shape[1:] == va.shape[1:], (a, wa.shape, va.shape)
    out = np.lib.format.open_memmap(os.path.join(O, a + ".npy"), mode="w+", dtype=wa.dtype,
                                    shape=(nw + nv,) + wa.shape[1:])
    out[:nw] = wa[idx]
    out[nw:] = va
    out.flush()
    print("wrote", a, out.shape, flush=True)
units_v = np.load(os.path.join(V, "units.npy"))
units_w = np.array([f"w2v3c_{int(i)}" for i in idx], dtype=units_v.dtype)
np.save(os.path.join(O, "units.npy"), np.concatenate([units_w, units_v]))
np.save(os.path.join(O, "w2v3c_indices.npy"), idx)
json.dump({"w2v3c_narrow": nw, "v1": nv, "total": nw + nv,
           "w2v3c_filter": "qm==8 and 1<=alloc_nof_prb<=8",
           "v1": "datasets_narrow_256QAM (199 998)"}, open(os.path.join(O, "manifest.json"), "w"), indent=1)
print("DONE", nw + nv, flush=True)
