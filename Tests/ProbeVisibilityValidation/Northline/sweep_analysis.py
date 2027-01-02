"""Replay the Northline swept-cart path certificates without changing the cache."""

import argparse
import json
from pathlib import Path
import re

import numpy as np

from analyze import cart_records
from coverage_audit import NO_SURFACE, capture
from coverage_compare import flags, image_delta, require_matched
from coverage_projection import ACCEPTED, CACHED, PANELS, SLOT_MASK, _witness_slots
from motion_geometry import TRAJECTORIES, cart_geometry
from motion_suite import ARMS
from run import MOTION_HOME, digest, read


MAGIC = 0x47323934
SITES = 256
BATCH_SITES = 32
BLOCKS_PER_SITE = 256
SAMPLES_PER_BLOCK = 64
PANEL_LAYOUTS = {"floor": "uniform", "seam": "wide"}


def sweep_bounds(words, panel, vertices, translations):
    assert words.shape == (120, 128) and words.dtype == np.dtype("<u4")
    assert (words[:, 105] == MAGIC).all(), "missing G294 sweeps"
    assert not words[:, 115].any() and not words[:, 122:128].any(), "nonzero reserved sweep data"
    bounds = words[:, 116:122]
    assert (bounds == bounds[0]).all(), "sweep box changed between ticks"
    lo, hi = bounds[0].view("<f4").reshape(2, 3)
    a, b, z = TRAJECTORIES[panel]
    expected = np.array([[min(a, b)-.639, -.002, z-.379], [max(a, b)+.639, .967, z+.379]])
    assert np.allclose([lo, hi], expected, rtol=0., atol=2.e-6), "wrong sweep box"

    # The audited path only translates the rigid cart monotonically between the two holds.
    # Axis extrema of the entire sweep follow from its translation extrema.
    mesh_lo = vertices.min(axis=0).astype(float) + translations.min(axis=0)
    mesh_hi = vertices.max(axis=0).astype(float) + translations.max(axis=0)
    assert (lo <= mesh_lo).all() and (hi >= mesh_hi).all(), "sweep misses the real moving cart"
    return dict(min=lo.tolist(), max=hi.tolist(), meshMin=mesh_lo.tolist(), meshMax=mesh_hi.tolist())


def mask_bits(mask):
    return (mask & (np.uint32(1) << np.arange(BATCH_SITES, dtype="<u4"))) != 0


def check_batch(words, supported):
    primary, shadow = map(mask_bits, words[106:108])
    assert not ((primary | shadow) & ~supported).any(), "risk on unsupported site"
    primary_blocks, shadow_blocks, union_blocks, first, to_light, both, work = map(int, words[108:115])
    assert work == int(supported.sum()) * BLOCKS_PER_SITE, "wrong sweep work count"
    assert int(words[40]) == work * SAMPLES_PER_BLOCK, "wrong primary sample denominator"
    assert 0 <= both <= min(first, to_light), "invalid sample intersection"
    assert first <= int(words[40]) and to_light <= int(words[41]) <= int(words[40]), "risk exceeds traced samples"
    samples = (first, to_light, first + to_light - both)
    blocks = (primary_blocks, shadow_blocks, union_blocks)
    assert max(blocks[:2]) <= union_blocks <= sum(blocks[:2]), "invalid block union"
    shared_blocks = primary_blocks + shadow_blocks - union_blocks
    assert both <= shared_blocks * SAMPLES_PER_BLOCK, "sample intersections need shared blocks"
    assert union_blocks <= work and samples[2] <= int(words[40]), "invalid union count"
    # Every marked block has a marked sample and belongs to exactly one marked site.
    risky_sites = (int(primary.sum()), int(shadow.sum()), int((primary | shadow).sum()))
    for site_count, block_count, sample_count in zip(risky_sites, blocks, samples, strict=True):
        assert site_count <= block_count <= site_count * BLOCKS_PER_SITE, "site/block disagreement"
        assert block_count <= sample_count <= block_count * SAMPLES_PER_BLOCK, "block/sample disagreement"
    return primary, shadow


def generation_fields(row):
    words, meta = row["words"], row["meta"]
    raw = row["grid"].reshape(120, SITES, 4).view("<u4")
    active = words[:, 17] != 0
    assert not words[~active, 106:115].any(), "sweep work outside update batches"
    fields = []
    for generation in (1, 2, 3):
        frames = np.flatnonzero(active & (meta[:, 6] == generation))
        assert len(frames) == SITES // BATCH_SITES and (words[frames, 17:19] == [BATCH_SITES, 2]).all()
        assert np.array_equal(words[frames, 16], np.arange(len(frames)) * BATCH_SITES)
        field = np.zeros((SITES, 4), dtype="<u4")
        primary, shadow = np.zeros((2, SITES), dtype=bool)
        for frame in frames:
            offset = int(words[frame, 16])
            section = slice(offset, offset + BATCH_SITES)
            patch = raw[frame, section]
            assert (patch[:, 3] != 0).all(), "update batch omitted a site"
            field[section] = patch
            supported = patch[:, 3] != NO_SURFACE
            assert int(words[frame, 63]) == int(supported.sum()), "support count disagrees with field"
            primary[section], shadow[section] = check_batch(words[frame], supported)
        totals = words[frames].sum(axis=0, dtype="u8")
        fields.append(dict(field=field, primary=primary, shadow=shadow, totals=totals,
                           generation=generation, buildTicks=(frames + 1).tolist()))
    assert int(active.sum()) == 3 * SITES // BATCH_SITES, "unrecognized sweep generation"
    return fields


def fraction(count, total):
    return dict(count=count, total=total, fraction=count / total if total else None)


def work_summary(totals):
    block_p, block_s, block_e, ray_p, ray_s, ray_b, block_n = map(int, totals[108:115])
    ray_n, shadow_n = map(int, totals[40:42])
    return dict(blocks=dict(primary=fraction(block_p, block_n), shadow=fraction(block_s, block_n),
                            either=fraction(block_e, block_n)),
                samples=dict(primary=fraction(ray_p, ray_n), shadow=fraction(ray_s, shadow_n),
                             both=fraction(ray_b, ray_n), either=fraction(ray_p + ray_s - ray_b, ray_n)))


def transition(source, target):
    left, right = source["field"], target["field"]
    supported_left, supported_right = left[:, 3] != NO_SURFACE, right[:, 3] != NO_SURFACE
    both = supported_left & supported_right
    same_tag = both & (left[:, 3] == right[:, 3])
    rgb_changed = same_tag & np.any(left[:, :3] != right[:, :3], axis=1)
    primary, shadow = source["primary"], source["shadow"]
    path_certified = supported_left & ~(primary | shadow)
    same_supported_tag = path_certified & same_tag
    # Identical irradiance with a risky path does not qualify any site for reuse.
    bad = same_supported_tag & np.any(left != right, axis=1)
    assert not bad.any(), f"certified sites changed at {np.flatnonzero(bad).tolist()}"
    x = left[same_tag, :3].view("<f4").astype(float)
    y = right[same_tag, :3].view("<f4").astype(float)
    denominator = np.maximum(np.linalg.norm(x, axis=1), np.linalg.norm(y, axis=1))
    relative = np.divide(np.linalg.norm(x-y, axis=1), denominator, out=np.zeros_like(denominator),
                         where=denominator != 0)
    return dict(sourceGeneration=source["generation"], targetGeneration=target["generation"],
                sourceBuildTicks=source["buildTicks"], targetBuildTicks=target["buildTicks"],
                sourceSupported=int(supported_left.sum()), targetSupported=int(supported_right.sum()),
                supportedAtBoth=int(both.sum()), supportLost=int((supported_left & ~supported_right).sum()),
                supportGained=int((~supported_left & supported_right).sum()),
                supportedRetagged=int((both & ~same_tag).sum()), sameTag=int(same_tag.sum()),
                sameTagRgbChanged=int(rgb_changed.sum()), anySameTagRgbChanged=bool(rgb_changed.any()),
                maxSameTagRelativeRgbL2=float(relative.max()) if relative.size else None,
                primaryRiskSites=np.flatnonzero(primary).tolist(),
                shadowRiskSites=np.flatnonzero(shadow).tolist(),
                eitherRiskSiteCount=int((primary | shadow).sum()),
                pathCertifiedSites=np.flatnonzero(path_certified).tolist(),
                pathCertifiedLostOrRetagged=int((path_certified & ~same_tag).sum()),
                reusableSiteCount=int(same_supported_tag.sum()),
                reusableSites=np.flatnonzero(same_supported_tag).tolist(), work=work_summary(source["totals"]))


def recipe_for(name):
    args = read(MOTION_HOME/name/"launch.json")["args"]
    return read(Path(args[args.index("--cooked-shader-root")+1]).parent/"result.json")


def check_accepted_capture(info, baseline):
    path = MOTION_HOME/"accepted.json"
    receipt = read(path)
    assert receipt["schema"] == "RVX.BayMotion.Results.v1" and receipt["passed"] is True
    assert receipt["prefix"] == baseline, "baseline prefix does not match the accepted G292 study"
    pins = [row for row in receipt["panels"][info["panel"]]["captures"] if row["name"] == info["name"]]
    assert len(pins) == 1, "missing or duplicate accepted baseline capture"
    for key in ("seed", "panel", "mode", "layout", "host", "cook", "result"):
        assert pins[0][key] == info[key], f"accepted baseline {key} changed"
    return digest(path)


def semantic_tags(tags, role_slots, role_names):
    """Replace captured slot + 1 values with ordered material roles, preserving sentinels."""
    assert set(role_slots) == set(role_names) and len(set(role_slots.values())) == len(role_names)
    recognized = (tags == 0) | (tags == NO_SURFACE)
    result = tags.copy()
    for role_tag, name in enumerate(role_names, 1):
        slot = role_slots[name]
        assert 0 < slot <= SLOT_MASK
        indices = tags == slot + 1
        result[indices] = role_tag
        recognized |= indices
    assert recognized.all(), f"unknown material tag {np.unique(tags[~recognized]).tolist()}"
    return result


def check_baseline_field(current, old, current_roles, old_roles, role_names):
    assert np.array_equal(current[..., :3], old[..., :3]), "sweep changed baseline probe RGB"
    left, right = current[..., 3], old[..., 3]
    assert np.array_equal(semantic_tags(left, current_roles, role_names),
                          semantic_tags(right, old_roles, role_names)), "sweep changed baseline probe support"
    return int((left != right).sum())


def compare_baseline(row, original):
    require_matched(original, row)
    # Both captures were independently validated. Cache publication can arrive
    # on different ticks, so require exact values for matching schedules.
    words, old_words = row["words"], original["words"]
    common = np.all(words[:, 16:19] == old_words[:, 16:19], axis=1)
    ready = (words[:, 18] == 1) & (old_words[:, 18] == 1)
    for generation in (1, 2, 3):
        frames = row["meta"][:, 6] == generation
        assert int((frames & ready).sum()) > 0, "missing matched ready generation"
        assert int((frames & common & (words[:, 17] != 0)).sum()) == SITES // BATCH_SITES
    panel = PANELS[row["info"]["panel"]]
    role_names = [name for name, _ in panel.witnesses]
    field, old_field = row["grid"].view("<u4"), original["grid"].view("<u4")
    receivers, raw_tags_changed = 0, 0
    for index in np.flatnonzero(common):
        x, y = row["pixels"][index], original["pixels"][index]
        x_flags, y_flags = flags(x), flags(y)
        accept = (x_flags & ACCEPTED) != 0
        x_slots, y_slots = x_flags & SLOT_MASK, y_flags & SLOT_MASK
        matrix = row["view"][index].astype(float).reshape(4, 4)
        x_roles = _witness_slots(panel, matrix, accept, x_slots)
        y_roles = _witness_slots(panel, matrix, accept, y_slots)
        try:
            raw_tags_changed += check_baseline_field(field[index], old_field[index], x_roles, y_roles, role_names)
            assert np.array_equal(semantic_tags(x_slots[accept] + 1, x_roles, role_names),
                                  semantic_tags(y_slots[accept] + 1, y_roles, role_names)), "different pixel roles"
        except AssertionError as error:
            raise AssertionError(f"{panel} tick {index+1}: {error}") from error
        assert np.array_equal(x_flags & CACHED, y_flags & CACHED), "sweep changed cached eligibility"
        assert np.array_equal(x[accept, 12:16].view("<u4"), y[accept, 12:16].view("<u4")), \
            "sweep instrumentation changed baseline linear lighting"
        receivers += int(accept.sum())
    image = image_delta(original, row)
    return dict(name=original["info"]["name"], result=original["info"]["result"],
                matchedTicks=int(common.sum()), matchedAcceptedReceiverTicks=receivers,
                rawFieldsExact=raw_tags_changed == 0, rawTagChangedNodeTicks=raw_tags_changed,
                semanticFieldsExact=True, fieldRgbExact=True, lightingExact=True, finalImage=image)


def capture_result(name, panel, seed, baseline):
    layout = PANEL_LAYOUTS[panel]
    row = capture(name, panel, "settled", seed, layout=layout, motion=True)
    assert recipe_for(name).get("sweep") is True, "capture was not cooked with sweep diagnostics"
    pose_log = cart_records(MOTION_HOME/name/"stdout.log")
    translations = np.array([line.split()[-3:] for line in pose_log.splitlines()
                             if line.startswith("G292Pose ")], dtype=float)
    assert translations.shape == (120, 3)  # Capture audit already proved the pose and scene identity.
    triangles, _ = cart_geometry()
    bounds = sweep_bounds(row["words"], panel, triangles.reshape(-1, 3), translations)
    a, b, returned = generation_fields(row)
    equal = np.all(a["field"] == returned["field"], axis=1)
    result = dict(name=name, seed=seed, host=row["info"]["host"], cook=row["info"]["cook"],
                  result=row["info"]["result"], readyTicks=row["info"]["ready"], sweep=bounds,
                  aToB=transition(a, b), bToA=transition(b, returned),
                  returnToA=dict(fieldExact=bool(equal.all()), equal16ByteSiteCount=int(equal.sum()),
                                 changedSites=np.flatnonzero(~equal).tolist()))
    if baseline is not None:
        original_name = f"{baseline}-{panel}-settled-{seed}"
        original = capture(original_name, panel, "settled", seed, layout=layout, motion=True)
        assert not recipe_for(original_name).get("sweep", False), "baseline also has sweep diagnostics"
        receipt = check_accepted_capture(original["info"], baseline)
        result["baseline"] = compare_baseline(row, original)
        result["baseline"]["acceptedReceipt"] = receipt
    return result


def tag(value):
    if not re.fullmatch(r"[a-z0-9-]+", value):
        raise argparse.ArgumentTypeError("use only lowercase ASCII letters, digits and hyphens")
    return value


def main():
    if not __debug__:
        raise RuntimeError("Sweep validation requires assertions")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix", type=tag)
    parser.add_argument("output", type=tag)
    parser.add_argument("--baseline", type=tag)
    args = parser.parse_args()
    destination = MOTION_HOME.parent/"G294"/(args.output + ".json")
    if destination.exists():
        raise FileExistsError(destination)
    panels = {}
    for panel in PANEL_LAYOUTS:
        panels[panel] = []
        for seed, _ in ARMS:
            name = f"{args.prefix}-{panel}-audit-{seed}"
            panels[panel].append(capture_result(name, panel, seed, args.baseline))
            print(name, "verified", flush=True)
        assert len({shot["cook"] for shot in panels[panel]}) == 1, "mixed cooks within panel"
    assert len({shot["host"] for shots in panels.values() for shot in shots}) == 1, "mixed hosts"
    result = dict(schema="RVX.BaySweepRisk.v1", prefix=args.prefix, baseline=args.baseline, panels=panels)
    destination.parent.mkdir(exist_ok=True)
    with destination.open("x", encoding="utf-8") as stream:
        json.dump(result, stream, indent=2, allow_nan=False)
        stream.write("\n")


if __name__ == "__main__":
    main()
