"""Gate-free statistics for paired captures. All samples must be co-registered.

measure(sequence, hold, masks)["regions"][roi]["modes"][arm] uses display Y.
The final-pose ROI is a fixed screen window. Only horizontal/vertical pairs
inside it contribute to gradients. Do not flatten separated pixels into a row.

* endpointBias/MAE/P95 use the signed moving-minus-hold difference paired by
  seed and pixel (absolute values for MAE/P95). endpointMeanMAE/P95 take the
  seed mean first. endpointCrossPower is the spatial mean product of residuals
  from distinct seeds (Y squared). It estimates repeatable residual energy
  under independent seed noise, can be negative and does not prove ghosting.
* changeMAE/P95 use adjacent-frame increments of the seed mean, including
  motion. flickerRMS uses the sample variance of those increments across
  seeds, then averages over pixels and time before taking the square root.
* fullMAE/P95 compare seed means with full trace across the sequence.
  endpointFullMAE and holdFullMAE isolate the two final-pose comparisons.
* gradientMAE compares signed differences of seed means with full trace.
  gradientGain projects them onto full gradients, so a blurred edge loses
  gain and a reversed edge changes sign. gradientByFrame reports these for
  each frame. crossSeedGradientGain excludes same-seed products from both
  numerator and denominator to reduce correlated sampling-noise bias.
  Full trace is itself noisy. Inspect crossSeedFullPower before using the ratio.

linear(raw, filtered, mask) expects nonnegative HDR RGB in a common exposure.
noiseRMS is the RMS across-seed sample deviation in Y. meanY, p95Y and peakY
describe the seed-mean image. samplePeakY also reports isolated spikes.
biasY and absolute errors compare filtered minus raw seed means. dark and
bright use the same raw-derived pixels in both arms, including boundary ties.
No field uses a relative error floor or an inferred acceptance threshold.
"""
import numpy as np


Y = np.array([0.2126, 0.7152, 0.0722], dtype=np.float64)


def _require(ok, message):
    if not ok:
        raise ValueError(message)


def _rgb(image, shape, display):
    _require(isinstance(image, np.ndarray) and image.dtype == np.float32 and
             image.shape == shape and shape[-1] == 3 and min(shape) > 0,
             f"Expected nonempty float32 RGB of shape {shape}")
    _require(image.min() >= 0 and (image.max() <= 255 if display else np.isfinite(image.max())),
             "Invalid display RGB8 range" if display else "Invalid nonnegative HDR input")


def _mask(mask, shape):
    _require(isinstance(mask, np.ndarray) and mask.dtype == np.bool_ and
             mask.shape == shape and mask.any(), "Expected a nonempty boolean ROI matching the sensor")


def _luma(image, mask):
    return np.einsum("...c,c->...", image[..., mask, :], Y)


def _absolute(row, prefix, residual):
    values = np.abs(residual)
    row[prefix + "MAE"] = float(values.mean())
    row[prefix + "P95"] = float(np.percentile(values, 95))


def _cross(a, b):
    # mean over all ordered distinct-seed products without constructing S*S arrays.
    count = a.shape[0]
    return float(np.mean(a * ((b.sum(axis=0) - b) / (count - 1))))


def _edges(mask):
    # Map original 2D neighbors into the compact ROI vector in C order.
    indices = np.empty(mask.shape, dtype=np.intp)
    indices[mask] = np.arange(mask.sum())
    horizontal = mask[:, :-1] & mask[:, 1:]
    vertical = mask[:-1] & mask[1:]
    starts = np.concatenate((indices[:, :-1][horizontal], indices[:-1][vertical]))
    ends = np.concatenate((indices[:, 1:][horizontal], indices[1:][vertical]))
    return starts, ends


def _gradient(row, moving, full, edges):
    start, end = edges
    omitted = row["omitted"]
    if not len(start):
        for key in ("gradientMAE", "gradientGain", "gradientByFrame",
                    "crossSeedFullPower", "crossSeedGradientGain"):
            omitted[key] = "no adjacent ROI pixels"
        return
    # Accumulate by frame to keep edge storage independent of sequence length.
    frames = []
    xy = xx = independent_xy = independent_xx = 0.0
    for t in range(moving.shape[1]):
        ref = full[:, t, end] - full[:, t, start]
        arm = moving[:, t, end] - moving[:, t, start]
        x, y = ref.mean(axis=0), arm.mean(axis=0)
        numerator, denominator = float(np.mean(x * y)), float(np.mean(x * x))
        entry = {"frameIndex": t, "gradientMAE": float(np.abs(y - x).mean())}
        if denominator > 0:
            entry["gradientGain"] = numerator / denominator
        else:
            entry["omitted"] = {"gradientGain": "flat full trace"}
        frames.append(entry)
        xy += numerator
        xx += denominator
        if moving.shape[0] > 1:
            independent_xy += _cross(arm, ref)
            independent_xx += _cross(ref, ref)
    row["gradientByFrame"] = frames
    row["gradientMAE"] = sum(f["gradientMAE"] for f in frames) / len(frames)
    if xx > 0:
        row["gradientGain"] = xy / xx
    else:
        omitted["gradientGain"] = "flat full trace"
    if moving.shape[0] > 1:
        row["crossSeedFullPower"] = independent_xx / len(frames)
        if independent_xx > 0:
            row["crossSeedGradientGain"] = independent_xy / independent_xx
        else:
            omitted["crossSeedGradientGain"] = "nonpositive cross-seed full gradient power"
    else:
        omitted["crossSeedGradientGain"] = omitted["crossSeedFullPower"] = "need two seeds"


def _motion(moving, stationary, full, full_hold, edges):
    seeds, frames = moving.shape[:2]
    residual = moving[:, -1] - stationary
    gap = moving.mean(axis=0) - full.mean(axis=0)
    missing = {}
    row = dict(endpointBias=float(residual.mean()), endpointFullMAE=float(np.abs(gap[-1]).mean()),
               holdFullMAE=float(np.abs(stationary.mean(axis=0) - full_hold).mean()), omitted=missing)
    _absolute(row, "endpoint", residual)
    _absolute(row, "endpointMean", residual.mean(axis=0))
    _absolute(row, "full", gap)
    if seeds > 1:
        row["endpointCrossPower"] = _cross(residual, residual)
    else:
        missing["endpointCrossPower"] = "need two seeds"
    if frames > 1:
        delta = np.diff(moving, axis=1)
        _absolute(row, "change", delta.mean(axis=0))
        if seeds > 1:
            row["flickerRMS"] = float(np.sqrt(np.var(delta, axis=0, ddof=1).mean()))
    else:
        missing["changeMAE"] = missing["changeP95"] = "need two frames"
    if frames < 2 or seeds < 2:
        missing["flickerRMS"] = "need two seeds and two frames"
    _gradient(row, moving, full, edges)
    return row


def measure(sequence, hold, masks):
    """Input dictionaries hold [S,F,H,W,3], [S,H,W,3] and named [H,W] masks."""
    _require(isinstance(sequence, dict) and isinstance(hold, dict) and
             set(sequence) == set(hold) and {"raw", "filtered", "full"} <= set(sequence) and
             all(isinstance(k, str) and k.strip() for k in sequence), "Mismatched or missing capture modes")
    first = sequence["full"]
    _require(isinstance(first, np.ndarray) and first.ndim == 5, "Expected a five-dimensional sequence")
    seeds, frames, height, width, _ = first.shape
    for key in sequence:
        _rgb(sequence[key], first.shape, True)
        _rgb(hold[key], (seeds, height, width, 3), True)
    _require(isinstance(masks, dict) and masks, "Expected named ROIs")
    regions = {}
    for name, mask in masks.items():
        _require(isinstance(name, str) and name.strip(), "Expected an ROI name")
        _mask(mask, (height, width))
        edges = _edges(mask)
        full = _luma(first, mask)
        full_hold = _luma(hold["full"], mask).mean(axis=0)
        modes = {}
        for key in sequence:
            moving = full if key == "full" else _luma(sequence[key], mask)
            modes[key] = _motion(moving, _luma(hold[key], mask), full, full_hold, edges)
        regions[name] = dict(pixels=int(mask.sum()), edges=int(edges[0].size), modes=modes)
    return dict(seeds=seeds, frames=frames, width=width, height=height,
                units="display Y (0..255)", regions=regions)


def _hdr_region(raw, filtered):
    result = {"pixels": int(raw.shape[1]), "omitted": {}}
    for name, values in (("raw", raw), ("filtered", filtered)):
        image = values.mean(axis=0)
        row = dict(meanY=float(image.mean()), p95Y=float(np.percentile(image, 95)),
                   peakY=float(image.max()), samplePeakY=float(values.max()))
        if len(values) > 1:
            row["noiseRMS"] = float(np.sqrt(np.var(values, axis=0, ddof=1).mean()))
        else:
            result["omitted"][name + ".noiseRMS"] = "need two seeds"
        result[name] = row
    shift = filtered.mean(axis=0) - raw.mean(axis=0)
    absolute = np.abs(shift)
    result.update(biasY=float(shift.mean()), maeY=float(absolute.mean()),
                  p95AbsY=float(np.percentile(absolute, 95)), peakAbsY=float(absolute.max()))
    return result


def linear(raw, filtered, mask):
    """Paired linear HDR [S,H,W,3] with one [H,W] ROI. Inputs retain their units."""
    _require(isinstance(raw, np.ndarray) and raw.ndim == 4, "Expected HDR [seed,height,width,RGB]")
    _rgb(raw, raw.shape, False)
    _rgb(filtered, raw.shape, False)
    _mask(mask, raw.shape[1:3])
    a, b = _luma(raw, mask), _luma(filtered, mask)
    mean = a.mean(axis=0)
    low, high = np.percentile(mean, [50, 95])
    result = _hdr_region(a, b)
    result.update(seeds=len(a), units="linear Y", darkMaxY=float(low), brightMinY=float(high))
    for name, selection in (("dark", mean <= low), ("bright", mean >= high)):
        result[name] = _hdr_region(a[:, selection], b[:, selection])
    return result
