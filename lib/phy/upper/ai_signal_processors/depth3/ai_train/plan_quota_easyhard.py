#!/usr/bin/env python3
"""Plan the per-bin quota and the resulting easy/hard composition for s2w2v7 / s2w2v8.

Input is the 352-bin easy/hard inventory (`census_352_bins.py --easy-hard`), one entry per
(modulation, deployment bucket, SNR band) with [self_easy, self_hard, harq_easy, harq_hard].

THE QUOTA. Every bin gets the same base, except the cells the extraction targets:
  - the BLER cliff  : 256QAM x bucket 180 (PRB 2-7) x 24-26 dB
  - the A10 region  : 256QAM x bucket 612 (PRB 38-51) x 24-26 and x 26-30 dB
Those get a supplement on top of the base. The supplement exists because the deployed model
loses its points there; the base exists so no other (modulation, geometry) drifts.

THE WITHIN-BIN ORDER. Rare first, with a cap so a rare class cannot take over its parent:
  harq: hard-harq up to `--hard-harq-cap` of the bin's harq share, then easy-harq fills
        the rest of the share (so easy-harq may exceed its nominal half).
  self: hard-self up to `--hard-self-cap` of the bin's self remainder, then easy-self.
If a class is short, its quota falls through to the next class in the same bin -- that is how
the cliff and A10 bins fill, since they carry almost no hard-harq.

Usage:
  plan_quota_easyhard.py --json census.json --base 2000 --cliff 30000 --region 40000
"""
import argparse
import json
import os

CLIFF_BINS = [("256QAM", 180, "24-26")]
REGION_BINS = [("256QAM", 612, "24-26"), ("256QAM", 612, "26-30")]


def plan(bins, base, cliff, region, harq_share, hard_harq_cap, hard_self_cap):
    """Return per-bin rows and the aggregate composition."""
    rows = {}
    for key, value in bins.items():
        self_easy, self_hard, harq_easy, harq_hard = value
        mod, bucket, snr = key.split("|")
        quota = base
        if (mod, int(bucket), snr) in CLIFF_BINS:
            quota += cliff
        if (mod, int(bucket), snr) in REGION_BINS:
            quota += region

        harq_pool = harq_easy + harq_hard
        share = int(harq_share * quota)
        # rare first, but hard-harq never exceeds `hard_harq_cap` of the bin's harq share
        hard_harq = min(harq_hard, int(hard_harq_cap * share))
        easy_harq = min(harq_easy, share - hard_harq)
        harq_total = hard_harq + easy_harq
        if harq_total < share:            # harq ran out: the deficit goes to self
            deficit = share - harq_total
        else:
            deficit = 0

        self_pool = self_easy + self_hard
        self_quota = min(quota - harq_total, self_pool)
        self_quota = max(self_quota, 0)
        hard_self = min(self_hard, int(hard_self_cap * self_quota))
        easy_self = min(self_easy, self_quota - hard_self)
        self_total = hard_self + easy_self
        short = quota - (harq_total + self_total)

        # THE ALL-HARQ BINS. Some cells have no self at all (64QAM/256QAM at 0-14 dB on the full
        # band: every self row fails CRC). There the 14% harq share would leave the bin 86% empty,
        # so the shortfall falls back to harq -- rare first, still under the hard cap.
        if short > 0 and harq_pool > harq_total:
            extra = min(short, harq_pool - harq_total)
            allow_hard = max(0, int(hard_harq_cap * (harq_total + extra)) - hard_harq)
            add_hard = min(allow_hard, harq_hard - hard_harq, extra)
            add_easy = min(extra - add_hard, harq_easy - easy_harq)
            hard_harq += add_hard
            easy_harq += add_easy
            harq_total += add_hard + add_easy
            short = quota - (harq_total + self_total)

        rows[key] = dict(quota=quota, harq_share=share, harq_pool=harq_pool,
                         hard_harq=hard_harq, easy_harq=easy_harq,
                         self_quota=self_quota, hard_self=hard_self, easy_self=easy_self,
                         short=short, harq_deficit_to_self=deficit)
    return rows


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--json", required=True)
    parser.add_argument("--base", type=int, required=True)
    parser.add_argument("--cliff", type=int, default=0)
    parser.add_argument("--region", type=int, default=0)
    parser.add_argument("--harq-share", type=float, default=0.14)
    parser.add_argument("--hard-harq-cap", type=float, default=0.50)
    parser.add_argument("--hard-self-cap", type=float, default=0.30)
    parser.add_argument("--out", default="")
    args = parser.parse_args()

    payload = json.load(open(os.path.expanduser(args.json)))
    bins = payload["bins"]
    rows = plan(bins, args.base, args.cliff, args.region,
                args.harq_share, args.hard_harq_cap, args.hard_self_cap)

    total = sum(r["quota"] for r in rows.values())
    drawn = sum(r["hard_harq"] + r["easy_harq"] + r["hard_self"] + r["easy_self"] for r in rows.values())
    short_bins = [k for k, r in rows.items() if r["short"] > 0]
    print(f"quota {total:,}  drawn {drawn:,}  short {total - drawn:,} in {len(short_bins)} bin(s)")
    for label in ("hard_harq", "easy_harq", "hard_self", "easy_self"):
        value = sum(r[label] for r in rows.values())
        print(f"  {label:10s} {value:>10,}  ({value / max(drawn, 1) * 100:5.2f}%)")
    harq = sum(r["hard_harq"] + r["easy_harq"] for r in rows.values())
    self_ = sum(r["hard_self"] + r["easy_self"] for r in rows.values())
    print(f"  harq {harq:,} ({harq / max(drawn, 1) * 100:.1f}%)   self {self_:,} ({self_ / max(drawn, 1) * 100:.1f}%)")
    print(f"  bins where harq fell short and leaked into self: "
          f"{sum(1 for r in rows.values() if r['harq_deficit_to_self'] > 0)}")
    for key in ("256QAM|180|24-26", "256QAM|612|24-26", "256QAM|612|26-30"):
        r = rows[key]
        print(f"  {key}: quota {r['quota']:,} harq {r['hard_harq']}/{r['easy_harq']} "
              f"self {r['hard_self']}/{r['easy_self']} short {r['short']}")
    if args.out:
        json.dump(rows, open(os.path.expanduser(args.out), "w"), indent=1)
        print(f"wrote {args.out}")


if __name__ == "__main__":
    main()
