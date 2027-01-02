"""Classify actual material contacts without treating unsupported paths as zero energy."""
import argparse
import json
from pathlib import Path
import re

import numpy as np

from analyze import check_light, read_capture, stats
from coverage_audit import RECORD_BYTES, check_exposure
from coverage_compare import image_delta, require_matched
from coverage_projection import PANELS as REGIONS, check_projection
from layer_materials import check_materials, read_table
from layer_suite import PANELS, SEEDS
from layer_witness import check_witnesses
from optics import _witnesses
from run import LAYER_HOME, digest, read


CATEGORIES = {2: "unsupportedCoat", 3: "alphaBlend", 4: "thin", 5: "other"}
ALPHAS = ("zero", "fractional", "one", "invalid")


def validate_counts(words, kinds, histogram, policy):
    """One row per frame. Include continuations, exclude the independent witnesses."""
    assert policy in ("stop", "single", "opacity")
    w = words.astype(np.int64)
    assert w.shape == (120, 128) and histogram.shape == (120, 160, 4)
    assert kinds.shape == (160,) and np.isin(kinds, [1, 2, 3, 4, 5]).all()
    assert (w[:, 104] == 0x47323934).all() and (w[:, 105] == ("stop", "single", "opacity").index(policy)).all()
    assert not w[:, [1, 4, 55, 57, 63, 111, 115]].any(), "bad input or invalid sampled alpha"
    assert not w[:, 16:19].any() and not w[:, 40:48].any(), "layer study requires the direct reference"
    assert (w[:, 8] == w[:, 58]).all() and (w[:, 8] > 0).all()
    assert (w[:, 9:11] > 0).all() and (w[:, 11] == 8).all()
    assert not histogram[:, kinds == 1].any(), "opaque diffuse entered exceptional-hit counts"

    bins = histogram.astype(np.int64).reshape(120, 160, 2, 2)
    by_class = {k: bins[:, kinds == k].sum(axis=(1, 3)) for k in CATEGORIES}
    assert not by_class[5].any(), "an unclassified material invalidates this study"
    opaque_coat, blend, thin = (by_class[i] for i in (2, 3, 4))
    alpha = w[:, 108:116].reshape(120, 2, 4)
    assert np.array_equal(alpha.sum(2), blend), "sampled alpha does not match the blend histogram"
    follows = w[:, 116:124].reshape(120, 2, 4)
    # When a thin crossing is just before TMax, the next representable
    # lower bound can reach the upper bound without needing another trace.
    advanced = follows.sum(2)
    assert np.all(w[:, 106:108] <= advanced)
    assert not (advanced - w[:, 106:108] > follows[:, :, 0]).any()
    if policy != "opacity":
        assert not w[:, 127].any()
    if policy == "stop":
        assert not w[:, 116:127].any() and not w[:, 106:108].any(), "stop policy continued past a layer"
    elif policy == "opacity":
        assert not advanced[:, 0].any() and not w[:, 124:126].any(), "coverage changed a primary leg"
        assert np.array_equal(w[:, 127], alpha[:, 1, 2]), "fully covered count mismatch"
        assert np.array_equal(advanced[:, 1]+w[:, 127], blend[:, 1]), "incomplete coverage partition"
    else:
        assert np.array_equal(advanced[:, 0], thin[:, 0]), "missing first-leg continuation"
        assert np.array_equal(advanced[:, 1]+w[:, 124], thin[:, 1]), "lamp continuation mismatch"
        assert (w[:, 124] <= follows[:, 0, 1]).all(), "unjustified layer limit"
    primary, shadow, blocked, unsupported, lit, missed, coat, transmission = w[:, 32:40].T
    assert (bins.sum((1, 3)) <= w[:, 32:34]).all(), "more exceptional contacts than segments"
    assert (shadow <= primary).all() and (blocked+lit <= shadow).all()
    assert (missed+unsupported+blocked+lit <= primary).all()
    assert np.array_equal(coat, opaque_coat[:, 0]+follows[:, 0, 3])
    assert (opaque_coat[:, 1]+follows[:, 1, 1]+follows[:, 1, 3] <= blocked).all()
    deferred = blend.sum(1)+thin.sum(1)-advanced.sum(1)+follows[:, :, 2].sum(1)-w[:, 127]
    assert np.array_equal(transmission, deferred), "unaccounted unsupported blend or transmission"
    assert np.array_equal(unsupported, coat+transmission)
    assert (w[:, 125] <= follows[:, 0, 1]).all() and (w[:, 126] <= follows[:, 1, 0]).all()
    assert (w[:, 125]+w[:, 126] <= lit).all()
    assert np.array_equal(w[:, 0], primary+shadow+w[:, 106:108].sum(1)), "ray accounting mismatch"
    assert np.array_equal(w[:, 2], primary-missed)
    dark = w[:, 27] == 0
    assert not w[dark, 0].any() and not bins[dark].any(), "estimator rays while lamp is off"
    return dict(primary=int(primary.sum()), lamp=int(shadow.sum()), rays=int(w[:, 0].sum()),
                opaqueBlend=int(w[:, 127].sum()), continuedTerminals=follows.sum(0).tolist(),
                unsupported=int(unsupported.sum()), blocked=int(blocked.sum()), lit=int(lit.sum()),
                beyondFirstLayer=w[:, 106:108].sum(0).tolist(), litThroughLayer=w[:, 125:127].sum(0).tolist(),
                byClass={name: by_class[k].sum(0).tolist() for k, name in CATEGORIES.items()},
                byAlpha={name: alpha[:, :, i].sum(0).tolist() for i, name in enumerate(ALPHAS)})


def load_capture(prefix, panel, policy, seed):
    name = f"{prefix}-{panel}-{policy}-{seed}"
    folder = LAYER_HOME/name
    raw, meta, view, words, launch, _ = read_capture(
        LAYER_HOME, name, "reference", seed, 128, RECORD_BYTES, panel, layers=True)
    assert not meta[:, 6:8].any()
    args = launch["args"]
    cook = Path(args[args.index("--cooked-shader-root")+1]).parent
    recipe = read(cook/"result.json")
    assert recipe["layerPolicy"] == policy and recipe["referenceSlices"] == 8
    assert recipe["layout"] == "uniform" and len(recipe["files"]) == 139
    assert all(launch["inputs"][str(cook/"shaders/DX12"/item)] == sha
               for item, sha in recipe["files"].items())
    assert len([p for p in launch["inputs"] if p.endswith(".rvmat")]) == 58
    native = read(folder/"native.json")
    assert all(native[x] for x in ("available", "criticalMessagesVisible"))
    assert not any(native[x] for x in ("retrievalMessageCount", "discardedMessageCount",
                                       "warningCount", "errorCount", "corruptionCount", "messages"))
    check_light(meta, words, REGIONS[panel].center)
    assert (words[:, 59:63] == [*REGIONS[panel].origin, *REGIONS[panel].size]).all()
    assert (words[:, 56] == (1 if panel == "wall" else 2)).all()
    assert np.array_equal(words[:, 32], words[:, 8]*(words[:, 27] != 0)*128)
    data = raw[:, 672:4768].view("<u4")
    witness = data[:, :384].reshape(120, 12, 32)
    histogram = data[:, 384:].reshape(120, 160, 4)
    pixels = raw[:, 4768:].view("<f4").reshape(120, 30720, 16)
    kinds, table = check_materials(folder, meta[:, 0])
    controls = check_witnesses(witness, read_table(folder), policy)
    counts = validate_counts(words, kinds, histogram, policy)
    contacts = {asset: histogram[:, indices].sum(1) for asset, indices in table["special_indices"].items()}
    info = dict(name=name, seed=seed, panel=panel, policy=policy, host=launch["host"],
                receipt=digest(folder/"result.json"), cook=digest(cook/"result.json"),
                material=table, witnesses=controls, counts=counts,
                lampControl=_witnesses(words, words.view("<f4")),
                byAsset={k: v.sum(0).tolist() for k, v in contacts.items()},
                geometry=check_projection(panel, view, pixels),
                compositeMaxHalfUlp=check_exposure(words, pixels))
    ms = (meta[:, 9]+words[:, 9:11].sum(1))*1.e-6
    return dict(words=words, view=view, info=info, pixels=pixels, contacts=contacts, ms=ms,
                ppm=folder/"bay.ppm")

def compare_pair(a, b):
    require_matched(a, b)
    assert a["info"]["policy"] == "stop" and b["info"]["policy"] in ("single", "opacity")
    assert a["contacts"].keys() == b["contacts"].keys()
    # The ray reaching the first material does not change. A successful
    # primary continuation can create additional rays to the lamp.
    for asset in a["contacts"]:
        x, y = a["contacts"][asset], b["contacts"][asset]
        assert np.array_equal(x[:, :2], y[:, :2]), f"primary contact drift in {asset}"
        assert (x[:, 2:] <= y[:, 2:]).all(), f"missing direct visibility contact in {asset}"
    wa, wb = a["words"], b["words"]
    assert np.array_equal(wa[:, 108:112], wb[:, 108:112]), "primary alpha bands changed"
    assert np.array_equal(wa[:, 32], wb[:, 32])
    assert (wa[:, 33] <= wb[:, 33]).all()
    assert not (wa[:, 34] > wb[:, 34]).any(), "opaque blocker was lost"
    no_layer = not wb[:, 116:124].any() and not wb[:, 127].any()
    if no_layer or b["info"]["policy"] == "opacity":
        assert all(np.array_equal(a["contacts"][k], b["contacts"][k]) for k in a["contacts"])
        assert np.array_equal(wa[:, 108:116], wb[:, 108:116])
        assert np.array_equal(wa[:, 33], wb[:, 33])
    if no_layer:
        assert np.array_equal(wa[:, 32:48], wb[:, 32:48]), "no-crossing transport drift"
    if b["info"]["policy"] == "opacity":
        assert np.array_equal(wb[:, 34]-wa[:, 34], wb[:, 121]+wb[:, 123]+wb[:, 127])
        assert np.array_equal(wb[:, 36]-wa[:, 36], wb[:, 126])
    changed = 0
    sums = np.zeros((2,3), dtype=float)
    peak = 0.
    for tick, (x, y) in enumerate(zip(a["pixels"], b["pixels"], strict=True)):
        # The tested scene can contain many alpha-blended surfaces but
        # no physical thin intersections in a given receiver window.
        if not wb[tick, 125:127].any():
            assert np.array_equal(x[:, 12:16], y[:, 12:16]), "energy changed without a transmitted light path"
        delta = y[:, 12:15].astype(float)-x[:, 12:15]
        assert (delta >= -1.e-10).all(), "single-layer policy removed baseline energy"
        changed += int(np.any(delta != 0, axis=1).sum())
        peak = max(peak, float(delta.max()))
        sums[0] += x[:, 12:15].sum(0, dtype=float)
        sums[1] += y[:, 12:15].sum(0, dtype=float)
    display = image_delta(a, b)
    if not wb[:, 125:127].any():
        assert display["total"] == 0, "final color changed without a recovered light path"
    return dict(seed=a["info"]["seed"], changedPixelTicks=changed, peakDelta=peak,
                sumRGB=sums.tolist(), finalImage=display)


def summarize(shots):
    def total(key):
        return np.sum([s["info"]["counts"][key] for s in shots], axis=0).tolist()

    def nested(key, label):
        return np.sum([s["info"]["counts"][key][label] for s in shots], axis=0).tolist()

    assets = {}
    for shot in shots:
        for name, counts in shot["info"]["byAsset"].items():
            assets[name] = assets.get(name, np.zeros(4, dtype=np.uint64)) + np.asarray(counts, dtype=np.uint64)

    clocks = np.stack([s["ms"] for s in shots])
    return dict(primary=total("primary"), lamp=total("lamp"), rays=total("rays"),
                unsupported=total("unsupported"), blocked=total("blocked"), lit=total("lit"),
                continued=total("beyondFirstLayer"), litThrough=total("litThroughLayer"),
                opaqueBlend=total("opaqueBlend"), continuedTerminals=total("continuedTerminals"),
                classes={k: nested("byClass",k) for k in CATEGORIES.values()},
                alpha={k: nested("byAlpha",k) for k in ALPHAS},
                contacts={k: v.tolist() for k, v in sorted(assets.items())},
                timeMs=stats(clocks.ravel()), perRunMean=clocks.mean(1).tolist())


def panel_study(prefix, panel, opacity_prefix=None):
    runs = {}
    for policy in ("stop", "single", "opacity"):
        folder_prefix = opacity_prefix if policy == "opacity" and opacity_prefix else prefix
        shots = [load_capture(folder_prefix, panel, policy, seed) for seed in SEEDS]
        assert len({s["info"]["cook"] for s in shots}) == 1
        runs[policy] = shots
        print(panel, policy, "verified all four seeds", flush=True)
    pairs = {}
    for arm in ("single", "opacity"):
        rows = [compare_pair(x, y) for x, y in zip(runs["stop"], runs[arm], strict=True)]
        sums = np.sum([row["sumRGB"] for row in rows], axis=0)
        assert (sums[0] > 0).all()
        pairs[arm] = dict(runs=rows, changed=sum(k["changedPixelTicks"] for k in rows),
                          relativeSignalPct=(100*(sums[1]-sums[0])/sums[0]).tolist())
    summary = {label: summarize(shots) for label, shots in runs.items()}
    assert all(s["info"]["counts"]["byClass"]["alphaBlend"][0] > 0 for s in runs["stop"])
    observations = [s["info"] for arm in runs.values() for s in arm]
    return dict(captures=observations, comparison=pairs, **summary)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix")
    parser.add_argument("output")
    parser.add_argument("--opacity-prefix", help="Recheck a revised coverage arm against the same captured inputs")
    args = parser.parse_args()
    if not __debug__ or not all(re.fullmatch("[a-z0-9-]+", t) for t in (args.prefix, args.output)):
        raise ValueError("Use assertions and a fresh output tag")
    if args.opacity_prefix and not re.fullmatch("[a-z0-9-]+", args.opacity_prefix):
        raise ValueError("Invalid coverage prefix")
    path = LAYER_HOME/(args.output+".json")
    if path.exists():
        raise FileExistsError(path)
    here = Path(__file__).resolve().parent
    scripts = {p.name: digest(p) for p in here.glob("*.py")}
    sections = {panel: panel_study(args.prefix, panel, args.opacity_prefix) for panel in PANELS}
    records = [c for s in sections.values() for c in s["captures"]]
    assert len({r["name"] for r in records}) == 24 and len({r["host"] for r in records}) == 1
    assert len({r["material"]["cooked_materials_sha256"] for r in records}) == 1
    assert scripts == {p.name: digest(p) for p in here.glob("*.py")}
    report = dict(schema="RVX.BayLayer.Results.v1", captures=len(records), ticks=120*len(records),
                  scripts=scripts, panels=sections, integrityVerified=True)
    text = json.dumps(report, indent=2, ensure_ascii=False, allow_nan=False)
    with path.open("x", encoding="utf8", newline="\n") as dest:
        dest.write(text+"\n")
    for name, section in sections.items():
        for policy in ("single", "opacity"):
            print(name, policy, "extra traces", section[policy]["continued"], "lit through",
                  section[policy]["litThrough"], "changed pixel-ticks", section["comparison"][policy]["changed"])


if __name__ == "__main__":
    main()
