"""Audit projection-change captures against the registered first delivery baseline."""

import argparse
import json
from pathlib import Path
import re
import struct

import numpy as np

import budget_parity
import history_parity as history
import matrix
from history_parity import BACKENDS, PROFILES, ROOT
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint


HOME = ROOT / "build/RVXBatch01"


def registered_python(ledger, label, path, arguments):
    task, = [v for f in ledger["features"] if f["id"] == "gfx-24"
             for v in f["verification"] if v["id"] == label]
    require(re.fullmatch(r"& '[^']+/python\.exe' -B -X utf8 Tests/RenderQuality/" + re.escape(arguments),
                         task["command"]), "Unexpected registered command: " + label)
    return budget_parity.registered(path, ledger, label, task["command"])


def registered_stage(ledger, label, name, copy=None):
    path = HOME / name / "stage.json"
    pin = registered_python(ledger, label, path,
                            f"SurfaceTransport/stage_lab.py --arm v3 --output build/RVXBatch01/{name}")
    stage = parse(checked_bytes(copy if copy is not None else path, pin))
    expect(stage, schema="RVX.SurfaceLab.Stage.v1", passed=True)
    expect(stage["product"], arm="v3")
    return stage, pin


def inventory_hash(entries):
    return digest(json.dumps(entries, separators=(",", ":")).encode())


def inventory(entries):
    files = {}
    for entry in entries:
        name = Path(entry["path"]).as_posix()
        require(name not in files and ".." not in Path(name).parts and not Path(name).is_absolute(),
                f"Invalid Shader inventory path {name}")
        files[name] = checksum(entry["sha256"], name)
    require(len(files) > 1, "Empty shader inventory")
    return files


def retained_generation(folder, files):
    """Use an old directory only if every name and byte matches the registered study."""
    for candidate in sorted(folder.parent.glob(f".{folder.name}-*/previous")):
        if {p.relative_to(candidate).as_posix() for p in candidate.rglob("*") if p.is_file()} != files.keys():
            continue
        if all(digest(checked_bytes(candidate / name)) == pin for name, pin in files.items()):
            return candidate
    raise ValueError(f"No intact retained shader generation for {folder.name}")


def decode_strings(data):
    strings = []
    while data:
        length, = struct.unpack_from("<I", data)
        require(length <= len(data)-4, "Truncated shader string")
        strings.append(data[4:4+length].decode("utf-8"))
        data = data[4+length:]
    return strings


def program(data, api):
    require(data[:8] == b"RVXSHD2\0" and len(data) >= 200 and struct.unpack_from("<Q",data,32)[0] == len(data),
            "Invalid shader container")
    # The four RVXSHD2 directory entries identify the key, permutation,
    # executable bytecode and reflection separately from the outer header.
    sections = []
    for field in (72,88,104,120):
        offset, size = struct.unpack_from("<QQ", data, field)
        require(offset >= 200 and offset + size <= len(data), "Invalid shader directory")
        sections.append(data[offset:offset+size])
    key, permutation, code, reflection = sections
    require(code.startswith(b"DXBC" if api == "dx12" else b"\x03\x02\x23\x07"), "Wrong shader API")
    asset, entry, target, export = decode_strings(key)
    count, = struct.unpack_from("<I",permutation)
    defines = decode_strings(permutation[4:])
    require(len(defines) == 2*count, "Malformed permutation")
    return dict(asset=asset, entry=entry, target=target, export=export,
                defines=list(zip(defines[::2], defines[1::2])), containerSha256=digest(data),
                keySha256=digest(key), permutationSha256=digest(permutation),
                codeSha256=digest(code), reflectionSha256=digest(reflection))


def read_programs(folder, api, files):
    paths = {p.relative_to(folder).as_posix(): p for p in folder.rglob("*") if p.is_file()}
    require(paths.keys() == files.keys(), "Unmatched physical Shader inventory")
    programs = {}
    for name, path in paths.items():
        data = checked_bytes(path, files[name])
        if name.endswith(".rvxshader"):
            programs[name] = program(data, api)
        else:
            require(name == f".rvx-gfx25-candidate-{api}-shaders" and not data, "Unexpected shader marker")
    return programs


def shader_delta(before, after):
    added = {k:after[k] for k in sorted(after.keys()-before.keys())}
    removed = {k:before[k] for k in sorted(before.keys()-after.keys())}
    changed = {}
    for key in sorted(before.keys() & after.keys()):
        a,b = before[key], after[key]
        if a != b:
            sections = [name for name in ("key", "permutation", "code", "reflection")
                        if a[name+"Sha256"] != b[name+"Sha256"]]
            changed[key] = dict(before=a, after=b, changedSections=sections)
    return dict(added=added, removed=removed, changed=changed,
                bytecodeChanged=[k for k,v in changed.items() if "code" in v["changedSections"]])


def shader_report(folder, api, baseline, old, new, prior, corrected):
    pins = baseline["shaders"][api]
    expect(old, cookedShaderRoot=str(folder), shaderFixtureSha256=pins["fixtureSha256"])
    require(inventory_hash(old["shaders"]) == checksum(pins["inventorySha256"], api), "Changed original inventory")
    first = inventory(old["shaders"])
    archive = retained_generation(folder, first)
    old_programs = read_programs(archive, api, first)
    for generation in (prior, corrected):
        expect(generation, root=str(folder))
    prior_root = HOME / "surface-before-clip" / api
    previous = read_programs(prior_root, api, prior["files"])
    # This pin comes from the independently registered corrected program
    # deployment, never from the first delivery's hashes.
    now = corrected["files"]
    require(inventory(new["shaders"]) == now, "Capture did not use the corrected inventory")
    ordered = [{"path":str(Path(k)), "sha256":now[k].upper()} for k in sorted(now)]
    new_hash = inventory_hash(ordered)
    expect(new, shaderFixtureSha256=corrected["receiptSha256"])
    history.check_shaders(new, folder, {"inventorySha256":new_hash}, legacy=False)
    current = read_programs(folder, api, now)
    return dict(baseline=dict(root=str(archive), files=first, **pins),
                beforeClip=dict(root=str(prior_root), files=prior["files"], fixtureSha256=prior["receiptSha256"]),
                current=dict(root=str(folder), files=now, inventorySha256=new_hash,
                             fixtureSha256=corrected["receiptSha256"]),
                baselineToCurrent=shader_delta(old_programs,current),
                beforeClipToCurrent=shader_delta(previous,current))


def read_study(build, ledger, baseline, prefix, api, profile, exe_hash, legacy):
    run = f"{prefix}-capture-{profile}-{api}"
    root = build / "RealScene/Captures" / run
    path = root / "study.json"
    command = budget_parity.capture_command(run, api, profile, None)
    pin = budget_parity.registered(path, ledger, run, command)
    if legacy:
        require(pin == baseline["studySha256"][run], "Original study differs from registered matrix")
    matrix.check_inventory(root, True, api)
    study = parse(checked_bytes(path,pin))
    expect(study, runId=run, sourceCommit=baseline["sourceCommit"], executableSha256=exe_hash)
    budget_parity.validate_study(study, None)
    shader = build / "Tests/Fixtures/Gfx25CandidateShaders" / BACKENDS[api]
    expect(study, cookedShaderRoot=str(shader))
    frames = {}
    for item in matrix.capture_set(study,api,profile):
        frame = history.read_frame(root, study, item, shader, baseline, legacy)
        artifact = frame["frame"]
        sample = parse(checked_bytes(Path(artifact["report"]),artifact["reportSha256"]))
        d, v = sample["renderDiagnostics"], sample["visualContractReceipt"]
        require("workBudget" not in d and "gpuSceneBudget" not in d and "shutdownWorkBudget" not in d,
                "Unexpected metering in projection replay")
        post = d["postProcessActualExecution"]
        frame["camera"] = dict(view=v["cameraBookmarkId"], tick=v["captureTick"], seed=v["deterministicSeed"],
                               fixedTime=[v["fixedTimeNumerator"],v["fixedTimeDenominator"]],
                               camera=uint(d,"activeCameraIdentity",minimum=1), cutRevision=uint(d,"activeCameraCutRevision"),
                               jitter=post["currentJitterPixels"], previousJitter=post["previousJitterPixels"],
                               exposure=post["exposureMode"])
        frame["gpuScene"] = {k:uint(d,k) for k in ("gpuSceneCurrentBufferSetCount","gpuSceneResidentVersion",
                             "gpuSceneAllocationBytes","gpuSceneFrameUploadBytes","gpuSceneCumulativeUploadBytes")}
        frame["sceneRevision"] = v["captureSceneRevision"]
        frames[item["scene"]] = frame
    return study, frames, dict(runId=run, command=command, studySha256=pin, executableSha256=exe_hash,
                               shaderFixtureSha256=study["shaderFixtureSha256"], adapter=matrix.GPU)


def region_delta(a,b):
    delta = np.abs(a.astype(np.int16) - b)
    worst = delta.max(axis=2)
    def details(block):
        return dict(differentPixels=int(np.count_nonzero(block.max(axis=2))),
                    peakAbsoluteChannelError=int(block.max()), meanAbsoluteChannelError=float(block.mean()))
    rows, cols = worst.shape
    regions = []
    for y in range(4):
        for x in range(4):
            x0,x1,y0,y1 = x*cols//4,(x+1)*cols//4,y*rows//4,(y+1)*rows//4
            regions.append(dict(rect=[x0,y0,x1-x0,y1-y0], **details(delta[y0:y1,x0:x1])))
    ys,xs = np.nonzero(worst)
    bounds = ([int(xs.min()),int(ys.min()),int(xs.max()-xs.min()+1),int(ys.max()-ys.min()+1)] if xs.size else None)
    return dict(regions=regions, changedBounds=bounds, overOne=int((worst>1).sum()),
                overSixteen=int((worst>16).sum()), channels={
                    name:dict(changed=int(np.count_nonzero(delta[...,i])), peak=int(delta[...,i].max()),
                              meanAbsoluteError=float(delta[...,i].mean())) for i,name in enumerate("RGB")})


def compare(before, after):
    expect(after, camera=before["camera"])
    pair = history.compare(before,after)
    def image(frame):
        data = checked_bytes(Path(frame["image"]),frame["imageSha256"])
        return np.frombuffer(data,np.uint8,offset=len(matrix.HEADER)).reshape(1440,2560,3)
    a,b = before["frame"],after["frame"]
    detail = region_delta(image(a),image(b))
    require(sum(v["differentPixels"] for v in detail["regions"]) == pair["rgb8"]["differentPixels"],
            "Regional and full-frame differences disagree")
    pair["rgb8"].update(detail)
    pair.update(baseline=a, camera=before["camera"], arguments=before["arguments"],
                baselineGpuScene=before["gpuScene"], currentGpuScene=after["gpuScene"],
                sameGpuScene=before["gpuScene"] == after["gpuScene"],
                baselineSceneRevision=before["sceneRevision"], currentSceneRevision=after["sceneRevision"],
                sameFeatures=all(a["execution"][k] == b["execution"][k] for k in
                                 ("enabledFeatures","unsupportedFeatures","fallbackReasons","fallbackDiagnostics",
                                  "executedTier","textureIBL","aoConsumed","taaExecuted","roomDiffuseGICompleted")))
    return pair


def collect(prefix, path, staged_counts):
    require(re.fullmatch("[a-zA-Z0-9-]+",prefix) and prefix != "delivery01", "Invalid prefix")
    ledger = parse(checked_bytes(ROOT / "feature_list.json"))
    baseline, matrix_hash = history.registered_matrix(path,ledger)
    registered_python(ledger,"delivery-matrix",path.absolute(),
                      "Delivery/matrix.py --build build/win_x64_release --prefix delivery01 --output build/RVXBatch01/matrix.json")
    prior, prior_hash = registered_stage(ledger,"transport-stage-v3","surface-lab-v3",HOME/"surface-before-clip/stage.json")
    corrected, corrected_hash = registered_stage(ledger,"transport-stage-clip-v3","surface-clip-v3")
    build = Path(baseline["build"])
    host = build / "Samples/RenderVerseSamples/Release/RenderVerseSamplesCooked.exe"
    current_hash = digest(checked_bytes(host)).upper()
    expect(corrected, commit=baseline["sourceCommit"], executableSha256=current_hash.lower())
    for scene,package in matrix.PACKAGES.items():
        root = host.parent / "Assets" / package
        catalog,manifest = root/"catalog.json",root/"renderverse-samples.json"
        info = baseline["catalogs"][scene]
        expect(info,root=str(root),path=str(catalog),manifest=str(manifest))
        checked_bytes(catalog,info["sha256"])
        fixed = matrix.read_fixed_time(parse(checked_bytes(manifest,info["manifestSha256"])),scene)
        require(fixed == baseline["fixedTimes"][scene], "Changed launch timing")
    archived = {item["runId"]:item for item in baseline["captures"]}
    require(len(archived) == len(baseline["captures"]) == 16, "Incomplete original capture set")
    shaders, studies, pairs = {}, [], []
    for api, backend in BACKENDS.items():
        first = None
        for profile in PROFILES:
            old, left, source = read_study(build,ledger,baseline,baseline["prefix"],api,profile,
                                           baseline["executableSha256"],True)
            new, right, target = read_study(build,ledger,baseline,prefix,api,profile,current_hash,False)
            studies.append(dict(baseline=source,current=target))
            if first is None:
                first = old,new
                folder = build/"Tests/Fixtures/Gfx25CandidateShaders"/backend
                shaders[api] = shader_report(folder,api,baseline,old,new,prior["shaders"][api],corrected["shaders"][api])
            else:
                for reference,actual in zip(first,(old,new)):
                    expect(actual,shaders=reference["shaders"],shaderFixtureSha256=reference["shaderFixtureSha256"])
            for scene in matrix.PACKAGES:
                row = left[scene]["frame"]
                require(row == archived.pop(row["runId"]), "Inconsistent baseline receipt: "+row["runId"])
                pairs.append(compare(left[scene],right[scene]))
    checked_bytes(host,current_hash)
    verdict = history.verdict(pairs,staged_counts)
    # Preserve the original combined staged/image gate as evidence; a measured
    # pixel delta is a reportable outcome of this projection change.
    verdict["passed"] = not staged_counts or verdict["stagedCountsValid"]
    flags = ("sameImage","strictEquivalent","sameExecutionWork","sameTransparentOrder","sameFeatures",
             "samePassOrder","expectedPassOwners","sameHistory","sameGpuScene",
             "stagedCountsValid","stagedCountsAccepted")
    return dict(schema="RVX.ProjectionParity.v1",prefix=prefix,baselineSha256=matrix_hash,evidenceComplete=True,
                sourceCommit=baseline["sourceCommit"],baselineExecutableSha256=baseline["executableSha256"],
                currentExecutableSha256=current_hash,priorStageSha256=prior_hash,correctedStageSha256=corrected_hash,
                shaderComparison=shaders, studies=studies,pairs=pairs,**verdict,
                matchingPairs={k:sum(row[k] for row in pairs) for k in flags},visualApproval=False,
                scope="passed requires complete evidence and, when selected, valid staged counts. The original "
                      "strictEquivalent and stagedCountsAccepted comparisons retain all image differences. "
                      "Regions are a fixed 4x4 grid in top-left x,y,width,height pixels. GPUScene counters are "
                      "separate from drawing work. Captures identify the selected adapter, not the driver build. "
                      "A changed program in an inventory does not establish its execution or isolate a cause.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix",required=True)
    parser.add_argument("--baseline",type=Path,required=True)
    parser.add_argument("--output",type=Path,required=True)
    parser.add_argument("--staged-counts",action="store_true")
    args = parser.parse_args()
    try:
        result = collect(args.prefix,args.baseline,args.staged_counts)
        matrix.write_output(args.output,result)
    except (OSError,ValueError,KeyError,TypeError,IndexError,AttributeError,OverflowError,struct.error) as exc:
        parser.error(str(exc))
    print(f"{args.output}: {result['matchingPairs']}")
    if not result["passed"]:
        raise SystemExit(1)
