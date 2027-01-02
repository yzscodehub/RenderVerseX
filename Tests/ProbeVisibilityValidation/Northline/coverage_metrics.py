"""Scene-linear RGB comparison for paired Northline coverage captures."""

import numpy as np

from coverage_projection import ACCEPTED, CACHED, PANELS


# Inclusive logical tick ranges from the inspection lamp cycle. Off frames
# and end-to-end fallback fidelity are qualified by the caller.
LIT_PHASES = ((1, 19), (35, 49), (50, 64), (65, 89), (90, 120))
CHANNELS = ("R", "G", "B")
SIGNAL_FLOOR = 1.0e-7
LOW_SIGNAL_ABSOLUTE_LIMIT = 1.0e-7
POOLED_LIMIT_PCT = 3.0
SEED_LIMIT_PCT = 5.0
BIN_LIMIT_PCT = 10.0
BIN_COUNT = 4
RADIANCE = slice(12, 15)
READY_PATH = 1
PATH_WORD = 18
POWER_WORD = 27


def _rgb(values):
    return [float(value) for value in values]


def _compare_means(samples, sums, limit_pct):
    if not samples:
        return {
            "samples": 0, "reference_mean": None, "cache_mean": None,
            "relative_error_pct": [None] * 3, "absolute_mean_error": None,
            "channels": ["empty"] * 3, "passed": None,
        }

    reference, cached = sums / samples
    absolute = abs(cached - reference)
    signal = reference > SIGNAL_FLOOR
    percent = np.divide(absolute * 100.0, reference, out=np.zeros(3), where=signal)
    passed = np.where(signal, percent <= limit_pct, absolute <= LOW_SIGNAL_ABSOLUTE_LIMIT)
    return {
        "samples": int(samples),
        "reference_mean": _rgb(reference),
        "cache_mean": _rgb(cached),
        "absolute_mean_error": _rgb(absolute),
        "signed_mean_error": _rgb(cached - reference),
        "relative_error_pct": [float(p) if active else None for p, active in zip(percent, signal)],
        "channels": ["relative" if active else "low_signal_absolute" for active in signal],
        "passed": bool(passed.all()),
    }


def _spatial_bins(panel, points):
    local = points[:, panel.tangents] - np.asarray(panel.center)[list(panel.tangents)]
    extent = np.asarray(panel.half_extent)
    position = (local / extent + 1.0) * (BIN_COUNT / 2.0)
    ij = np.clip(np.floor(position).astype(np.intp), 0, BIN_COUNT - 1)
    return ij[:, 0] + BIN_COUNT * ij[:, 1]


class _PhaseSums:
    """Streaming sums in float64. Pixel arrays are kept for one tick only."""

    def __init__(self):
        self.count = 0
        self.sum = np.zeros((2, 3))
        self.sum_abs = np.zeros(3)
        self.sum_sq = np.zeros(3)
        self.max_abs = np.zeros(3)
        self.low_count = np.zeros(3, dtype=np.int64)
        self.low_abs = np.zeros(3)
        self.low_max = np.zeros(3)
        self.bin_count = np.zeros(BIN_COUNT**2, dtype=np.int64)
        self.bin_sum = np.zeros((BIN_COUNT**2, 2, 3))
        self.ready_ticks = 0
        self.empty_ready_ticks = 0
        self.frame_abs_mean = []

    def add(self, sample, spatial_bins):
        # sample is [reference and cache, paired pixel, RGB].
        self.count += sample.shape[1]
        self.sum += sample.sum(axis=1)
        absolute = abs(sample[1] - sample[0])
        self.sum_abs += absolute.sum(axis=0)
        self.sum_sq += (absolute * absolute).sum(axis=0)
        self.max_abs = np.maximum(self.max_abs, absolute.max(axis=0))
        low = sample[0] <= SIGNAL_FLOOR
        self.low_count += low.sum(axis=0)
        low_absolute = np.where(low, absolute, 0.0)
        self.low_abs += low_absolute.sum(axis=0)
        self.low_max = np.maximum(self.low_max, low_absolute.max(axis=0))
        self.bin_count += np.bincount(spatial_bins, minlength=BIN_COUNT**2)
        for arm in range(2):
            for channel in range(3):
                self.bin_sum[:, arm, channel] += np.bincount(
                    spatial_bins, weights=sample[arm, :, channel], minlength=BIN_COUNT**2)
        self.frame_abs_mean.append(abs(sample[1].mean(axis=0) - sample[0].mean(axis=0)))

    def merge(self, other):
        self.count += other.count
        self.sum += other.sum
        self.sum_abs += other.sum_abs
        self.sum_sq += other.sum_sq
        self.max_abs = np.maximum(self.max_abs, other.max_abs)
        self.low_count += other.low_count
        self.low_abs += other.low_abs
        self.low_max = np.maximum(self.low_max, other.low_max)
        self.bin_count += other.bin_count
        self.bin_sum += other.bin_sum
        self.ready_ticks += other.ready_ticks
        self.empty_ready_ticks += other.empty_ready_ticks
        self.frame_abs_mean.extend(other.frame_abs_mean)

    def summary(self, limit_pct):
        result = _compare_means(self.count, self.sum, limit_pct)
        result["ready_ticks"] = self.ready_ticks
        result["empty_ready_ticks"] = self.empty_ready_ticks
        result["compared_ticks"] = len(self.frame_abs_mean)
        if self.count:
            # These include reference sampling noise. Frame P95 is taken
            # over paired ROI means, not over independent RGB pixel errors.
            result["paired_mae"] = _rgb(self.sum_abs / self.count)
            result["paired_rmse"] = _rgb(np.sqrt(self.sum_sq / self.count))
            result["paired_max_abs"] = _rgb(self.max_abs)
            result["frame_mean_abs_error_p95"] = _rgb(
                np.quantile(self.frame_abs_mean, .95, axis=0, method="inverted_cdf"))
        # A low individual sample may come from a noisy reference estimate.
        # These descriptive absolute errors do not certify occlusion or the
        # physical dark control, which are checked separately by the caller.
        result["low_reference_samples"] = {
            "count": self.low_count.tolist(),
            "mae": [float(s / n) if n else None for s, n in zip(self.low_abs, self.low_count)],
            "max_abs": [float(v) if n else None for v, n in zip(self.low_max, self.low_count)],
        }
        return result


def _validate_pairs(pairs):
    if len(pairs) not in (1, 4):
        raise ValueError("Provide one or four matched seed pairs")
    seeds = set()
    for reference, cached in pairs:
        seed = int(reference["seed"])
        if seed != cached["seed"] or seed in seeds:
            raise ValueError("Each pair needs the same seed, with no repeated pairs")
        seeds.add(seed)
        for shot in (reference, cached):
            for name, shape, dtype in (
                ("pixels", (120, 30720, 16), "<f4"),
                ("words", (120, 128), "<u4"),
                ("view", (120, 16), "<f4"),
            ):
                data = shot[name]
                if data.shape != shape or data.dtype != np.dtype(dtype):
                    raise ValueError(f"Invalid {name} layout for seed {seed}")
        if not np.array_equal(reference["view"], cached["view"]):
            raise ValueError(f"Different reference and cache views for seed {seed}")


def _hit_mask(reference, cached, tick):
    a = reference["pixels"][tick, :, 3].view("<u4")
    b = cached["pixels"][tick, :, 3].view("<u4")
    hits = (b & CACHED) != 0
    if np.any(hits & (((b & ACCEPTED) == 0) | ((a & ACCEPTED) == 0))):
        raise ValueError(f"Cache hits on unpaired receiver pixels at tick {tick + 1}")
    return hits


def _paired_rgb(reference, cached, tick, hits):
    a = reference["pixels"][tick, hits, RADIANCE]
    b = cached["pixels"][tick, hits, RADIANCE]
    sample = np.stack((a, b), dtype=np.float64)
    if not np.isfinite(sample).all() or (sample < 0).any():
        raise ValueError(f"Nonfinite or negative receiver radiance at tick {tick + 1}")
    return sample


def _compare_phase(panel, pairs, start, end):
    by_seed = [_PhaseSums() for _ in pairs]
    common_count = common_ticks = 0
    seed_variance = np.zeros((2, 3))
    for tick in range(start - 1, end):
        hit_masks = []
        for (reference, cached), acc in zip(pairs, by_seed, strict=True):
            if cached["words"][tick, PATH_WORD] != READY_PATH:
                continue
            a_power = reference["words"][tick, POWER_WORD].view("<f4")
            b_power = cached["words"][tick, POWER_WORD].view("<f4")
            if not (a_power == b_power and np.isfinite(a_power) and a_power > 0.0):
                raise ValueError(f"Mismatched or invalid lamp power at tick {tick + 1}")
            acc.ready_ticks += 1
            hits = _hit_mask(reference, cached, tick)
            if not hits.any():
                acc.empty_ready_ticks += 1
                continue
            hit_masks.append(hits)
            points = cached["pixels"][tick, hits, :3]
            if not np.isfinite(points).all():
                raise ValueError(f"Nonfinite receiver position at tick {tick + 1}")
            sample = _paired_rgb(reference, cached, tick, hits)
            acc.add(sample, _spatial_bins(panel, points))

        # Estimate noise only on matching logical ticks and raster pixels
        # where every seed found a qualifying cache hit. Never treat spatial
        # brightness variation or the one-seed pilot as a noise estimate.
        if (len(pairs) > 1 and len(hit_masks) == len(pairs) and
                all(np.array_equal(row["view"][tick], pairs[0][0]["view"][tick])
                    for row, _ in pairs[1:])):
            common = np.logical_and.reduce(hit_masks)
            if common.any():
                sample = np.stack([_paired_rgb(a, b, tick, common) for a, b in pairs])
                seed_variance += sample.var(axis=0).sum(axis=1)
                common_count += int(common.sum())
                common_ticks += 1

    pooled = _PhaseSums()
    for acc in by_seed:
        pooled.merge(acc)
    seed_rows = []
    for (reference, _), acc in zip(pairs, by_seed, strict=True):
        seed_rows.append(dict(seed=int(reference["seed"]), **acc.summary(SEED_LIMIT_PCT)))
    bin_rows = []
    for i in range(BIN_COUNT**2):
        bin_rows.append(dict(
            u=i % BIN_COUNT, v=i // BIN_COUNT,
            **_compare_means(pooled.bin_count[i], pooled.bin_sum[i], BIN_LIMIT_PCT)))
    noise = {
        "common_pixels_times_ticks": common_count,
        "common_ticks": common_ticks,
        "reference_rms": None,
        "cache_rms": None,
    }
    if common_count:
        noise["reference_rms"], noise["cache_rms"] = (
            _rgb(np.sqrt(value / common_count)) for value in seed_variance)
    return {
        "start": start, "end": end, "pooled": pooled.summary(POOLED_LIMIT_PCT),
        "per_seed": seed_rows, "spatial_bins": bin_rows, "cross_seed_noise": noise,
    }


def _evaluate(phases):
    worst = {"pooled": None, "seed": None, "bin": None}
    worst_low = None
    low = dict(pooled=0, seed=0, bin=0)
    failures = []
    for phase in phases:
        groups = (("pooled", [phase["pooled"]]), ("seed", phase["per_seed"]),
                  ("bin", phase["spatial_bins"]))
        for kind, rows in groups:
            for row in rows:
                identity = dict(kind=kind, start=phase["start"], end=phase["end"],
                                samples=row["samples"])
                identity.update({key: row[key] for key in ("seed", "u", "v") if key in row})
                if row["passed"] is False or (kind != "bin" and row["samples"] == 0):
                    failures.append(dict(identity, reason="error_limit" if row["samples"] else "no_hits"))
                low[kind] += row["channels"].count("low_signal_absolute")
                for index, (channel, pct) in enumerate(zip(CHANNELS, row["relative_error_pct"], strict=True)):
                    if pct is not None and (worst[kind] is None or pct > worst[kind]["pct"]):
                        worst[kind] = dict(identity, channel=channel, pct=pct)
                    if row["channels"][index] == "low_signal_absolute":
                        value = row["absolute_mean_error"][index]
                        if worst_low is None or value > worst_low["absolute_mean_error"]:
                            worst_low = dict(identity, channel=channel, absolute_mean_error=value)
    result = {
        "passed": not failures,
        "failures": failures,
        "low_signal_channels": low,
        "worst_low_signal": worst_low,
        "empty_spatial_bins": sum(
            row["samples"] == 0 for phase in phases for row in phase["spatial_bins"]),
    }
    for kind, row in worst.items():
        result[f"worst_{kind}"] = row
        result[f"max_{kind}_pct"] = row["pct"] if row else None
    return result


def compare_quality(panel: str, pairs: list[tuple[dict, dict]], *, lit_phases=LIT_PHASES) -> dict:
    """Compare scene-linear RGB only on ready, actually cached, paired pixels.

    Each pair contains a reference and a cache capture with pixels, words,
    seed and view. Reference means above SIGNAL_FLOOR use per-channel relative
    error. Lower means use the declared absolute limit without dividing by
    near-zero values. No-data spatial bins stay explicit and do not claim a
    pass. A lit phase missing all matched data from any seed fails.
    """
    if panel not in PANELS:
        raise ValueError(f"Unknown panel {panel!r}")
    _validate_pairs(pairs)
    if not lit_phases or not all(1 <= start <= end <= 120 for start, end in lit_phases):
        raise ValueError("A nonempty set of valid light phases is required")
    phases = [_compare_phase(PANELS[panel], pairs, start, end) for start, end in lit_phases]
    return {
        "panel": panel,
        "seeds": [int(a["seed"]) for a, _ in pairs],
        "thresholds": {
            "pooled_pct": POOLED_LIMIT_PCT, "seed_pct": SEED_LIMIT_PCT, "bin_pct": BIN_LIMIT_PCT,
            "signal_floor": SIGNAL_FLOOR, "low_signal_absolute_limit": LOW_SIGNAL_ABSOLUTE_LIMIT,
        },
        "phases": phases,
        **_evaluate(phases),
    }
