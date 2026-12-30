#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

"""Drop rows from one npz of the mother corpus, with a backup and a verification."""
import os, shutil, sys
import numpy as np

path, out = sys.argv[1], sys.argv[2]
drop = [int(x) for x in sys.argv[3:]]
backup = path + ".bak_20261206"
if not os.path.exists(backup):
    shutil.copy2(path, backup)
    print("backup", backup)
z = np.load(path, allow_pickle=True)
fields = list(z.files)
n = len(z[fields[0]])
keep = np.ones(n, dtype=bool); keep[drop] = False
print("N", n, "drop", drop, "->", int(keep.sum()))
out_arrays = {}
for f in fields:
    a = z[f]
    out_arrays[f] = a[keep] if a.shape[:1] == (n,) else a
z.close()
np.savez_compressed(out, **out_arrays)
print("wrote", out)
v = np.load(out, allow_pickle=True)
print("verify N", len(v[fields[0]]), "nonfinite snr", int((~np.isfinite(v["snr_nominal"])).sum()), "bad units", [str(x) for x in v["unit"] if str(x) in ("cap_17117_14677_17926@natural","cap_17123_14797_17926@natural")])
