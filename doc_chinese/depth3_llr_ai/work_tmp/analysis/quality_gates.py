#!/usr/bin/env python3
"""Source-agnostic quality gates for mother-set sample extraction (2026-12-07).

WHY THIS EXISTS.  The 2026-12-07 v4a incident: 3 287 samples from eight w2 256QAM
2-PRB HARQ legs entered a training set even though their transport block did not
match the capture.  Their CE-sidecar SNR was a normal 20-26 dB, so every selector
that only read `snr_nominal` accepted them.  Two fields the mother npz already
stores expose the defect; this module turns them into gates that any extraction
script can apply before allocating quotas.

GATE A -- pilot-LS consistency.  `pilot_ls_ratio` is the scale-free correlation
between the DM-RS pilot LS and the data-aided channel.  A correct TB/capture pair
gives 0.997-0.999; the eight bad w2 legs give 0.80-0.92.  Accept [0.98, 1.02].

GATE B -- noise/label consistency.  `delta_db = -10*log10(sigma2_over_r2) - snr_nominal`
compares the data-aided noise with the CE SNR.  It has a systematic per-width offset
(about -0.3 dB at 2 PRB, -4.5 dB at 4-8 PRB), so the gate is calibrated on the
scanned pool itself: per (modulation, width), take the median and MAD of delta over
the Gate-A-passing rows, then reject |delta - median| > max(6*MAD, 3 dB).  A bad
TB/capture pair lands ~20 dB below the median.

The functions are vectorised and side-effect free; the caller filters its own row
list and keeps its own bookkeeping.
"""
import numpy as np

PLR_MIN, PLR_MAX = 0.98, 1.02
MAD_K = 6.0
MIN_TOL_DB = 3.0
MIN_CALIB_N = 100


def width_of(prb):
    if prb <= 3:
        return "<=3"
    if prb <= 8:
        return "4-8"
    if prb <= 24:
        return "9-24"
    return ">24"


def delta_db(snr_nominal, sigma2_over_r2):
    return -10.0 * np.log10(np.clip(np.asarray(sigma2_over_r2, dtype=float), 1e-8, None)) - np.asarray(snr_nominal, dtype=float)


def calibrate(mods, prbs, snrs, plrs, sigma2s):
    """Per-(mod, width) median/MAD of delta_db over the Gate-A-passing rows."""
    mods = np.asarray(mods); prbs = np.asarray(prbs, dtype=int)
    snrs = np.asarray(snrs, dtype=float); plrs = np.asarray(plrs, dtype=float)
    sgs = np.asarray(sigma2s, dtype=float)
    good_a = (plrs >= PLR_MIN) & (plrs <= PLR_MAX)
    d = delta_db(snrs[good_a], sgs[good_a])
    groups = {}
    for m, p, x in zip(mods[good_a], prbs[good_a], d):
        groups.setdefault((str(m), width_of(int(p))), []).append(float(x))
    calib = {}
    for key, vals in groups.items():
        if len(vals) < MIN_CALIB_N:
            continue
        v = np.asarray(vals)
        med = float(np.median(v))
        mad = float(np.median(np.abs(v - med)))
        calib[key] = (med, max(MAD_K * mad, MIN_TOL_DB))
    return calib


def gate_mask(mods, prbs, snrs, plrs, sigma2s, calib):
    """True where BOTH gates pass.  Gate B is skipped for (mod,width) without calibration."""
    mods = np.asarray(mods); prbs = np.asarray(prbs, dtype=int)
    snrs = np.asarray(snrs, dtype=float); plrs = np.asarray(plrs, dtype=float)
    sgs = np.asarray(sigma2s, dtype=float)
    ok = (plrs >= PLR_MIN) & (plrs <= PLR_MAX)
    d = delta_db(snrs, sgs)
    for key, (med, tol) in calib.items():
        m = np.array([(str(mm), width_of(int(pp))) == key for mm, pp in zip(mods, prbs)], dtype=bool)
        ok &= ~m | (np.abs(d - med) <= tol)
    return ok


def describe(calib):
    return ", ".join(f"{m} {w}: med {med:+.1f} dB tol {tol:.1f}" for (m, w), (med, tol) in sorted(calib.items()))
