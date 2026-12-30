#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

"""The bundles in this tree declare the contract the engine reads, and a calibration that is safe.

WHY THIS EXISTS. The bundle's metadata is the only thing binding it to the receive path: the engine reads
`depth3_nsc` and refuses a bundle whose plane width it cannot assemble, reads `depth3_qm_set` to know
which modulations are served, and applies `depth3_sinr_cal` to what the scheduler sees. A bundle that
declares nothing still loads, so a missing or mis-signed declaration is invisible until it is in the field
-- which is exactly how a calibration once raised a reception published at 17.07 dB to 20.83 where it
belonged at 18.20, after which attach failed on every leg that carried it (design section 46.13ter).

So this test pins, for the DEFAULT bundle, the SECOND shipped arm and the ROLLBACK bundle:
  * the contract keys and their values;
  * the calibration, where declared, is well formed per modulation and inside the range that the
    fitted data actually produced (a slope near 1 and a small offset) -- a guard against the sign
    error above, not a substitute for the fit itself;
  * and the two bundles are distinguishable: exactly the deployed one declares a calibration.

THE DEFAULT CHANGED ON 2026-11-29, AND THE TWO BUNDLES DO NOT DECLARE THE SAME THING. Both are two-head
bundles (`llr`, `post_eq_noise`) and neither declares a calibration -- RSRP, EPRE and the SINR come from
the shared measurement layer, so there is no publication to calibrate. The four-head, calibrated bundle
that used to hold these paths (`depth3_modcond_c32h`) was removed in the same cleanup; if a bundle that
does calibrate is ever shipped again, the calibration checks below still apply to it. What separates the
default from the rollback is therefore the TRAINED SNR RANGE and the artifacts around them, so the test
pins each bundle against its own declaration, and it pins the seven buckets too -- a default whose buckets
are missing still loads and then serves every reception at full band, which costs ~3 ms instead of ~0.8
and is invisible from the contract alone.

It reads the metadata only: no Core ML, no TensorFlow, no device.
"""
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
DEPTH3 = os.path.dirname(HERE)
ASSETS = os.path.join(DEPTH3, "ai_assets")

DEFAULT_BUNDLE = os.path.join(ASSETS, "depth3_ceb36_e120d_1128", "CeB36_e120d.mlmodelc")
ROLLBACK_BUNDLE = os.path.join(ASSETS, "depth3_e4_real_1023", "d3_e4.mlmodelc")
# The 18-block arm: shipped as a SECOND model, selected by --expert_phy.pusch_receiver_model. It declares the same
# contract as the default (so the declaration cannot tell the two apart -- their weights are what differ), and its
# buckets are exact where the default's SE buckets are approximations, which is why it is the arm to reach for when a
# bucket must not move the function.
SECOND_ARM_BUNDLE = os.path.join(ASSETS, "depth3_ce120d_1128", "Ce120d.mlmodelc")

# The contract both graphs must declare. The SNR RANGE is per bundle (it is where the training data was),
# and the calibration is per bundle (see the docstring), so neither is in this table.
EXPECTED = {
    "depth3_layout": "modcond",
    "depth3_nsc": "612",
    "depth3_head_stride": "8",
    "depth3_qm_set": "2,4,6,8",
}
DEFAULT_SNR_RANGE = "1.28,34.77"
ROLLBACK_SNR_RANGE = "0.00,48.00"
# If a shipped bundle declares a calibration, this is the range its fit may lie in: what the 2026-10-19 fit
# produced (design section 19.222). The bounds are wide enough to allow a refit and narrow enough to catch
# the sign error and the compression mistake that came before it.
SLOPE_RANGE = (0.80, 1.60)
OFFSET_RANGE = (-8.0, 3.0)
# The seven narrow graphs the runtime looks for by name (`pusch_depth3_receiver_impl.cpp`). The eight
# buckets/base_w612.mlmodelc that the exporter also writes are not a bucket: the full-band graph IS the
# main artefact, and the runtime's widest selection is that main file.
BUCKET_WIDTHS = (108, 180, 252, 324, 396, 468, 540)


def metadata(bundle):
    path = os.path.join(bundle, "metadata.json")
    with open(path) as handle:
        return json.load(handle)[0]


def declared(bundle):
    return metadata(bundle)["userDefinedMetadata"]


def outputs(bundle):
    return sorted(output["name"] for output in metadata(bundle)["outputSchema"])


def parse_cal(text):
    """`2:1.2678,-3.8298;4:...` -> {qm: (slope, offset)}; raises on anything malformed."""
    out = {}
    for entry in text.split(";"):
        entry = entry.strip()
        if not entry:
            continue
        qm, pair = entry.split(":")
        slope, offset = pair.split(",")
        out[int(qm)] = (float(slope), float(offset))
    return out


def check_common(bundle, snr_range):
    meta = declared(bundle)
    for key, value in EXPECTED.items():
        assert key in meta, f"{bundle}: does not declare {key}"
        assert meta[key] == value, f"{bundle}: {key}: {meta[key]!r} != {value!r}"
    assert meta.get("depth3_snr_range") == snr_range, \
        f"{bundle}: depth3_snr_range {meta.get('depth3_snr_range')!r} != {snr_range!r} -- the range is what the " \
        f"domain gate judges a measurement against, and it must come from the training data"
    return meta


def check_buckets(bundle, snr_range):
    """Every bucket must exist, declare its own width, and carry the same contract as the main graph."""
    main = declared(bundle)
    for width in BUCKET_WIDTHS:
        path = os.path.join(os.path.dirname(bundle), "buckets", f"base_w{width}.mlmodelc")
        assert os.path.isdir(path), f"the default bundle is missing its w{width} bucket ({path})"
        meta = declared(path)
        assert meta["depth3_nsc"] == str(width), f"w{width}: declares nsc {meta['depth3_nsc']}"
        assert meta["depth3_layout"] == main["depth3_layout"], f"w{width}: layout differs from the main graph"
        assert meta["depth3_qm_set"] == main["depth3_qm_set"], f"w{width}: qm set differs from the main graph"
        assert meta["depth3_snr_range"] == snr_range, \
            f"w{width}: snr range {meta['depth3_snr_range']} != the main graph's {snr_range}"


def check_sidecar(bundle):
    """`read_scales()` reads `<dir>/depth3_scales.txt`, so a bucket lives or dies by its own directory's copy."""
    for path in (os.path.dirname(bundle), os.path.join(os.path.dirname(bundle), "buckets")):
        sidecar = os.path.join(path, "depth3_scales.txt")
        assert os.path.isfile(sidecar), f"no depth3_scales.txt in {path} -- that arm would fly with the default scales"
        with open(sidecar) as handle:
            text = handle.read()
        assert "s_llr" in text, f"{sidecar} carries no s_llr"


def main():
    missing = [p for p in (DEFAULT_BUNDLE, SECOND_ARM_BUNDLE, ROLLBACK_BUNDLE) if not os.path.isdir(p)]
    if missing:
        print(f"NOT SHIPPED: {', '.join(missing)}")
        return 77

    default = check_common(DEFAULT_BUNDLE, DEFAULT_SNR_RANGE)
    assert outputs(DEFAULT_BUNDLE) == ["llr", "post_eq_noise"], \
        f"the default bundle declares {outputs(DEFAULT_BUNDLE)}; it is the TWO-head bundle, whose measurements come " \
        f"from the shared layer, so four heads would mean the wrong artifact was installed here"
    assert "depth3_sinr_cal" not in default, \
        "the default bundle must NOT declare a calibration: it publishes no SINR, so a calibration here would be a " \
        "statement about a number it never produces"
    check_buckets(DEFAULT_BUNDLE, DEFAULT_SNR_RANGE)
    check_sidecar(DEFAULT_BUNDLE)

    # THE SECOND ARM IS A DEPLOYABLE ARM, NOT AN ARCHIVE: it must be complete, or a run that names it degrades to full
    # band or to the classical chain without saying so in its contract.
    second = check_common(SECOND_ARM_BUNDLE, DEFAULT_SNR_RANGE)
    assert outputs(SECOND_ARM_BUNDLE) == ["llr", "post_eq_noise"], \
        f"the 18-block arm declares {outputs(SECOND_ARM_BUNDLE)}; it is a two-head bundle"
    assert "depth3_sinr_cal" not in second, "the 18-block arm publishes no SINR, so it must not declare a calibration"
    check_buckets(SECOND_ARM_BUNDLE, DEFAULT_SNR_RANGE)
    check_sidecar(SECOND_ARM_BUNDLE)

    rollback = check_common(ROLLBACK_BUNDLE, ROLLBACK_SNR_RANGE)
    assert outputs(ROLLBACK_BUNDLE) == ["llr", "post_eq_noise"], \
        f"the rollback bundle declares {outputs(ROLLBACK_BUNDLE)}; it is the two-head arm"
    assert rollback["depth3_snr_range"] != default["depth3_snr_range"], \
        "the rollback declares the default's SNR range, so a leg cannot be told apart by its artifacts"
    # A CALIBRATION IS OPTIONAL AND VALIDATED WHEN PRESENT (see the docstring): neither shipped bundle declares one
    # today, and the guard exists for the day one does.
    cal = parse_cal(rollback["depth3_sinr_cal"]) if "depth3_sinr_cal" in rollback else {}
    if cal:
        assert sorted(cal) == [2, 4, 6, 8], f"the calibration covers {sorted(cal)}, the contract serves 2,4,6,8"
    for qm, (slope, offset) in cal.items():
        assert SLOPE_RANGE[0] <= slope <= SLOPE_RANGE[1], \
            f"qm={qm}: slope {slope} outside {SLOPE_RANGE} -- a slope far from 1 means the publication's " \
            f"RANGE is wrong, and a calibration cannot put back a range that is not there"
        assert OFFSET_RANGE[0] <= offset <= OFFSET_RANGE[1], \
            f"qm={qm}: offset {offset:+} outside {OFFSET_RANGE} -- check the sign convention: the knob " \
            f"multiplies the PUBLISHED SINR, so a fitted NOISE-space offset must be negated"

    print(f"OK  default {os.path.basename(os.path.dirname(DEFAULT_BUNDLE))}: two heads, {len(BUCKET_WIDTHS)} buckets, "
          f"snr range {DEFAULT_SNR_RANGE}, no calibration; second arm "
          f"{os.path.basename(os.path.dirname(SECOND_ARM_BUNDLE))}: same contract, {len(BUCKET_WIDTHS)} buckets; "
          f"rollback {os.path.basename(os.path.dirname(ROLLBACK_BUNDLE))}: snr range {ROLLBACK_SNR_RANGE}, "
          f"{len(cal)} calibrated modulation(s)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
