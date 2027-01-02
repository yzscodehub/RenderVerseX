"""Classify rejected moving GI pixels, keeping RGB and the stored history untouched."""
import argparse
from hashlib import sha256
from pathlib import Path
import struct
import shutil

import numpy as np

import ages
import cook
import quality
from study import HERE, ROOT, SEEDS, TREE, TICKS, check, files, path_for, read, sha, write

REASONS = ("accepted", "partial", "reactive", "invalidClip", "outsideDepth", "outsideViewport",
           "motionOverFour", "velocityMismatch", "degenerateProjection", "invalidProjectedDepth",
           "invalidPriorDepth", "depthMismatch", "invalidPriorColor", "invalidPriorMass", "noHistory")


def once(source, anchor, replacement):
    check(source.count(anchor) == 1, "Changed shader diagnostic anchor: "+anchor)
    return source.replace(anchor, replacement)


def instrument(source):
    # Wrap the very same returns. For an OR expression report the first
    # failing predicate in source order. No positive case is newly admitted.
    start = source.index("bool TryReprojectDiffuseReceiver(")
    end = source.index("struct CurrentColorNeighborhood", start)
    f = once(source[start:end], "out float4 historySample)", "out float4 historySample, out uint reason)")
    f = once(f, "    historySample = 0.0;", "    reason = 0u;\n    historySample = 0.0;")
    failures = [
        "3u",
        "(previousNDC.z < 0.0 || previousNDC.z > 1.0) ? 4u : "
        "(any(previousUV < guard) || any(previousUV > 1.0 - guard)) ? 5u : "
        "length((previousUV - uv) * RenderSize.xy) > 4.0 ? 6u : 7u",
        "8u", "9u",
        "(!isfinite(depth) || depth <= 0.0) ? 10u : abs(depth - expectedDepth) > tolerance ? 11u : "
        "!IsFiniteColor(sampleColor.rgb) ? 12u : 13u"]
    pieces = f.split("return false;")
    check(len(pieces) == len(failures)+1, "Changed rejection set")
    body = pieces[0]
    for why, rest in zip(failures, pieces[1:], strict=True):
        body += "{ reason = "+why+"; return false; }"+rest
    text = source[:start]+body+source[end:]
    text = once(text, "    float stochasticCount = 1.0;",
                "    uint observedReason = 14u;\n    float stochasticCount = 1.0;")
    before = """            movingFootprintMatches = currentSample.a >= 0.999 && reactive < 0.001 &&
                TryReprojectDiffuseReceiver(uv, rawDepth, previousUV, previousRasterOffsetPixels,
                                            historySample);"""
    after = """            if (!(currentSample.a >= 0.999))
                observedReason = 1u;
            else if (!(reactive < 0.001))
                observedReason = 2u;
            else
                movingFootprintMatches = TryReprojectDiffuseReceiver(
                    uv, rawDepth, previousUV, previousRasterOffsetPixels, historySample, observedReason);"""
    text = once(text, before, after)
    marker = "    output.HistoryColorCandidate = float4(historyCandidate,"
    return once(text, marker, """    if (ResolvePolicy.z > 0.5 && ResolvePolicy.w == 2.0)
        output.ResolvedColor.a = float(observedReason);
""" + marker)


def compile_pixel(root, backend, transform, stock):
    target = "DX12" if backend == "dx12" else "Vulkan"
    source = root/"source"
    original = files(cook.SOURCE)
    shutil.copytree(cook.SOURCE, source)
    check(files(source) == original, "Changed source during copy")
    entries = read(source/"Programs.rvxshadercatalog.json")
    row, = (x for x in entries["programs"] if x["asset"] == cook.PROGRAM and
            x["stage"] == "Pixel" and x["entry"] == "PSResolve" and target in x["backends"])
    entries["programs"] = [row]
    catalog = root/"pixel.rvxshadercatalog.json"
    write(catalog, entries)
    base = cook.build(root, catalog, target, "control")
    name = base.relative_to(root/"control").as_posix()
    reference = cook.parts(base, target)
    check(reference == cook.parts(stock/name, target), "Unmatched original TAA program")
    shader = source/cook.PROGRAM
    shader.write_text(transform(shader.read_text("utf8")), encoding="utf8", newline="\n")
    actual = cook.build(root, catalog, target, "cooked")
    code = cook.parts(actual, target)
    n, = struct.unpack_from("<I", code[0])
    check(actual.relative_to(root/"cooked").as_posix() == name and
          code[0][4:4+n].decode() == cook.PROGRAM and code[2] != reference[2] and
          code[:2] == reference[:2] and code[3] == reference[3] and files(cook.SOURCE) == original and
          files(source) == dict(original, **{cook.PROGRAM:sha(shader)}), "Unexpected shader or source changes")
    return name, actual


def lane(folder):
    stamp = read(folder/"age.json")
    check(sha(folder/"age.bin") == stamp["sha256"] and stamp["bytes"] == 14745600, "Stale age planes")
    return np.fromfile(folder/"age.bin", "<f2").reshape(1440,2560,2).astype(np.float32)


def reference_controls(root, backend, tick):
    proof = read(root/"result.json")
    check(proof["schema"] == "RVX.Room.MotionAgeStudy.v1" and proof["backend"] == backend and
          proof["status"] == "measured" and proof["qualified"], "Missing qualified history probes")
    masks, raw, means, repeats = {}, {}, {}, {}
    for key, mode in ages.VARIANTS:
        label = key+"-"+mode
        row, = (item for item in proof["probes"] if (item["variant"], item["mode"], item["tick"]) == (key, mode, tick))
        check(row["qualified"] and max(row["drift"][k] for k in ("observer","repeat","original")) <= ages.LIMIT,
              "Unstable control or readback drift")
        repeats[label] = row["drift"]
        for suffix in ages.ORDER:
            name = f"{label}-{tick}-{suffix}"
            image, = (x for x in proof["images"] if x["directory"] == name)
            check(files(root/name) == image["files"], "Stale control image or observation")
        base = root/f"{label}-{tick}-on"
        doc = read(base/"sample.json")
        stamp = read(base/"age.json")
        ages.check_stamp(stamp, doc, mode, backend, tick)
        check(stamp == row["stamp"], "Changed observation identity")
        age = lane(base)
        masks[label] = age[:,:,1] >= .999
        raw[label] = age[:,:,0]
    overlap = np.logical_and.reduce(list(masks.values()))
    check(overlap.sum() > 1000000, "Insufficient common receiver support")
    for k, v in raw.items():
        valid = v[overlap]
        means[k] = dict(mean=float(valid.mean(dtype=np.float64)), one=int((valid==1).sum()),
                        overOne=int((valid>1).sum()), overEight=int((valid>8).sum()), peak=float(valid.max()))
    summary = dict(pixels=int(overlap.sum()), maskSha256={k:sha256(np.packbits(v)).hexdigest() for k,v in masks.items()},
                   intersectionSha256=sha256(np.packbits(overlap)).hexdigest(), common=means, repeats=repeats)
    return raw["base-move"], masks["base-move"], summary


def classify(values, expected, covered):
    mass, labels = values[:,:,0], values[:,:,1]
    check(labels.shape == expected.shape == covered.shape and np.isfinite(values).all() and
          np.all((labels >= 0) & (labels < len(REASONS)) & (labels == np.floor(labels))) and
          np.all((mass >= 1) & (mass <= 8)), "Bad history, reason or mask")
    check(np.array_equal(mass, expected), "Instrumented shader changed stored history mass")
    check(np.array_equal(labels == 0, mass > 1) and not np.any(labels == 14),
          "Reported reason and committed accumulation disagree")
    check(np.array_equal(labels != 1, covered), "Diagnostic classification changed receiver coverage")
    freqs = np.bincount(labels[covered].astype(np.int32), minlength=len(REASONS))
    return {name:int(n) for name, n in zip(REASONS, freqs, strict=True)}


def main(tag, backend, host, reference):
    root = path_for(tag)
    root.mkdir()
    report = dict(schema="RVX.Room.MotionRejection.v1", status="invalid", qualified=False,
                  backend=backend, host=host, reference=reference, poses=[])
    try:
        build = ages.verify_host(path_for(host))
        previous = path_for(reference)
        app, mounted, ref, shots = ages.stage(root, backend, "base", build)
        program, candidate = compile_pixel(root, backend, instrument, app/"Shaders")
        shutil.copyfile(candidate, app/"Shaders"/program)
        mounted["Shaders/"+program] = sha(candidate)
        check(files(app) == mounted, "Different instrumented shader inventory")
        inputs = [previous/"result.json", ref/"result.json", path_for(host)/"result.json", candidate,
                  app/"Shaders"/program, root/"source"/cook.PROGRAM, root/"control"/program, cook.COOK,
                  cook.SOURCE/cook.PROGRAM, cook.SOURCE/"RayTracing/DiffuseGIComposite.hlsl",
                  HERE/"AgeCapture.h", HERE/"age_host.py", HERE/"ages.py", HERE/"quality.py",
                  HERE/"cook.py", HERE/"study.py", Path(__file__).resolve()]
        pins = {p:sha(p) for p in inputs}
        report.update(program=program, package=mounted)
        for tick in TICKS:
            baseline, mask, control = reference_controls(previous, backend, tick)
            folder = root/str(tick)
            source = shots[tick, "move"]
            observed = ages.run_child(root, app, ref, folder, source, backend, "on")
            doc, stamp = read(folder/"sample.json"), read(folder/"age.json")
            ages.check_stamp(stamp, doc, "move", backend, tick)
            values = lane(folder)
            original = previous/f"base-move-{tick}-on"
            luma = quality.luminance(folder/"frame.ppm", observed["files"]["frame.ppm"])
            other = quality.luminance(original/"frame.ppm", sha(original/"frame.ppm"))
            mae = float(np.abs(luma-other).mean())
            record = dict(tick=tick, camera=observed, stamp=stamp, control=control, mae=mae,
                          maskSize=int(mask.sum()), rawLabels=np.unique(values[:,:,1]).tolist())
            report["poses"].append(record)
            counts = classify(values, baseline, mask)
            work = max(abs(observed[k]-source[k])/source[k] for k in ("rays","hits"))
            record.update(counts=counts, maxRelativeWorkDifference=work,
                          qualified=mae <= ages.LIMIT and work <= .001 and sum(counts.values()) == record["maskSize"])
            print(tick, counts, "MAE", mae, flush=True)
        check(all(sha(p) == value for p,value in pins.items()) and files(app) == mounted and
              all(files(root/str(x["tick"])) == x["camera"]["files"] for x in report["poses"]),
              "Changed inputs or diagnostics while tracing rejection reasons")
        report.update(status="measured", qualified=all(r["qualified"] for r in report["poses"]),
                      pins={p.relative_to(ROOT).as_posix():h for p,h in pins.items()})
    except Exception as exc:
        report["error"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json", report)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend", choices=("dx12","vulkan"), required=True)
    parser.add_argument("--host", required=True)
    parser.add_argument("--reference", required=True)
    main(**vars(parser.parse_args()))
