"""Screen-space recovery comparisons against the same view with accumulated history.

Inputs are matching RGB8 presentations, not individual irradiance buffers.
The caller binds the pose, geometry, jitter phase, exposure, seed and capture.
The warm image is a noisy real-time comparator, not physical ground truth.
Changes to the diffuse estimate can also affect downstream SSR and TAA.

All errors use display Y without linearization. bias is arm minus warm.
mae, rms, p95 and peak describe absolute pixel errors. gradientMAE compares
signed forward differences; gradientRMS is the arm's gradient magnitude RMS.
gradientGain = sum(armGradient * warmGradient) / sum(warmGradient ** 2).
One denotes equal projected contrast, zero a lost edge, negative a reversal.
Strong gradients are nonzero warm differences at or above the ROI's 90th
percentile of absolute differences. Ties are included. No acceptance gates.
"""
import numpy as np


Y = np.array([.2126, .7152, .0722], dtype=np.float64)


def windows(event):
    """Half-open x, y, width, height at native 2560x1440, for post-event poses only.

    Hero after the table translation and the fixed tour key 120 are separate
    compositions. Coordinates were chosen on the archived DX12 tick 118 views
    (spec-table-dx/object and spec-guard-dx/cut), without candidate imagery.
    """
    if event in ("object", "warmobject"):
        return dict(ceiling=(1060, 44, 220, 94), wall=(1364, 484, 144, 364),
                    sofa=(2060, 963, 186, 102), hearth=(742, 1012, 148, 78),
                    mirrorEdge=(854, 336, 76, 382), table=(800, 836, 462, 108),
                    windowEdge=(1072, 482, 76, 348), tableFoot=(864, 1032, 334, 196),
                    leftGloss=(1100, 1130, 144, 128), rightGloss=(1610, 1130, 126, 144))
    if event in ("cut", "mark", "warmcut"):
        return dict(ceiling=(1040, 48, 380, 176), wall=(1380, 474, 140, 226),
                    sofa=(2130, 1000, 180, 120), hearth=(730, 1070, 214, 82),
                    mirrorEdge=(890, 360, 55, 396), table=(1180, 896, 530, 134),
                    windowEdge=(1090, 492, 60, 365), tableFoot=(1410, 1180, 140, 140),
                    leftGloss=(1140, 1180, 115, 140), rightGloss=(1660, 1180, 132, 140))
    raise ValueError("Unknown recovery event")


def _luma(image):
    if (not isinstance(image, np.ndarray) or image.ndim != 3 or image.shape[-1] != 3 or
            not image.size or image.dtype not in (np.uint8, np.float32) or
            not (image.min() >= 0 and image.max() <= 255)):
        raise ValueError("Expected nonempty finite uint8/float32 RGB in [0,255]")
    return np.einsum("...c,c->...", image, Y)


def _gradients(image, horizontal, vertical):
    # Both endpoints must belong to the same mask. Do not connect separate
    # runs of selected pixels or the right and left edges of adjacent rows.
    return np.concatenate((np.diff(image, axis=1)[horizontal], np.diff(image, axis=0)[vertical]))


def _rms(values):
    return float(np.sqrt(np.mean(values * values))) if values.size else None


def _detail(arm, ref):
    if not ref.size:
        return None, None
    power = np.sum(ref * ref)
    gain = float(np.sum(arm * ref) / power) if power else None
    return float(np.mean(np.abs(arm - ref))), gain


def _region(images, mask):
    # Crop the working set, retaining holes and the native pixel spacing.
    rows = np.flatnonzero(mask.any(axis=1))
    cols = np.flatnonzero(mask.any(axis=0))
    box = np.s_[rows[0]:rows[-1]+1, cols[0]:cols[-1]+1]
    roi = mask[box]
    horizontal = roi[:, 1:] & roi[:, :-1]
    vertical = roi[1:] & roi[:-1]
    warm = images["warm"][box]
    ref = _gradients(warm, horizontal, vertical)
    magnitude = np.abs(ref)
    threshold = float(np.percentile(magnitude, 90)) if ref.size else None
    strong = (magnitude > 0) & (magnitude >= threshold) if ref.size else np.zeros(0, bool)
    reference_edges = ref[strong]
    result = dict(pixels=int(roi.sum()), edges=int(ref.size), strongEdges=int(strong.sum()),
                  strongThreshold=threshold, warmGradientRMS=_rms(ref),
                  strongWarmGradientRMS=_rms(reference_edges), warmMean=float(warm[roi].mean()))
    for key in ("base", "candidate"):
        image = images[key][box]
        residual = image[roi] - warm[roi]
        absolute = np.abs(residual)
        grad = _gradients(image, horizontal, vertical)
        mae, gain = _detail(grad, ref)
        strong_mae, strong_gain = _detail(grad[strong], reference_edges)
        result[key] = dict(mae=float(absolute.mean()), rms=_rms(residual), bias=float(residual.mean()),
                           p95=float(np.percentile(absolute, 95)), peak=float(absolute.max()),
                           gradientMAE=mae, gradientRMS=_rms(grad), gradientGain=gain,
                           strongGradientMAE=strong_mae, strongGradientGain=strong_gain)
    return result


def measure(base, candidate, warm, masks):
    """Return JSON-ready metrics. Undefined gradient measurements are None."""
    images = dict(base=_luma(base), candidate=_luma(candidate), warm=_luma(warm))
    if len({a.shape for a in images.values()}) != 1:
        raise ValueError("Mismatched sensor extents")
    if not isinstance(masks, dict) or not masks:
        raise ValueError("Provide named masks")
    height, width = images["warm"].shape
    regions = {}
    for name, mask in masks.items():
        if (not isinstance(name, str) or not name.strip() or not isinstance(mask, np.ndarray) or
                mask.shape != (height, width) or mask.dtype != np.bool_ or not mask.any()):
            raise ValueError("Expected a nonempty named boolean ROI matching the sensor")
        regions[name] = _region(images, mask)
    return dict(height=height, width=width, units="display Y (0..255)",
                reference="same-view accumulated real-time presentation, not physical ground truth",
                regions=regions)
