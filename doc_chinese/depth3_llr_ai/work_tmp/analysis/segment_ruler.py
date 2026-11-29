#!/usr/bin/env python3
"""Split a ruler arm into the four report segments: easy / self_hard / harq / KO.

The ruler is a SELF-ONLY pass (one reception per unit), so a unit the classical chain failed on its first transmission
has no donor in this measurement.  It is reported as `KO` here, and the `harq` row is printed as not-applicable -- the
distinction needs measure_harq.py's donor pass, which the full-leg report has.  The other three segments are exact:
`easy` is a CPU decode in <=2 LDPC iterations (the model can at best tie), `self_hard` is a CPU decode in >=3 (the
cliff), and `KO` is a unit the classical chain never decoded (every model bit is net gain).

Usage:
  segment_ruler.py <arm.csv> <ruler_index.csv>
"""
import csv
import sys


def main():
    arm_path, index_path = sys.argv[1], sys.argv[2]
    index = {r["unit"]: r for r in csv.DictReader(open(index_path))}
    arm = {r["unit"]: int(r["bits"] or 0) for r in csv.DictReader(open(arm_path)) if r["status"] == "OK"}
    segments = {"easy": {"units": 0, "cpu": 0, "model": 0},
                "self_hard": {"units": 0, "cpu": 0, "model": 0},
                "harq": {"units": 0, "cpu": 0, "model": 0},
                "KO": {"units": 0, "cpu": 0, "model": 0}}
    for unit, row in index.items():
        if unit not in arm and row.get("crc") != "OK":
            # A unit the arm did not run (should not happen for a complete ruler) is not counted as a model failure.
            pass
        if row.get("crc") == "OK":
            segment = "easy" if int(float(row.get("iterations") or 0)) <= 2 else "self_hard"
            cpu = int(float(row.get("tbs_bytes") or 0)) * 8
        else:
            segment = "KO"
            cpu = 0
        entry = segments[segment]
        entry["units"] += 1
        entry["cpu"] += cpu
        entry["model"] += arm.get(unit, 0)
    print(f"{'segment':10s} {'units':>6s} {'cpu bits':>12s} {'model bits':>12s} {'delta':>12s}")
    total_cpu = total_model = 0
    for name in ("easy", "self_hard", "harq", "KO"):
        entry = segments[name]
        total_cpu += entry["cpu"]
        total_model += entry["model"]
        note = "  (not in a self-only ruler)" if name == "harq" else ""
        print(f"{name:10s} {entry['units']:6d} {entry['cpu']:12d} {entry['model']:12d} "
              f"{entry['model'] - entry['cpu']:+12d}{note}")
    print(f"{'total':10s} {'':>6s} {total_cpu:12d} {total_model:12d} {total_model - total_cpu:+12d}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
