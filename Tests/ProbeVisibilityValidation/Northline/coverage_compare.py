"""End-to-end comparisons for static Northline coverage, including rejected candidates."""
import argparse
import json
from pathlib import Path
import re

import numpy as np

from analyze import stats
from coverage_audit import capture
from coverage_metrics import LIT_PHASES, compare_quality
from coverage_projection import ACCEPTED, CACHED, PANELS, SLOT_MASK, _witness_slots
from coverage_suite import SEEDS
from run import COVERAGE_HOME as HOME, digest


def flags(block):
    return block[..., 3].view("<u4")


def require_matched(a, b):
    for key in ("panel", "seed", "host"):
        assert a["info"][key] == b["info"][key], f"unpaired {key}"
    assert np.array_equal(a["view"], b["view"]), "different jittered views"
    for columns in (8, slice(20, 32), slice(48, 54), slice(59, 63)):
        assert np.array_equal(a["words"][:, columns], b["words"][:, columns]), "different lighting or window"
    if b["pixels"] is None:
        return
    for x, y in zip(a["pixels"], b["pixels"], strict=True):
        assert np.array_equal(x[:, :3], y[:, :3]), "different world positions"
        assert np.array_equal(x[:, 4:12], y[:, 4:12]), "different normal, depth or material response"
        assert np.array_equal(flags(x) & ACCEPTED, flags(y) & ACCEPTED), "different receiver mask"
    # Each recording has already validated every accepted material against
    # the same real-scene anchors. Runtime slots may differ across processes.


def compare_methods(serial, split):
    """Identical samples, two floating-point summation orders."""
    require_matched(serial, split)
    assert serial["info"]["slices"] == 1 and split["info"]["slices"] == 8
    a, b = serial["words"], split["words"]
    common = a[:, 18] == b[:, 18]
    assert common.sum() >= 114
    assert np.array_equal(a[common, 32:48], b[common, 32:48]), "different actual ray counts"
    peak = 0.
    for x, y in zip(serial["pixels"][common], split["pixels"][common], strict=True):
        assert np.array_equal(flags(x) & CACHED, flags(y) & CACHED)
        left, right = x[:, 12:15], y[:, 12:15]
        assert np.allclose(left, right, atol=1.e-10, rtol=2.e-5), "split radiance mismatch"
        peak = max(peak, float(np.max(abs(left-right))))
    return dict(commonTicks=int(common.sum()), maxLinearError=peak,
                serialMs=stats(serial["ms"][common]), splitMs=stats(split["ms"][common]),
                finalImage=image_delta(serial, split))


def image_delta(a, b):
    def decode(path):
        payload = path.read_bytes()
        header = b"P6\n2560 1440\n255\n"
        assert payload.startswith(header)
        return np.frombuffer(payload, "u1", offset=len(header)).reshape(1440, 2560, 3).astype(np.int16)
    delta = abs(decode(a["ppm"]) - decode(b["ppm"]))
    p = PANELS[a["info"]["panel"]]
    x, y = p.origin
    w, h = p.size
    window = delta[y:y+h, x:x+w]
    pixels = np.any(delta, axis=2)
    changed = int(np.any(window, axis=2).sum())
    return dict(total=int(pixels.sum()), inWindow=changed, outside=int(pixels.sum())-changed,
                peak=int(delta.max()), windowPeak=int(window.max()), windowMean=float(window.mean()))


def check_fallback(reference, cache):
    require_matched(reference, cache)
    total = 0
    for a, b in zip(reference["pixels"], cache["pixels"], strict=True):
        fallback = (flags(b) >> 30) == 2
        assert np.array_equal(a[fallback, 12:16], b[fallback, 12:16]), "fallback changed the reference"
        total += int(fallback.sum())
    assert total == int(cache["words"][:, 58].sum())
    return total


def role_counts(panel, view, px):
    f = flags(px)
    accepted, cached, slots = (f & ACCEPTED) != 0, (f & CACHED) != 0, f & SLOT_MASK
    roles = _witness_slots(panel, view.reshape(4, 4).astype(float), accepted, slots)
    masks = {key: accepted & (slots == slot) for key, slot in roles.items()}
    if "enamel" in masks:
        masks["mount"] = accepted & ~masks["enamel"]
    if "joint" in masks:
        assert not (masks["joint"] & cached).any()
    return {k: np.array([v.sum(), (v & cached).sum()]) for k, v in masks.items()}


def footprint(panel, pairs):
    """Include direct fallbacks so a smaller mask cannot hide a worse image."""
    spec = PANELS[panel]
    phases = []
    for start, end in LIT_PHASES:
        roles = {}
        bins = np.zeros((16, 2), dtype=np.int64)
        sums = np.zeros((16, 2, 3))
        frames = 0
        for ref, trial in pairs:
            for i in range(start-1, end):
                if trial["words"][i, 18] != 1:
                    continue
                px = trial["pixels"][i]
                f = flags(px)
                accepted = (f & ACCEPTED) != 0
                for k, count in role_counts(spec, trial["view"][i], px).items():
                    roles[k] = roles.get(k, 0) + count
                pos = px[accepted, :3].astype(float) - np.array(spec.center)
                ij = np.floor((pos[:, spec.tangents]/spec.half_extent+1)*2).astype(int).clip(0, 3)
                cell = ij[:, 0] + 4*ij[:, 1]
                hit = (f[accepted] & CACHED) != 0
                bins[:, 0] += np.bincount(cell, minlength=16)
                bins[:, 1] += np.bincount(cell[hit], minlength=16)
                for arm, row in enumerate((ref, trial)):
                    rgb = row["pixels"][i, accepted, 12:15]
                    for channel in range(3):
                        sums[:, arm, channel] += np.bincount(cell, weights=rgb[:, channel], minlength=16)
                frames += 1
        assert frames and (bins[:, 0] > 0).all()
        # Guarded bins are still evaluated over every receiver, including
        # those crossing the raised joint, not just accepted cache hits.
        mean = sums / bins[:, :1, None]
        err = abs(mean[:, 0]-mean[:, 1])
        signal = mean[:, 0] > 1.e-7
        worst = float(100*np.max(err[signal]/mean[:, 0][signal], initial=0.))
        dark = float(np.max(err[~signal], initial=0.))
        phases.append(dict(start=start, end=end, warmFrames=frames,
                           roleReceiverAndCached={k: v.tolist() for k, v in roles.items()},
                           gridReceiverAndCached=bins.tolist(), worstBinPct=worst, darkMaxAbs=dark))
    return phases


def comparison(panel, pairs):
    fallback = [check_fallback(a, b) for a, b in pairs]
    lit = [(b["words"][:, 18] == 1) & (b["words"][:, 27] != 0) for _, b in pairs]
    counts = np.concatenate([b["words"][mask] for (_, b), mask in zip(pairs, lit, strict=True)])
    occupied = float(counts[:, 57].sum() / counts[:, 8].sum())
    quality = compare_quality(panel, pairs)
    areas = footprint(panel, pairs)
    # Fixed thresholds, including the full 4x4 footprint and the cache-only
    # subset. A scientific failure remains in the report with all samples.
    full = max(item["worstBinPct"] for item in areas)
    passed = quality["passed"] and full <= 10. and all(item["darkMaxAbs"] <= 1.e-7 for item in areas)
    def cost(i):
        ms = np.stack([pair[i]["ms"] for pair in pairs])
        return dict(all=stats(ms.ravel()), readyLit=stats(ms[np.stack(lit)]),
                    perRunMean=ms.mean(1).tolist(),
                    totalRays=sum(int(pair[i]["words"][:, 0].sum()) for pair in pairs))

    return dict(passed=bool(passed), quality=quality, support=areas, readyLitHitRate=occupied,
                worstFullBinPct=full, fallbackExact=sum(fallback),
                images=[image_delta(a, b) for a, b in pairs], reference=cost(0), cache=cost(1))

def common_support(original, alternative):
    """Compare the exact same cached pixels of both layouts, without mask selection bias."""
    result = []
    for start, end in LIT_PHASES:
        sums = np.zeros((16, 3, 3))
        counts = np.zeros(16, dtype=np.int64)
        for (ref, old), (_, new) in zip(original, alternative, strict=True):
            assert old["seed"] == new["seed"] == ref["seed"]
            for tick in range(start-1, end):
                a, b = old["pixels"][tick], new["pixels"][tick]
                mask = (flags(a) & flags(b) & CACHED) != 0
                if not mask.any():
                    continue
                spec = PANELS["seam"]
                positions = a[mask, :3].astype(float) - np.array(spec.center)
                uv = positions[:, spec.tangents] / spec.half_extent
                ij = np.floor((uv+1.)*2.).astype(int).clip(0, 3)
                cell = ij[:, 0] + 4*ij[:, 1]
                counts += np.bincount(cell, minlength=16)
                for arm, pixels in enumerate((ref["pixels"][tick], a, b)):
                    for channel, values in enumerate(pixels[mask, 12:15].T):
                        sums[:, arm, channel] += np.bincount(cell, weights=values, minlength=16)
        assert counts.sum()
        means = sums[counts > 0] / counts[counts > 0, None, None]
        signal = means[:, 0] > 1.e-7
        row = dict(start=start, end=end, commonSamples=int(counts.sum()), counts=counts.tolist())
        for arm, label in ((1, "original"), (2, "alternative")):
            error = abs(means[:, arm]-means[:, 0])
            row[label+"WorstPct"] = float(np.max(error[signal]/means[:, 0][signal], initial=0.)*100)
            row[label+"DarkAbs"] = float(np.max(error[~signal], initial=0.))
        result.append(row)
    return result


def panel_study(prefix, panel):
    info = []

    def load(suffix, variant, seed, **options):
        item = capture(f"{prefix}-{panel}-{suffix}", panel, variant, seed, **options)
        info.append(item["info"])
        return item

    pairs = [(load(f"reference-{s}", "reference", s), load(f"cache-{s}", "cache", s))
             for s in SEEDS]
    assert len({row["cook"] for row in info}) == 1
    serial = {}
    for i, variant in enumerate(("reference", "cache")):
        original = load("serial-"+variant, variant, SEEDS[0], slices=1)
        serial[variant] = compare_methods(original, pairs[0][i])
    full_ref, full = pairs[1]
    lean = load("lean", "lean", SEEDS[1])
    require_matched(full, lean)
    assert lean["info"]["cook"] == full["info"]["cook"]
    assert digest(full["ppm"]) == digest(lean["ppm"]), "compact audit affected final color"
    baseline = load("baseline", "baseline", SEEDS[1])
    require_matched(full_ref, baseline)
    assert baseline["info"]["cook"] == full_ref["info"]["cook"]
    assert np.array_equal(full_ref["pixels"][:, :, 12:], baseline["pixels"][:, :, 12:])
    reference_signal = image_delta(baseline, full_ref)
    high = load("high", "reference", SEEDS[1], spp=512)
    require_matched(high, full)
    result = {"uniform": comparison(panel, pairs)}
    high_sample = {"uniform": compare_quality(panel, [(high, full)])}
    common = {}
    if panel == "seam":
        references = [high if s == SEEDS[1] else load(f"high-{s}", "reference", s, spp=512)
                      for s in SEEDS]

        def check_high(candidates):
            high_pairs = []
            for hi, (_, target) in zip(references, candidates, strict=True):
                require_matched(hi, target)
                high_pairs.append((hi, target))
            return compare_quality(panel, high_pairs)

        high_sample["uniform"] = check_high(pairs)
        for layout in ("wide", "guard", "grazing"):
            revised = [(a, load(f"{layout}-{a['seed']}", "cache", a["seed"], layout=layout))
                       for a, _ in pairs]
            assert len({b["info"]["cook"] for _, b in revised}) == 1
            result[layout] = comparison(panel, revised)
            high_sample[layout] = check_high(revised)
            common[layout] = common_support(pairs, revised)
    assert len({row["host"] for row in info}) == 1
    return dict(panel=panel, captures=info, serialVsSplit=serial, baseline=reference_signal,
                leanMatches=True, highSample=high_sample, layouts=result, commonSupport=common)


def study(prefix):
    panels = {}
    for name in PANELS:
        item = panel_study(prefix, name)
        for layout, data in item["layouts"].items():
            q = data["quality"]
            print(name, layout, "passed", data["passed"], "hit", data["readyLitHitRate"],
                  "relative %", q["max_pooled_pct"], q["max_seed_pct"], q["max_bin_pct"],
                  "all bins %", data["worstFullBinPct"], "ms", data["cache"]["all"]["mean"],
                  flush=True)
        panels[name] = item
    captures = [row for p in panels.values() for row in p["captures"]]
    assert len({row["name"] for row in captures}) == 54
    assert len({row["host"] for row in captures}) == 1
    eligible = {p: [k for k, d in r["layouts"].items()
                    if d["passed"] and r["highSample"][k]["passed"]]
                for p, r in panels.items()}
    here = Path(__file__).resolve().parent
    scripts = {key: digest(here/key) for key in (
        "analyze.py", "coverage_audit.py", "coverage_compare.py", "coverage_suite.py",
        "coverage_metrics.py", "coverage_projection.py", "coverage_taps.py", "optics.py")}
    return dict(schema="RVX.BayCoverage.Results.v1", scripts=scripts, prefix=prefix,
                commands=len(captures), ticks=120*len(captures), eligible=eligible, panels=panels,
                passed=all(eligible.values()))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix")
    parser.add_argument("output")
    args = parser.parse_args()
    if not __debug__ or not all(re.fullmatch("[a-z0-9-]+", arg) for arg in (args.prefix, args.output)):
        raise ValueError("Use assertions and fresh alphanumeric tags")
    output = HOME/(args.output+".json")
    if output.exists():
        raise FileExistsError(output)
    result = study(args.prefix)
    data = json.dumps(result, ensure_ascii=False, indent=2, allow_nan=False)
    with output.open("x", encoding="utf8", newline="\n") as stream:
        stream.write(data+"\n")
    if not result["passed"]:
        raise SystemExit("At least one panel has no qualified layout. See all retained comparisons.")


if __name__ == "__main__":
    main()
