#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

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

# THE GAIN-PER-UNIT WEIGHTS of memo sections 16.4 and 19.3 P2, expressed on the bucket axis.
# 24-26 is the BLER cliff band (x2); 26-30 is the cheapest cell per unit (x0.25); the QPSK
# full-band low-SNR cell is the largest pure gain cell measured (x3); 256QAM at 4-8 PRB in
# 20-26 dB carries the #1 arm's +117 888 bits (x2); 256QAM at <=3 PRB in 24-26 measured 3.8
# bit/unit (x0.5).
def cell_weight(mod, bucket, snr):
    if mod == "QPSK" and bucket == 612 and snr == "<0":
        return 3.0
    if mod == "256QAM" and bucket == 180 and snr in ("20-22", "22-24", "24-26"):
        return 2.0
    if mod == "256QAM" and bucket == 108 and snr == "24-26":
        return 0.5
    if snr == "26-30":
        return 0.25
    return 1.0


def allocate(avail, budget, floor):
    """Floor per bin, then the remainder proportional to spare availability x cell weight."""
    quota = {k: min(v, floor) for k, v in avail.items()}
    remaining = budget - sum(quota.values())
    for _ in range(40):
        if remaining <= 0:
            break
        spare = {k: avail[k] - quota[k] for k in avail if avail[k] > quota[k]}
        if not spare:
            break
        weighted = {}
        for k in spare:
            mod, bucket, snr = k.split("|")
            weighted[k] = spare[k] * cell_weight(mod, int(bucket), snr)
        total_w = sum(weighted.values())
        if total_w <= 0:
            break
        granted = 0
        for k, w in weighted.items():
            add = int(remaining * w / total_w)
            add = min(add, spare[k])
            if add > 0:
                quota[k] += add
                granted += add
        remaining -= granted
        if granted == 0:
            break
    return quota


CLIFF_BINS = [("256QAM", 180, "24-26")]
REGION_BINS = [("256QAM", 612, "24-26"), ("256QAM", 612, "26-30")]


def plan_bin_quota(quota, se, sh, he, hh, harq_share, hard_harq_cap, hard_self_cap):
    """One bin's class targets (same rule as make_s2w2v7.py)."""
    share = int(harq_share * quota)
    hh_draw = min(hh, int(hard_harq_cap * share))
    he_draw = min(he, share - hh_draw)
    harq = hh_draw + he_draw
    self_quota = max(0, min(quota - harq, se + sh))
    hsd = min(sh, int(hard_self_cap * self_quota))
    es = min(se, self_quota - hsd)
    short = quota - (harq + hsd + es)
    if short > 0 and (he + hh) > harq:
        extra = min(short, he + hh - harq)
        allow = max(0, int(hard_harq_cap * (harq + extra)) - hh_draw)
        add_h = min(allow, hh - hh_draw, extra)
        add_e = min(extra - add_h, he - he_draw)
        hh_draw += add_h
        he_draw += add_e
        harq += add_h + add_e
        short = quota - (harq + hsd + es)
    return hh_draw, he_draw, hsd, es, short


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
    parser.add_argument("--budget", type=int, default=0,
                        help="total budget: floor per bin then proportional on spare")
    parser.add_argument("--out", default="")
    args = parser.parse_args()

    payload = json.load(open(os.path.expanduser(args.json)))
    bins = payload["bins"]
    if args.budget:
        avail = {k: sum(v) for k, v in bins.items()}
        # the supplements are part of the budget, not on top of it
        supplement = args.cliff * len(CLIFF_BINS) + args.region * len(REGION_BINS)
        quota = allocate(avail, args.budget - supplement, args.base)
        for k, v in bins.items():
            mod, bucket, snr = k.split("|")
            if (mod, int(bucket), snr) in CLIFF_BINS:
                quota[k] = min(avail[k], quota[k] + args.cliff)
            if (mod, int(bucket), snr) in REGION_BINS:
                quota[k] = min(avail[k], quota[k] + args.region)
        rows = {}
        for k, v in bins.items():
            se, sh, he, hh = v
            q = quota[k]
            hh_d, he_d, sh_d, se_d, short = plan_bin_quota(q, se, sh, he, hh,
                                                           args.harq_share, args.hard_harq_cap,
                                                           args.hard_self_cap)
            rows[k] = dict(quota=q, harq_share=int(args.harq_share * q), harq_pool=he + hh,
                           hard_harq=hh_d, easy_harq=he_d, self_quota=q - hh_d - he_d,
                           hard_self=sh_d, easy_self=se_d, short=short,
                           harq_deficit_to_self=0)
    else:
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
