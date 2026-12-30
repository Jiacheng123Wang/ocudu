#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI

"""SNR-aware quality gates for mother-set extraction (2026-12-07, v2).

WHY THE GATES ARE SEGMENTED.  The 2026-12-07 v4a incident used two fixed gates: pilot_ls_ratio
in [0.98, 1.02] and a per-(mod,width) sigma2/SNR consistency.  That worked on the high-SNR
2-PRB cliff (good plr 0.997, bad-TB plr 0.80-0.92), but a later v5 review showed it rejects
most legitimate low-SNR samples: at <0 dB the median plr is 0.893 and the 5th percentile 0.688,
because the data-aided channel itself is noisy there.  The v5 draft therefore kept only 9 of
the 116 377 QPSK>24 x <0 dB rows -- a cell that carries 22.9% of the full-leg gain.

THE FIX.  Both gates are now calibrated per SNR segment:
  * Gate A (pilot LS): the lower bound is the segment's good-bulk edge, from 0.75 (<0 dB) up
    to 0.997 (>=30 dB); the bad-TB samples at 20-26 dB (plr 0.80-0.92) stay rejected;
  * Gate B (sigma2 vs SNR): the median and MAD are taken per (mod, width, SNR segment), so the
    low-SNR rows -- whose delta is +9.8 dB at <0 dB rather than the -3 dB of the high-SNR bulk --
    are no longer rejected for being in a different noise regime.  Sparse groups fall back to
    the (mod,width) aggregate, then to the segment, then to the global median.

Both functions stay vectorised and side-effect free; the caller keeps its own row bookkeeping.
"""
import numpy as np

# (low, high, label); keep the 8 segments the calibration was measured on.
SNR_SEGS = [(-1e9, 0.0, "<0"), (0.0, 5.0, "0-5"), (5.0, 10.0, "5-10"), (10.0, 15.0, "10-15"),
            (15.0, 20.0, "15-20"), (20.0, 25.0, "20-25"), (25.0, 30.0, "25-30"), (30.0, 1e9, ">=30")]
# Good-bulk lower edges (measured 2026-12-07: p1/p5 of the plr distribution per segment).
PLR_MIN_BY_SEG = {"<0": 0.75, "0-5": 0.82, "5-10": 0.91, "10-15": 0.96,
                  "15-20": 0.985, "20-25": 0.99, "25-30": 0.995, ">=30": 0.997}
PLR_MAX = 1.05
MAD_K = 6.0
MIN_TOL_DB = 3.0
MIN_CALIB_N = 100
MOD_NAMES = {2: "QPSK", 4: "16QAM", 6: "64QAM", 8: "256QAM"}


def width_of(prb):
    if prb <= 3:
        return "<=3"
    if prb <= 8:
        return "4-8"
    if prb <= 24:
        return "9-24"
    return ">24"


def seg_of(snr):
    s = float(snr)
    for lo, hi, name in SNR_SEGS:
        if lo <= s < hi:
            return name
    return ">=30"


def _mod_name(m):
    if isinstance(m, (int, np.integer)):
        return MOD_NAMES.get(int(m), str(m))
    return str(m)


def delta_db(snr_nominal, sigma2_over_r2):
    return -10.0 * np.log10(np.clip(np.asarray(sigma2_over_r2, dtype=float), 1e-8, None)) - np.asarray(snr_nominal, dtype=float)


def _median_mad(values):
    v = np.asarray(values, dtype=float)
    med = float(np.median(v))
    mad = float(np.median(np.abs(v - med)))
    return med, max(MAD_K * mad, MIN_TOL_DB)


def calibrate(mods, prbs, snrs, plrs, sigma2s):
    """Return {(mod,width,seg): (median, tol)} with sparse-group fallbacks."""
    mods = [_mod_name(m) for m in mods]
    prbs = np.asarray(prbs, dtype=int); snrs = np.asarray(snrs, dtype=float)
    plrs = np.asarray(plrs, dtype=float); sgs = np.asarray(sigma2s, dtype=float)
    d = delta_db(snrs, sgs)
    exact = {}; mw = {}; seg = {}; glob = []
    for m, p, s, plr, dd in zip(mods, prbs, snrs, plrs, d):
        sg = seg_of(s); w = width_of(int(p))
        if not (PLR_MIN_BY_SEG[sg] <= plr <= PLR_MAX):
            continue
        exact.setdefault((m, w, sg), []).append(float(dd))
        mw.setdefault((m, w), []).append(float(dd))
        seg.setdefault(sg, []).append(float(dd))
        glob.append(float(dd))
    g_med, g_tol = _median_mad(glob) if len(glob) >= MIN_CALIB_N else (0.0, 1e9)
    mw_stat = {k: _median_mad(v) for k, v in mw.items() if len(v) >= MIN_CALIB_N}
    seg_stat = {k: _median_mad(v) for k, v in seg.items() if len(v) >= MIN_CALIB_N}
    calib = {}
    for key, vals in exact.items():
        if len(vals) >= MIN_CALIB_N:
            calib[key] = _median_mad(vals); continue
        m, w, sg = key
        calib[key] = mw_stat.get((m, w)) or seg_stat.get(sg) or (g_med, g_tol)
    return calib


def gate_mask(mods, prbs, snrs, plrs, sigma2s, calib):
    """True where BOTH gates pass, with the segment-aware plr bound and per-group delta."""
    mods = [_mod_name(m) for m in mods]
    prbs = np.asarray(prbs, dtype=int); snrs = np.asarray(snrs, dtype=float)
    plrs = np.asarray(plrs, dtype=float); sgs = np.asarray(sigma2s, dtype=float)
    # Gate A, vectorised: the plr lower bound depends on the SNR segment.
    lo = np.zeros(len(plrs), dtype=float)
    for _lo, _hi, name in SNR_SEGS:
        m = (snrs >= _lo) & (snrs < _hi)
        lo[m] = PLR_MIN_BY_SEG[name]
    ok = (plrs >= lo) & (plrs <= PLR_MAX)
    d = delta_db(snrs, sgs)
    import collections
    by_key = collections.defaultdict(list)
    for i in range(len(prbs)):
        by_key[(mods[i], width_of(int(prbs[i])), seg_of(snrs[i]))].append(i)
    for key, idxs in by_key.items():
        med, tol = calib.get(key, (0.0, 1e9))
        idx = np.asarray(idxs)
        ok[idx] &= np.abs(d[idx] - med) <= tol
    return ok


def describe(calib):
    return ", ".join(f"{m} {w} {s}: med {med:+.1f} tol {tol:.1f}" for (m, w, s), (med, tol) in sorted(calib.items()))
