"""Check the two native archives independently of the probe and screenshot gates."""
import argparse
import json
from pathlib import Path
import re
import struct

from matrix import checked_bytes, checksum, digest, expect, parse, require
from probe_shader_pair import FIXTURES, ROOT, inspect, load


SCREEN = "RayTracing/ScreenDiffuseGI.hlsl"
HARDWARE = "RayTracing/SceneDiffuseGI.hlsl"
ENTRIES = {"DiffuseGIRayGen","DiffuseGIMiss","DiffuseGIAnyHit","DiffuseGIClosestHit"}
FIELDS = ("keySha256","codeSha256","permutationSha256","reflectionSha256")


GATHER = "RayTracing/GatherDiffuseGI.hlsl"
SURFACE = "RayTracing/SurfaceDiffuseGI.hlsl"
RADIANCE = "RayTracing/RadianceDiffuseGI.hlsl"
ADAPTIVE = "RayTracing/AdaptiveDiffuseGI.hlsl"
ADAPTIVE_PLAN = "RayTracing/SceneGIAdaptivePlan8.hlsl"
COMPUTE = ("RayTracing/SceneGIProbePlan8.hlsl","RayTracing/SceneGIProbeGather8.hlsl")
RAY_ASSETS = {"screen": SCREEN, "gather": GATHER, "surface": SURFACE, "radiance": RADIANCE, "adaptive": ADAPTIVE}
REFERENCE_COUNTS = {"screen": 147, "gather": 151, "surface": 157, "radiance": 161, "adaptive": 165}
ADAPTIVE_REFERENCE = "gi56seal"


def check_adaptive_loader(path, data, platform, item):
    """Check the five new programs with no defines against ShaderArtifact.cpp."""
    backend = {"DX12":3, "Vulkan":4}[platform]
    stage = {"CSMain":32, "DiffuseGIRayGen":256, "DiffuseGIAnyHit":512,
             "DiffuseGIClosestHit":1024, "DiffuseGIMiss":2048}.get(item["entry"])
    require(stage and struct.unpack_from("<6I", data, 8) == (2, 0x01020304, 200, backend, stage, 0) and
            struct.unpack_from("<Q", data, 40)[0] == 17 and not any(data[136:200]),
            "Wrong adaptive loader header " + path)
    offset = 200
    for field in (72, 88, 104, 120):
        start, size = struct.unpack_from("<QQ", data, field)
        require(start == offset and size > 0, "Invalid adaptive section directory " + path)
        offset += size
    require(offset == len(data), "Trailing or truncated adaptive data " + path)

    # The request consists of two length-prefixed strings, backend, stage
    # and zero defines. The runtime opens the file named by this FNV-1a hash.
    def serialized(text):
        raw = text.encode("utf8")
        return struct.pack("<I", len(raw)) + raw
    request = serialized(item["asset"]) + serialized(item["entry"]) + struct.pack("<III", backend, stage, 0)
    value = 0xcbf29ce484222325
    for byte in request:
        value = ((value ^ byte) * 0x100000001b3) & 0xffffffffffffffff
    expected = FIXTURES / platform / platform / f"{value:016x}.rvxshader"
    require(path == expected.as_posix() and struct.unpack_from("<Q", data, 48)[0] == value,
            "Adaptive permutation or loader path mismatch " + path)


def adaptive_inventory(root, pins, platform):
    # gather_schedule imports the historical constants above. Load the
    # canonical identity check only when the adaptive control is selected.
    from gather_schedule import runtime_identity

    stages, _ = inspect(root, pins, platform)
    folder = FIXTURES / platform
    marker = (folder / f".rvx-gfx25-candidate-{platform.lower()}-shaders").as_posix()
    files = {name:pin for name,pin in pins.items() if folder in Path(name).parents}
    require(files.keys() == stages.keys() | {marker} and files[marker] == digest(b""),
            "Unexpected shader directory contents " + platform)
    fixture = folder.with_suffix(".sha256").as_posix()
    lines = checked_bytes(root / fixture, pins[fixture]).decode("ascii").splitlines()
    require(len(lines) == len(files) + 2 and
            re.fullmatch(r"RVX\.ShowcaseShaderFixture\.v2 " + platform + r" [0-9a-f]{20}", lines[0]) and
            re.fullmatch("[0-9a-f]{64}", lines[1]) and
            lines[2:] == [f"{files[name]}  {Path(name).relative_to(folder).as_posix()}" for name in sorted(files)],
            "Adaptive fixture does not describe its archive " + platform)
    for name, item in stages.items():
        data = checked_bytes(root / name, pins[name])
        item["runtimeIdentity"] = runtime_identity(data)
        if item["asset"] in (ADAPTIVE, ADAPTIVE_PLAN):
            check_adaptive_loader(name, data, platform, item)
    return stages


def compare_programs(before,after,variant="screen"):
    require(variant in RAY_ASSETS,"Unknown stage family")
    require(before.keys()<=after.keys(),"A previously shipped stage is missing")
    changed = {}
    if variant=="adaptive":
        require(len(before)==REFERENCE_COUNTS[variant],"Unexpected adaptive reference program count")
        require(not any(v["asset"] in (ADAPTIVE,ADAPTIVE_PLAN) for v in before.values()),
                "Adaptive program already present")
        for name, item in after.items():
            checksum(item.get("runtimeIdentity"),name)
        for name, item in before.items():
            require(all(k in item and k in after[name] and item[k]==after[name][k]
                        for k in ("asset","entry","target","export","defines","runtimeIdentity")),
                    "Changed shipped loader identity "+name)
        old_codes = {item["codeSha256"] for item in before.values()}
    if variant=="radiance":
        require(len(before)==REFERENCE_COUNTS[variant],"Unexpected radiance reference program count")
        require(not any(item["asset"]==RADIANCE for item in before.values()),"Radiance library already present")
    if variant=="surface":
        require(len(before)==REFERENCE_COUNTS[variant],"Unexpected surface reference program count")
        require(not any(item["asset"]==SURFACE for item in before.values()),"Surface library already present")
        # Gather8 now encodes the diagnostic reason separately from the pixel.
        # Its key, permutation and reflection must still match the shipped stage.
        names = [name for name,item in before.items() if item["asset"]==COMPUTE[1]]
        require(len(names)==1,"Expected exactly one shipped Gather8 program")
        name = names[0]
        for stage in (before[name],after[name]):
            expect(stage,asset=COMPUTE[1],entry="CSMain",target="cs_6_0",export="CSMain",defines=[])
        changed[name] = dict(before=before[name],after=after[name],changedSections=["code"])
    for name,item in before.items():
        differences = [key for key in FIELDS if item[key]!=after[name][key]]
        require(differences==(["codeSha256"] if name in changed else []),"Unexpected program delta "+name)
    new = sorted(after.keys()-before.keys())
    ray = RAY_ASSETS[variant]
    expected = {(ray,e) for e in ENTRIES}
    if variant=="gather":
        expected.update((path,"CSMain") for path in COMPUTE)
    if variant=="adaptive":
        expected.add((ADAPTIVE_PLAN,"CSMain"))
    require(len(new)==len(expected) and {(after[k]["asset"],after[k]["entry"]) for k in new}==expected,
            "Wrong ray-tracing or compute stage inventory")
    for key in new:
        current = after[key]
        if variant=="adaptive":
            require(current["codeSha256"] not in old_codes,"Adaptive program aliases shipped bytecode "+key)
        if current["asset"] in COMPUTE or current["asset"]==ADAPTIVE_PLAN:
            expect(current,entry="CSMain",target="cs_6_0",export="CSMain",defines=[])
            continue
        expect(current,asset=ray,target="lib_6_3",export=current["entry"],defines=[])
        if variant=="adaptive":
            continue
        baselines = {"radiance": (HARDWARE,SCREEN,GATHER,SURFACE), "surface": (HARDWARE,GATHER)}
        for asset in baselines.get(variant, (HARDWARE,)):
            old, = [v for v in before.values() if v["asset"]==asset and v["entry"]==current["entry"]]
            require(old["codeSha256"]!=current["codeSha256"],"New stage aliases "+asset)
    result = dict(existingPrograms=len(before),existingPayloadsIdentical=not changed,
                  containerDifferences=sum(before[n]["containerSha256"]!=after[n]["containerSha256"] for n in before),
                  added={name:after[name] for name in new})
    if changed:
        result.update(unchangedPrograms=len(before)-len(changed),changed=changed)
    if variant=="adaptive":
        result.update(existingRuntimeIdentitiesIdentical=True,
                      runtimeIdentities={name:before[name]["runtimeIdentity"] for name in sorted(before)})
    return result


def collect(before,after,result,variant="screen"):
    if variant=="adaptive":
        require(before==ADAPTIVE_REFERENCE,"Adaptive comparison requires the gi56seal input archive")
    ledger = parse(checked_bytes(ROOT/"feature_list.json"))
    archive,source=load(before,ledger)
    release,target=load(after,ledger)
    host="Samples/RenderVerseSamples/Release/RenderVerseSamplesCooked.exe"
    require(source[host]!=target[host],"Unchanged host")
    for tag,folder,files in (("before",archive,source),("after",release,target)):
        result[tag]=dict(index=digest(checked_bytes(folder/"index.json")),host=files[host])
    def assets(files):
        return {n:pin for n,pin in files.items() if n!=host and FIXTURES not in Path(n).parents}
    require(assets(source)==assets(target) and len(assets(source))>=8,"Manifest or asset catalog drift")
    for platform in ("DX12","Vulkan"):
        if variant=="adaptive":
            original = adaptive_inventory(archive,source,platform)
            updated = adaptive_inventory(release,target,platform)
        else:
            original,_ = inspect(archive,source,platform)
            updated,_ = inspect(release,target,platform)
        require(len(original)==REFERENCE_COUNTS[variant],"Unexpected reference program count")
        result["platforms"][platform]=compare_programs(original,updated,variant)
    result["passed"]=True


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--variant",choices=RAY_ASSETS,default="screen")
    parser.add_argument("--before",required=True)
    parser.add_argument("--after",required=True)
    parser.add_argument("--output",type=Path,required=True)
    args=parser.parse_args()
    report=dict(schema="RVX.ScreenGIPrograms.v1",passed=False,platforms={},errors=[],
                scope="Compare keys, permutations, bytecode and reflection. Outer archive metadata can change.")
    with args.output.open("x",encoding="utf8") as out:
        try:
            report["variant"]=args.variant
            if args.variant=="adaptive":
                report["scope"]="Preserve gi56seal paths and all loader bytes except contentHash and its verified payloadHash. Require four adaptive ray exports and one planner."
            collect(args.before,args.after,report,args.variant)
        except Exception as exc:
            report["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(report,out,indent=2,allow_nan=False)
        out.write("\n")
    print(report["errors"],{k:(v["existingPrograms"],len(v["added"])) for k,v in report["platforms"].items()})
    raise SystemExit(0 if report["passed"] else 1)
