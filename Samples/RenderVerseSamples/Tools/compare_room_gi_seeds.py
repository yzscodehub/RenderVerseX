#!/usr/bin/env python3
"""Measure cross-seed display noise in paired authored-room beauty captures.

Requires NumPy and Pillow. Each input directory is one CaptureRealScenes.ps1
run with explicit RoomGISeed and RoomExposureEV100. The original PPM files
are the measurement inputs; the optional PNG is a preview only.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import hashlib
from io import BytesIO
import json
import math
from pathlib import Path
from typing import Any

import numpy as np
from PIL import Image, ImageDraw

from showcase_asset_identity import asset_location


STEM = "authored-living-room-deferred"
# Fractions of the fixed hero image, with origin at the top left. These
# rectangles avoid the table, sofa, and white glass, and are fixed for both arms.
ROIS = {
    "floor_reflection": {
        "left_of_table": (0.410, 0.760, 0.458, 0.960),
        "right_of_table": (0.650, 0.755, 0.735, 0.960),
        "foreground": (0.465, 0.895, 0.645, 0.960),
    },
    "window_frame": {
        "left_jamb": (0.213, 0.235, 0.233, 0.545),
        "center_arch_jamb": (0.430, 0.412, 0.442, 0.566),
        "right_arch_jamb": (0.604, 0.375, 0.612, 0.556),
    },
}
ROI_COLORS = {"floor_reflection": "#44e0f7", "window_frame": "#ff6694"}
# The fixed DX12 beauty recipe writes the ToneMapping.hlsl power-encoded
# display values with the default gamma. The PPM writer copies their RGB8
# bytes directly, so use the inverse of that power transfer.
DISPLAY_GAMMA = 2.2
DISPLAY_TO_LINEAR = (np.arange(256, dtype=np.float32) / 255.0) ** DISPLAY_GAMMA


def require(condition: bool, message: str) -> None:
    if not condition:
        raise ValueError(message)


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def bound_file(path: Path, expected: str) -> bytes:
    data = path.read_bytes()
    require(sha256(data) == expected.lower(), f"{path}: capture hash does not match study")
    return data


@dataclass(frozen=True)
class Capture:
    path: Path
    seed: int
    settings: dict[str, Any]
    executable_sha256: str
    shaders: dict[str, str]
    result: dict[str, Any]
    report: dict[str, Any]

    def load_image(self) -> Image.Image:
        path = self.path / f"{STEM}.ppm"
        with Image.open(BytesIO(bound_file(path, self.result["imageSha256"]))) as image:
            extent = (self.settings["width"], self.settings["height"])
            require(image.format == "PPM" and image.mode == "RGB" and image.size == extent,
                    f"{path}: expected an RGB PPM of the reported extent {extent}")
            return image.copy()

    def evidence(self) -> dict[str, Any]:
        diagnostics = self.report["renderDiagnostics"]
        return {
            "directory": str(self.path),
            "image_sha256": self.result["imageSha256"].lower(),
            "report_sha256": self.result["reportSha256"].lower(),
            "diffuse_gi_rays": diagnostics["diffuseGIRays"],
            "lit_reflection_rays": diagnostics["litReflectionRays"],
        }


def read_capture(directory: Path) -> Capture:
    directory = directory.resolve()
    study = json.loads((directory / "study.json").read_bytes())
    require(study["schema"] == "RVX.RealSceneStudy" and study["schemaVersion"] == 1,
            f"{directory}: unsupported study schema")
    require(study["roomGI"] is True and study["roomGIView"] == "beauty" and study["probe"] == "none",
            f"{directory}: expected room GI beauty with no probe")
    require(len(study["results"]) == 1, f"{directory}: expected a single fixed-room capture")
    result = study["results"][0]
    report = json.loads(bound_file(directory / f"{STEM}.json", result["reportSha256"]))
    native = json.loads(bound_file(directory / f"{STEM}-native.json", result["nativeSha256"]))
    receipt = report["visualContractReceipt"]
    execution = receipt["renderExecutionReceipt"]
    postprocess = execution["postProcess"]
    diagnostics = report["renderDiagnostics"]
    require(report["pass"] is True and report["validationRunId"] == result["runId"] and
            report["sampleName"] == result["scene"] == "authored-living-room" and
            report["backend"] == "dx12" and report["actualRenderPath"] == "direct" and
            receipt["cameraBookmarkId"] == "hero" and
            receipt["requestedPipeline"] == receipt["observedPipeline"] == result["pipeline"] == "deferred" and
            execution["resolvedRecipe"] == "deferred" and execution["succeeded"] is True and
            execution["presented"] is True and postprocess["taaExecuted"] is True and
            postprocess["storedOutputColorDomain"] == "display-encoded-ldr" and
            postprocess["finalOutputFormat"] == "bgra8-unorm" and
            postprocess["toneMappingTransfer"] == "scene-linear-to-display-encoded" and
            postprocess["exposureMode"] == "manual-ev100" and
            execution["build"]["sourceCommit"] == study["sourceCommit"] and not report["fallbackReasons"],
            f"{directory}: capture did not present the required fixed DX12 Deferred beauty")
    require(native["passed"] is True and native["readComplete"] is True and
            native["debugLayerEnabled"] is True and
            all(native[name] == 0 for name in ("warningCount", "errorCount", "corruptionCount")),
            f"{directory}: failed DX12 debug queue evidence")
    require(diagnostics["diffuseGIRequested"] is True and diagnostics["diffuseGICompleted"] is True and
            diagnostics["diffuseGIInvalidSamples"] == 0 and diagnostics["diffuseGIRays"] > 0 and
            diagnostics["litReflectionRays"] > 0 and
            diagnostics["diffuseGIHistorySampled"] is True and diagnostics["diffuseGIHistoryCommitted"] is True and
            diagnostics["diffuseGIFrameSequence"] == diagnostics["diffuseGIHistoryFrameSequence"] ==
            report["presentedFrameSequence"], f"{directory}: missing GI, reflection, or history evidence")
    require(report["width"] == study["width"] and report["height"] == study["height"] and
            receipt["captureTick"] == study["captureTick"], f"{directory}: inconsistent extent or capture tick")
    seed = receipt["deterministicSeed"]
    require(type(seed) is int and 1 <= seed <= 0xFFFFFFFF and
            seed == study["roomGISeed"] == result["deterministicSeed"],
            f"{directory}: effective seed must match the explicitly requested seed")
    exposure = study["roomExposureEV100"]
    require(type(exposure) in (int, float) and math.isfinite(exposure), f"{directory}: explicit exposure required")
    settings = {
        "width": report["width"], "height": report["height"], "capture_tick": receipt["captureTick"],
        "camera": receipt["cameraBookmarkId"], "exposure_ev100": exposure,
        "current_jitter_pixels": postprocess["currentJitterPixels"],
        "previous_jitter_pixels": postprocess["previousJitterPixels"],
        "fixed_time": [receipt["fixedTimeNumerator"], receipt["fixedTimeDenominator"]],
        "quality": receipt["quality"], "backend": report["backend"], "submission": report["actualRenderPath"],
        "pipeline": execution["resolvedRecipe"], "catalog_sha256": result["catalogSha256"].lower(),
        "asset_location": asset_location(report, result.get("catalog")),
        "scenario_manifest_sha256": receipt["manifestContentSha256"].lower(),
    }
    if study.get("roomGISamplesPerPixel") is not None:
        settings["samples_per_pixel"] = study["roomGISamplesPerPixel"]
    shaders = {item["path"]: item["sha256"].lower() for item in study["shaders"]}
    require(bool(shaders) and len(shaders) == len(study["shaders"]),
            f"{directory}: invalid cooked shader inventory")
    return Capture(directory, seed, settings, study["executableSha256"].lower(), shaders, result, report)


def read_arm(paths: list[Path]) -> dict[int, Capture]:
    captures: dict[int, Capture] = {}
    for path in paths:
        capture = read_capture(path)
        require(capture.seed not in captures, f"{path}: duplicate seed {capture.seed}")
        if captures:
            first = next(iter(captures.values()))
            require(capture.settings == first.settings and capture.shaders == first.shaders and
                    capture.executable_sha256 == first.executable_sha256,
                    f"{path}: settings, executable, or shader bytes changed within the same arm")
        captures[capture.seed] = capture
    return dict(sorted(captures.items()))


def luminance(image: Image.Image) -> np.ndarray:
    rgb = np.asarray(image, dtype=np.uint8)
    return (0.2126 * DISPLAY_TO_LINEAR[rgb[..., 0]] +
            0.7152 * DISPLAY_TO_LINEAR[rgb[..., 1]] +
            0.0722 * DISPLAY_TO_LINEAR[rgb[..., 2]])


def moments(arm: dict[int, Capture], masks: dict[str, np.ndarray]) -> tuple[np.ndarray, np.ndarray, list[np.ndarray]]:
    # Welford's recurrence avoids a cancellation-prone E[x²]-E[x]² and avoids
    # stacking every full-resolution seed frame in memory for the variance.
    width = next(iter(arm.values())).settings["width"]
    height = next(iter(arm.values())).settings["height"]
    mean = np.zeros((height, width), dtype=np.float32)
    m2 = np.zeros_like(mean)
    region_means = []
    for count, capture in enumerate(arm.values(), 1):
        with capture.load_image() as image:
            sample = luminance(image)
        delta = sample - mean
        mean += delta / count
        m2 += delta * (sample - mean)
        region_means.append(np.array([sample[mask].mean(dtype=np.float64) for mask in masks.values()]))
    return mean, np.maximum(m2 / (len(arm) - 1), 0.0), region_means


def rect_pixels(rect: tuple[float, ...], width: int, height: int) -> tuple[int, int, int, int]:
    x0, y0, x1, y1 = rect
    return round(x0 * width), round(y0 * height), round(x1 * width), round(y1 * height)


def roi_masks(width: int, height: int) -> tuple[dict[str, np.ndarray], dict[str, np.ndarray]]:
    groups = {}
    regions = {}
    for group, patches in ROIS.items():
        mask = np.zeros((height, width), dtype=bool)
        groups[group] = mask
        regions[group] = mask
        for name, rect in patches.items():
            x0, y0, x1, y1 = rect_pixels(rect, width, height)
            require(x1 > x0 and y1 > y0, f"Empty ROI {group}/{name} at {width}×{height}")
            region = np.zeros_like(mask)
            region[y0:y1, x0:x1] = True
            regions[f"{group}/{name}"] = region
            mask[y0:y1, x0:x1] = True
    return groups, regions


def summarize(mask: np.ndarray, baseline_mean: np.ndarray, baseline_variance: np.ndarray,
              candidate_mean: np.ndarray, candidate_variance: np.ndarray,
              paired_means: list[float]) -> dict[str, Any]:
    b = baseline_variance[mask]
    c = candidate_variance[mask]
    baseline_rms = math.sqrt(b.mean(dtype=np.float64))
    candidate_rms = math.sqrt(c.mean(dtype=np.float64))
    before = float(baseline_mean[mask].mean(dtype=np.float64))
    after = float(candidate_mean[mask].mean(dtype=np.float64))
    return {
        "pixel_count": int(b.size),
        "baseline_noise_rms": baseline_rms,
        "candidate_noise_rms": candidate_rms,
        "noise_rms_reduction_percent": 100.0 * (1.0 - candidate_rms / baseline_rms) if baseline_rms else None,
        "variance_reduction_percent": 100.0 * (1.0 - (candidate_rms / baseline_rms) ** 2) if baseline_rms else None,
        "baseline_pixel_noise_p95": float(np.quantile(np.sqrt(b), 0.95)),
        "candidate_pixel_noise_p95": float(np.quantile(np.sqrt(c), 0.95)),
        "fraction_of_pixels_with_lower_variance": float(np.mean(c < b)),
        "baseline_mean_luminance": before,
        "candidate_mean_luminance": after,
        "mean_luminance_change": after - before,
        "mean_luminance_change_percent": (after - before) * 100.0 / before if before else None,
        "paired_mean_luminance_changes": paired_means,
    }


def preview_image(baseline: Capture, candidate: Capture, baseline_variance: np.ndarray,
                  candidate_variance: np.ndarray, scale: float) -> Image.Image:
    width = 640
    height = round(width * baseline.settings["height"] / baseline.settings["width"])
    margin = 12
    title = 28
    canvas = Image.new("RGB", (2 * width + 3 * margin, 2 * height + 3 * margin + 2 * title), "#151923")
    draw = ImageDraw.Draw(canvas)
    for i, (label, frame, variance) in enumerate((
        ("Baseline", baseline, baseline_variance), ("Candidate", candidate, candidate_variance)
    )):
        x = margin + i * (width + margin)
        y = margin + title
        draw.text((x, margin), f"{label}  |  Beauty, seed {frame.seed}", fill="white")
        with frame.load_image() as original:
            beauty = original.resize((width, height), Image.Resampling.LANCZOS)
        roi_draw = ImageDraw.Draw(beauty)
        for group, patches in ROIS.items():
            for rect in patches.values():
                roi_draw.rectangle(rect_pixels(rect, width, height), outline=ROI_COLORS[group], width=2)
        canvas.paste(beauty, (x, y))
        noise_y = y + height + margin + title
        draw.text((x, noise_y - title), f"Across-seed luma standard deviation  |  black 0, white {scale:.4f}", fill="white")
        normalized = np.clip(np.sqrt(variance) / scale, 0.0, 1.0)
        noise = Image.fromarray(np.round(normalized * 255).astype(np.uint8))
        noise = noise.resize((width, height), Image.Resampling.BOX).convert("RGB")
        roi_draw = ImageDraw.Draw(noise)
        for group, patches in ROIS.items():
            for rect in patches.values():
                roi_draw.rectangle(rect_pixels(rect, width, height), outline=ROI_COLORS[group], width=2)
        canvas.paste(noise, (x, noise_y))
    return canvas


def compare(baseline_paths: list[Path], candidate_paths: list[Path], preview: Path | None) -> dict[str, Any]:
    baseline, candidate = read_arm(baseline_paths), read_arm(candidate_paths)
    require(len(baseline) >= 2 and baseline.keys() == candidate.keys(),
            "Provide the same set of at least two distinct seeds for baseline and candidate")
    require({x.path for x in baseline.values()}.isdisjoint(x.path for x in candidate.values()),
            "Baseline and candidate must use different capture directories")
    first_baseline = next(iter(baseline.values()))
    first_candidate = next(iter(candidate.values()))
    settings = first_baseline.settings
    require(settings == first_candidate.settings, "Baseline and candidate capture settings do not match")
    require(first_baseline.executable_sha256 == first_candidate.executable_sha256,
            "Baseline and candidate must use the same executable")
    groups, regions = roi_masks(settings["width"], settings["height"])
    bmean, bvar, bpatch = moments(baseline, regions)
    cmean, cvar, cpatch = moments(candidate, regions)
    shifts = np.array(cpatch) - np.array(bpatch)
    metrics = {
        name: summarize(mask, bmean, bvar, cmean, cvar, shifts[:, index].tolist())
        for index, (name, mask) in enumerate(regions.items())
    }
    if len(baseline) >= 3:
        # A sensitivity check over paired seeds, not a pixel-wise confidence
        # interval. Pixels are correlated by the render's filters.
        by_region = {name: {} for name in groups}
        for seed in baseline:
            _, before, _ = moments({k: v for k, v in baseline.items() if k != seed}, groups)
            _, after, _ = moments({k: v for k, v in candidate.items() if k != seed}, groups)
            for name, mask in groups.items():
                before_rms = math.sqrt(float(before[mask].mean()))
                after_rms = math.sqrt(float(after[mask].mean()))
                by_region[name][str(seed)] = (
                    100.0 * (1.0 - after_rms / before_rms) if before_rms else None)
        for name, values in by_region.items():
            metrics[name]["noise_rms_reduction_percent_without_seed"] = values
    result = {
        "schema": "RVX.RoomGIPairedNoiseStudy", "schemaVersion": 1,
        "settings": settings, "paired_seeds": list(baseline),
        "method": "Sample variance (N-1) across independently seeded final RGB8 captures at each pixel, "
                  "after inverse gamma 2.2 and Rec.709 luminance. Noise RMS is the square root of the mean "
                  "of those variances in the fixed ROI. Paired mean changes use the same seed order.",
        "interpretation": "Display-output noise at the chosen capture tick, including the existing temporal "
                          "and spatial filters and RGB8 quantization. Region means measure brightness shift. "
                          "Pixels share filtering and are not independent experimental repetitions.",
        "roi_normalized_rectangles": ROIS,
        "regions": {name: metrics[name] for name in groups},
        "subregions": {name: values for name, values in metrics.items() if name not in groups},
        "baseline": {
            "executable_sha256": first_baseline.executable_sha256,
            "captures": [c.evidence() for c in baseline.values()],
        },
        "candidate": {
            "executable_sha256": first_candidate.executable_sha256,
            "captures": [c.evidence() for c in candidate.values()],
        },
        "changed_cooked_shaders": [
            name for name in sorted(first_baseline.shaders.keys() | first_candidate.shaders.keys())
            if first_baseline.shaders.get(name) != first_candidate.shaders.get(name)
        ],
    }
    if preview is not None:
        combined = np.logical_or.reduce(list(groups.values()))
        scale = max(float(np.quantile(np.concatenate((np.sqrt(bvar[combined]), np.sqrt(cvar[combined]))), 0.99)),
                    1e-6)
        result["preview"] = {"path": str(preview), "white_noise_std": scale, "seed": first_baseline.seed}
        with preview.open("xb") as output:
            preview_image(first_baseline, first_candidate, bvar, cvar, scale).save(output, format="PNG")
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", nargs="+", type=Path, required=True)
    parser.add_argument("--candidate", nargs="+", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--preview", type=Path)
    args = parser.parse_args()
    try:
        require(not args.output.exists(), f"Report already exists: {args.output}")
        if args.preview is not None:
            require(args.output.resolve() != args.preview.resolve(), "Report and preview paths must differ")
        result = compare(args.baseline, args.candidate, args.preview)
        with args.output.open("x", encoding="utf-8", newline="\n") as output:
            json.dump(result, output, indent=2, allow_nan=False)
            output.write("\n")
    except (KeyError, TypeError, ValueError, OSError) as error:
        parser.exit(1, f"Room GI comparison failed: {error}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
