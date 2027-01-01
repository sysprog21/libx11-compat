#!/usr/bin/env python3
"""Numeric regression budget shared by the latency and benchmark gates.

A value regresses when it is above a floor, above the baseline by more than an
absolute allowance, and above it by at least a relative fraction. Spread in a
baseline (median absolute deviation) widens the allowance, so a noisy case is
not failed for noise.
"""

import math
import statistics


def percentile(values, pct):
    if not values:
        return None
    s = sorted(values)
    if pct <= 0:
        return s[0]
    if pct >= 100:
        return s[-1]
    rank = (pct / 100) * (len(s) - 1)
    lo = math.floor(rank)
    hi = math.ceil(rank)
    if lo == hi:
        return s[lo]
    return s[lo] + (s[hi] - s[lo]) * (rank - lo)


def median(values):
    return statistics.median(values)


def mad(values):
    """Median absolute deviation from the median."""
    centre = statistics.median(values)
    return statistics.median([abs(v - centre) for v in values])


def minimum_delta(absolute, baseline_samples=None, spreads=3.0):
    """The smallest rise that counts: the larger of the absolute allowance and
    `spreads` median absolute deviations of the baseline samples."""
    if not baseline_samples or len(baseline_samples) < 2:
        return absolute
    return max(absolute, spreads * mad(baseline_samples))


def gate(metric, baseline_value, observed_value, rel, absolute, floor, unit="ms"):
    """Return failure description, or None if within budget."""
    if observed_value is None:
        return None
    if baseline_value is None:
        return None
    if observed_value <= floor:
        return None
    delta = observed_value - baseline_value
    if delta <= absolute:
        return None
    if baseline_value <= 0:
        rel_ratio = float("inf")
    else:
        rel_ratio = delta / baseline_value
    if rel_ratio < rel:
        return None
    return (
        f"{metric}: observed {observed_value:.2f}{unit} vs baseline "
        f"{baseline_value:.2f}{unit} (delta {delta:.2f}{unit}, "
        f"rel {rel_ratio * 100:.1f}%)"
    )
