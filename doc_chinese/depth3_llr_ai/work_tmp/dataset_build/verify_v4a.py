# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

import csv, os, random
import numpy as np
V4 = "/home/jwang/work/ai_phy_train/data/datasets_s2w2v4"
OUT = "/home/jwang/work/ai_phy_train/data/datasets_s2w2v4a"
# selection overlap
old = [(r["source"], r["file"], int(r["row"])) for r in csv.DictReader(open(os.path.join(V4, "selection.csv")))]
new_all = [(r["source"], r["file"], int(r["row"])) for r in csv.DictReader(open(os.path.join(OUT, "selection.csv")))]
new = new_all[len(old):]
print("v4 rows", len(old), "v4a rows", len(new_all), "new rows", len(new))
print("overlap new vs v4:", len(set(new) & set(old)))
print("duplicates within new:", len(new) - len(set(new)))
# array lengths
names = ["X","H","bits","tb_bits","qm","snr_nominal","alloc_nof_prb","is_harq","units","iterations"]
for n in names:
    if n == "units":
        a = np.load(os.path.join(OUT, n + ".npy"), allow_pickle=True)
    else:
        a = np.load(os.path.join(OUT, n + ".npy"), mmap_mode="r")
    print(f"  {n}: {a.shape} {a.dtype}")
# spot-check one new row against its mother source
random.seed(1)
k = random.randrange(len(new))
src, file, row = new[k]
d = "/mnt/corpus/" + src
z = np.load(os.path.join(d, file), allow_pickle=True)
i = len(old) + k
Xa = np.load(os.path.join(OUT, "X.npy"), mmap_mode="r"); Xm = z["X"][row]
Ha = np.load(os.path.join(OUT, "H.npy"), mmap_mode="r"); Hm = z["H"][row]
ba = np.load(os.path.join(OUT, "bits.npy"), mmap_mode="r"); bm = z["bits"][row]
qa = np.load(os.path.join(OUT, "qm.npy"), mmap_mode="r")
print("spot-check row", k, src, file, row)
print("  X equal:", np.array_equal(np.asarray(Xa[i]), Xm), " H equal:", np.array_equal(np.asarray(Ha[i]), Hm))
print("  qm equal:", int(qa[i]) == int(z["qm"][row]), " unit equal:", str(np.load(os.path.join(OUT,"units.npy"),allow_pickle=True)[i]) == str(z["unit"][row]))
nb = (int(z["nof_bits"][row]) + 7)//8
print("  bits prefix equal:", np.array_equal(np.asarray(ba[i])[:nb], bm[:nb]))
z.close()
