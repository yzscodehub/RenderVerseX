"""Fixed screen-space motion measurements in display Y (0..255), without gates.

Call measure(sequence, hold, masks)["regions"][roi]["modes"][mode].
All four modes must use the same ordered seeds, camera path and final pose.
The masks select final-pose pixels, not tracked surfaces in earlier frames.

endpointBias/MAE/P95: signed mean and absolute mean/95th percentile of
    motion end minus stationary hold, paired by seed and pixel.
flickerRMS: RMS of the sample standard deviation across seeds of frame
    increments. For two independent seeds this is RMS(delta A - delta B)
    divided by sqrt(2). Shared movement cancels, as do repeatable artifacts.
changeMAE/P95: absolute frame increments of the seed mean, including motion.
fullMAE/P95: absolute difference between seed means and the full-trace mode
    across all frames. endpointFullMAE and holdFullMAE isolate the last
    moving frame and stationary pose. Full-trace output is a comparator.

These are display differences, not proof of ghosting or linear light errors.
"""
import numpy as np


MODES = ("ssr", "hybrid", "full", "off")
Y = np.array([0.2126, 0.7152, 0.0722], dtype=np.float64)


def _validate(sequence, hold, masks):
    for group in (sequence, hold):
        if not isinstance(group, dict) or set(group) != set(MODES):
            raise ValueError("Expected ssr, hybrid, full and off captures")
    first = sequence["full"]
    if not isinstance(first, np.ndarray) or first.ndim != 5:
        raise ValueError("Expected sequence [seed, frame, height, width, RGB]")
    seeds, frames, height, width, channels = first.shape
    if seeds < 2 or frames < 3 or min(height, width) < 1 or channels != 3:
        raise ValueError("Need at least two seeds, three frames and nonempty RGB")
    if not isinstance(masks, dict) or not masks:
        raise ValueError("Expected at least one named ROI")
    for name, mask in masks.items():
        if not isinstance(name, str) or not name.strip() or not isinstance(mask, np.ndarray) or \
                mask.shape != (height, width) or mask.dtype != np.bool_ or not mask.any():
            raise ValueError("Expected a nonempty named boolean mask matching the sensor")
    for label, group, shape in (("sequence", sequence, first.shape),
                                ("hold", hold, (seeds, height, width, channels))):
        for key, rgb in group.items():
            if not isinstance(rgb, np.ndarray) or rgb.dtype != np.float32 or rgb.shape != shape:
                raise ValueError(f"{label}.{key} requires float32 RGB {shape}")
            # Both comparisons fail closed on NaN. Avoid a full-frame boolean copy.
            if not (rgb.min() >= 0 and rgb.max() <= 255):
                raise ValueError(f"{label}.{key} requires finite RGB in [0, 255]")
    return seeds, frames, height, width


def _luma(rgb, mask):
    # Boolean indexing preserves the leading seed and optional time axes.
    return np.einsum("...c,c->...", rgb[..., mask, :], Y)


def _metrics(moving, stationary, full, full_hold):
    residual = moving[:, -1] - stationary
    absolute = np.abs(residual)
    increments = np.diff(moving, axis=1)
    # For N seeds the sample variance equals the mean squared pairwise
    # difference divided by two, without constructing O(N^2) pairs.
    noise_power = np.var(increments, axis=0, ddof=1)
    changes = np.abs(increments.mean(axis=0))
    gap = np.abs(moving.mean(axis=0) - full)
    return {
        "endpointBias": float(residual.mean()),
        "endpointMAE": float(absolute.mean()),
        "endpointP95": float(np.percentile(absolute, 95)),
        "flickerRMS": float(np.sqrt(noise_power.mean())),
        "changeMAE": float(changes.mean()),
        "changeP95": float(np.percentile(changes, 95)),
        "fullMAE": float(gap.mean()),
        "fullP95": float(np.percentile(gap, 95)),
        "endpointFullMAE": float(gap[-1].mean()),
        "holdFullMAE": float(np.abs(stationary.mean(axis=0) - full_hold).mean()),
    }


def measure(sequence, hold, masks):
    """Return JSON scalars for [S,F,H,W,3], [S,H,W,3] and named [H,W] masks."""
    seeds, frames, height, width = _validate(sequence, hold, masks)
    regions = {}
    for name, mask in masks.items():
        full = _luma(sequence["full"], mask).mean(axis=0)
        full_hold = _luma(hold["full"], mask).mean(axis=0)
        modes = {}
        for key in MODES:
            modes[key] = _metrics(_luma(sequence[key], mask), _luma(hold[key], mask),
                                  full, full_hold)
        regions[name] = {"pixels": int(mask.sum()), "modes": modes}
    return {"seeds": seeds, "frames": frames, "width": width, "height": height,
            "units": "display Y (0..255)", "regions": regions}
