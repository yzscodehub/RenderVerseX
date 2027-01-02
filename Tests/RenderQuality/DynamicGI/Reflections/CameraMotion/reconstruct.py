"""Pair the recorded wide GI camera transform with one private TAA pixel program."""
import argparse
from pathlib import Path
import shutil

import numpy as np

import ages
import cook
import precision
import quality
import reasons
import study
from study import APP, HERE, ROOT, SEEDS, TICKS, check, files, path_for, read, sha, write

VARIANTS = ("phase", "cubic")
CUBIC = """
// Separable Catmull-Rom. The positive center pair shares a bilinear sample.
// The original color support bounds still apply after reconstruction.
float4 CameraHistory(float2 uv)
{
    const float2 p = uv * RenderSize.xy - 0.5;
    const float2 base = floor(p);
    const float2 f = p - base;
    const float2 w0 = -0.5*f*(1.0-f)*(1.0-f);
    const float2 w1 = 1.0+f*f*(-2.5+1.5*f);
    const float2 w2 = f*(0.5+f*(2.0-1.5*f));
    const float2 w3 = -0.5*f*f*(1.0-f);
    const float2 mid = w1+w2;
    const float2 p0 = (base-0.5)*RenderSize.zw;
    const float2 p1 = (base+0.5+w2/mid)*RenderSize.zw;
    const float2 p2 = (base+2.5)*RenderSize.zw;
    const float3 x = float3(p0.x,p1.x,p2.x);
    const float3 y = float3(p0.y,p1.y,p2.y);
    const float3 wx = float3(w0.x,mid.x,w3.x);
    const float3 wy = float3(w0.y,mid.y,w3.y);
    float4 result = 0.0;
    [unroll] for (int j=0;j<3;++j)
    {
        [unroll] for (int i=0;i<3;++i)
            result += wx[i]*wy[j]*HistoryColor.SampleLevel(LinearClampSampler, float2(x[i],y[j]), 0.0);
    }
    return result;
}

"""


def shader(text, variant):
    check(variant in VARIANTS, "Unknown history policy")
    current = cook.change(text, "phase")
    if variant == "phase":
        return current
    marker = "struct TAAResolveOutput"
    current = reasons.once(current, marker, CUBIC+marker)
    anchor = """            historySample = HistoryColor.SampleLevel(
                LinearClampSampler, saturate(previousUV), 0.0);"""
    return reasons.once(current, anchor, """            const float2 border = RenderSize.zw*1.5;
            [branch] if (!diffuseGI && !opaqueRefraction && ResolvePolicy.w == 0.0 &&
                         reactive < 0.001 && depthMatches &&
                         length(sceneVelocityUV * RenderSize.xy) >= 0.125 &&
                         all(previousUV >= border) && all(previousUV <= 1.0 - border))
                historySample = CameraHistory(previousUV);
            else
                historySample = HistoryColor.SampleLevel(
                    LinearClampSampler, saturate(previousUV), 0.0);""")


def controls(root, backend, home, reference):
    doc = read(root/"result.json")
    check(doc["status"] == "measured" and doc["schema"] == "RVX.Room.Projection.v1" and
          doc["backend"] == backend and doc["host"] == home.name and
          doc["pins"][(home/"result.json").relative_to(ROOT).as_posix()] == sha(home/"result.json") and
          all(sha(ROOT/k) == stamp for k,stamp in doc["pins"].items()) and files(root/"base") == doc["package"],
          "Different measured host, camera controls or inputs")
    check(len(doc["poses"]) == len(TICKS) and
          all(p["opticalControl"] and p["maxRelativeWorkDifference"] <= .001 for p in doc["poses"]),
          "Missing valid precision controls")
    tables = {key:{} for key in precision.POLICIES}
    for item in doc["captures"]:
        table = tables[item["policy"]]
        key = item["tick"], item["seed"], item["arm"]
        check(key not in table and files(root/item["directory"]) == item["files"] and
              item["controls"] == reference[key]["controls"], "Changed ordinary or wide reference")
        table[key] = item
    expected = {(t, s, "move") for t in TICKS for s in SEEDS} | {
        (t, SEEDS[0], a) for t in TICKS for a in ("hold","move-repeat")}
    check(all(set(table) == expected for table in tables.values()), "Incomplete precision comparisons")
    return doc["package"], tables


def run(tag, backend, host, reference, variant):
    root = path_for(tag)
    root.mkdir()
    images = []
    doc = dict(schema="RVX.Room.Joint.v1", status="invalid", qualified=False, poses=[], captures=images,
               variant=variant, backend=backend, host=host, reference=reference,
               scope="Final display and held endpoints. No renderer speed claim.")
    try:
        home = path_for(host)
        app, mounted, source, _ = ages.stage(root, backend, "base", precision.host_record(home))
        earlier = path_for(reference)
        originals = study.evidence(read(source/"result.json"), source)
        stock, tables = controls(earlier, backend, home, originals)
        check(stock == mounted, "Different host or source package")
        key, program = reasons.compile_pixel(root, backend, lambda text: shader(text, variant), app/"Shaders")
        if variant == "phase":
            archive = path_for("motion-rebind-phase-"+backend)/"cooked"/key
            target = "DX12" if backend == "dx12" else "Vulkan"
            check(cook.parts(archive,target) == cook.parts(program,target), "Different phase-only shader")
        shutil.copyfile(program, app/"Shaders"/key)
        mounted["Shaders/"+key] = sha(program)
        check(files(app) == mounted and [k for k,v in mounted.items() if v != stock[k]] == ["Shaders/"+key],
              "More than one program or input changed")
        pins = {p:sha(p) for p in (earlier/"result.json", source/"result.json", home/"result.json",
                root/"source"/cook.PROGRAM, root/"control"/key, program, HERE/"precision.py", HERE/"quality.py",
                HERE/"reasons.py", HERE/"ages.py", HERE/"study.py", HERE/"cook.py", Path(__file__).resolve())}
        doc.update(program=key, package=mounted, limits=quality.LIMITS)
        before = dict(tables["ordinary"])
        trial = {}

        def load(item):
            if "directory" not in item:
                folder = source/item["name"]
            else:
                k = item["tick"],item["seed"],item["arm"]
                folder = (root if item is trial.get(k) else earlier)/item["directory"]
            return quality.luminance(folder/"frame.ppm", item["files"]["frame.ppm"])

        for tick in TICKS:
            base = tables["wide"][tick,SEEDS[0],"move"]
            for seed in SEEDS:
                before[tick, seed, "hold"] = originals[tick, seed, "hold"]
            work = []
            for seed, arm in [(s,"move") for s in SEEDS]+[(SEEDS[0],"hold"),(SEEDS[0],"move-repeat")]:
                name = f"{tick}-{seed}-{arm}"
                k = tick, seed, arm
                row = precision.launch(app, root/name, backend, tick, arm, seed, "wide", before[k])
                images.append(row)
                trial[k] = row
                work.extend(abs(row[c]-tables["ordinary"][k][c])/tables["ordinary"][k][c] for c in ("rays","hits"))
            candidate = trial[tick, SEEDS[0],"move"]
            for name in ("previous","current","inverse","ordinary","wide","used","previousDepthProjection"):
                check(base["matrices"][name] == candidate["matrices"][name], "Different camera matrix payload")
            old = reasons.lane(earlier/base["directory"])
            new = reasons.lane(root/candidate["directory"])
            check(np.array_equal(old[:,:,1], new[:,:,1]), "Changed GI receiver coverage")
            mask = old[:,:,1] >= .999
            summary = quality.report_pose(tick, before, trial, load)
            static = float(np.abs(load(tables["ordinary"][tick,SEEDS[0],"hold"])-
                                  load(trial[tick,SEEDS[0],"hold"])).mean())
            acceptable = (max(work) <= quality.LIMITS["workRelative"] and
                          max(static,*summary["repeatMae"]) <= quality.LIMITS["heldDrift"])
            result = dict(tick=tick, camera=summary, fullyCovered=int(mask.sum()),
                          wideReused=int(np.sum(mask & (old[:,:,0]>1.))),
                          trialReused=int(np.sum(mask & (new[:,:,0]>1.))),
                          staticDrift=static, maxRelativeWorkDifference=max(work), opticalControl=acceptable,
                          qualified=bool(summary["qualified"] and acceptable))
            doc["poses"].append(result)
            print(tick, [round(s["trial"]["mae"],3) for s in summary["scores"]],
                  [s["rejected"] for s in summary["scores"]], flush=True)
        check(all(sha(p) == stamp for p,stamp in pins.items()) and files(app) == mounted and
              all(files(root/r["directory"]) == r["files"] for r in images), "Measurement input drift")
        doc.update(status="measured", qualified=all(p["qualified"] for p in doc["poses"]),
                   pins={p.relative_to(ROOT).as_posix():stamp for p,stamp in pins.items()})
    except Exception as exc:
        doc["error"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json", doc)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend", choices=("dx12","vulkan"), required=True)
    parser.add_argument("--host", required=True)
    parser.add_argument("--reference", required=True)
    parser.add_argument("--variant", choices=VARIANTS, required=True)
    run(**vars(parser.parse_args()))
