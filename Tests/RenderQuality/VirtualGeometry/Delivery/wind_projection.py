"""Quantify the authored wind displacement relative to the unbent L0 ray source.

Use referenced positive UV1 weights, the actual captured Hero jitter and the
authored TRS of every instance. There is no claim of per-pixel visibility,
occlusion agreement or a hardware ray miss from projected vertex distances.
"""
import argparse
from collections import Counter
import json
import math
from pathlib import Path
import re

import numpy as np
import scene_page_inputs as source
import geometry_projection as projection
import joint_run as joint
from matrix import checked_bytes, digest, expect, parse, require, uint
from page_projection import MATRIX_PREFIXES
from rt_index_windows import wind_evidence

LAB,ROOT = joint.LAB,joint.ROOT
NAME = "rainfall-gorge"
EXTENT = (2560,1440)
WIDTH = 0.12
OMEGA = 1.8
STEP = float(np.float32(1/60))


def vector(wind):
    require(type(wind) is list and len(wind)==3 and
            all(type(x) in (int,float) and math.isfinite(x) for x in wind), "Invalid wind")
    v = np.asarray(wind,dtype=np.float32)
    v[1] = 0
    return v * np.float32(WIDTH/max(1.,math.hypot(float(v[0]),float(v[2]))))


def referenced(mesh):
    uv = mesh.attributes["uv1"]
    require(uv.shape==(len(mesh.positions),2) and np.isfinite(uv).all(),"Invalid UV1 field")
    indices = np.unique(mesh.triangles)
    require(len(indices)>0 and indices.min()>=0 and indices.max()<len(uv),"Out-of-range mesh reference")
    active = (uv[:,0]==-32768.) & (uv[:,1]>0)
    used = indices[active[indices]]
    require(len(used)>0 and mesh.indexStride==4,"Expected a referenced wind mesh")
    return mesh.positions[used], np.minimum(uv[used,1],1.0), int(active[mesh.triangles].any(axis=1).sum())


def offset(pos,weights,tick,wind):
    require(type(tick) is int and tick>0,"A positive simulation tick is required")
    time = (tick-1)*STEP
    phase = np.float32(math.fmod(time,2.*math.pi/OMEGA)*OMEGA)
    wave = phase+(pos[:,0]*np.float32(.37)+pos[:,2]*np.float32(.23))
    return (np.sin(wave)*weights*weights)[:,None]*vector(wind)


def spatial(local,world):
    matrix = np.asarray(world,dtype=np.float64)
    require(matrix.shape==(4,4) and np.isfinite(matrix).all() and
            np.array_equal(matrix[3],[0.,0.,0.,1.]),"Expected affine author matrix")
    return local@matrix[:3,:3].T+matrix[:3,3]


def pixels(world,view):
    clip = world@view[:3]+view[3]
    w = clip[:,3]
    valid = ((w>0.) & (np.abs(clip[:,0])<=w) & (np.abs(clip[:,1])<=w) &
             (clip[:,2]>=0.) & (clip[:,2]<=w))
    xy = np.zeros((len(w),2),dtype=np.float64)
    xy[valid] = clip[valid,:2] / w[valid,None] * (np.asarray(EXTENT)/2)
    return xy,valid


def stats(values):
    a = np.concatenate(values)
    require(a.ndim==1 and len(a) and np.all(np.isfinite(a)) and np.all(a>=0),"Insufficient displacement samples")
    p = np.quantile(a,[.5,.95,.99],method="higher")
    return dict(count=len(a),median=float(p[0]),p95=float(p[1]),p99=float(p[2]),maximum=float(a.max()))


def evaluate(meshes,instances,wind,tick,view):
    cache = {}
    distances,motions,screen = [],[],[]
    selected = Counter()
    out = Counter()
    for actor in instances:
        idx = actor["mesh"]
        m = meshes[idx]
        if idx not in cache:
            if not wind_evidence(m)["classifierInputsPresent"]:
                cache[idx] = None
            else:
                local,weights,faces = referenced(m)
                require(np.isfinite(local).all(),"Nonfinite position")
                delta = offset(local,weights,tick,wind)
                speed = delta-offset(local,weights,tick-1,wind)
                cache[idx] = local,delta,faces,np.linalg.norm(delta,axis=1),np.linalg.norm(speed,axis=1)
        if cache[idx] is None:
            continue
        local,delta,triangles,mag,speed = cache[idx]
        selected[idx] += 1
        require(actor["reason"]=="wind-uv-marker","Incorrect eligibility for a moving mesh")
        # The vertex program adds the offset in world space *after* the
        # instance transform. Do not rotate or scale the wind a second time.
        positions = spatial(local,actor["world"])
        rest,in_rest = pixels(positions,view)
        bent,in_bent = pixels(positions+delta,view)
        both = in_rest & in_bent
        out["frustumCrossings"] += int(np.count_nonzero(in_rest!=in_bent))
        out["inFrustumInstances"] += int(both.any())
        out["windTrianglesExpanded"] += triangles
        distances.append(mag)
        motions.append(speed)
        screen.append(np.linalg.norm((rest-bent)[both],axis=1))
    out["uniqueWindMeshes"] = len(selected)
    out["windInstances"] = sum(selected.values())
    out["windTrianglesUnique"] = sum(cache[i][2] for i in selected)
    limit = float(np.linalg.norm(vector(wind)))
    delta = stats(distances)
    movement = stats(motions)
    require(delta["maximum"]<=limit+1.e-6 and movement["maximum"]<=2.*limit*math.sin(OMEGA*STEP/2.)+2.e-6,
            "Displacement exceeds the analytic bound")
    return dict(counts=dict(out),worldMeters=delta,perTickMeters=movement,screenPixels=stats(screen),
                pointsAboveOnePixel=int(sum(np.count_nonzero(x>1.) for x in screen)))


def checked_launch(envelope,prefix,api):
    require(prefix in MATRIX_PREFIXES, "Expected a registered full matrix prefix")
    expect(envelope,passed=True,evidenceComplete=True,errors=[],performanceQualification=False)
    report = envelope["data"]
    expect(report,schema="RVX.JointSceneLaunch.v1",prefix=prefix,runId=prefix+"-gorge-joint-"+api,
           scene=NAME,backend=api,role="joint")
    return report


def collect(ledger,prefix):
    record = joint.source_record(ledger,"gorge")
    meshes = source.mesh_inventory(checked_bytes(ROOT/record["meshPath"],record["meshSha256"]))
    actors = parse(checked_bytes(ROOT/record["instancesPath"],record["instancesSha256"]))
    nodes = source.model_fields(checked_bytes(ROOT/record["modelPath"],record["modelSha256"]))
    require(actors==source.instance_rows(nodes,meshes,record["materials"]),"Unbound instance transforms")
    wire = joint.load_evidence(ledger,"vg63-wire",LAB/"vg63-wire.json")
    expect(wire,passed=True,evidenceComplete=True,errors=[])
    truth = wire["scenes"][NAME]
    layout = checked_bytes(ROOT/"Samples/RenderVerseSamples/Showcases/RainfallGorge/Scene.json")
    wind = parse(layout)["wind"]
    generated = checked_bytes(joint.scene.BUILD/"Samples/RenderVerseSamples/generated/GorgeLayout.cpp")
    matched, = re.findall(r"RVX_GORGE_WIND = Vec3\((.+)\);",generated.decode())
    values = [float(v) for v in re.findall(r"float\(([^)]+)\)",matched)]
    require(values==wind and vector(wind).any(),"Changed wind channel")
    manifest = parse(checked_bytes(ROOT/record["manifestPath"],record["manifestSha256"]))
    sample, = (r for r in manifest["samples"] if r["id"]==NAME)
    camera, = (r for r in sample["cameraBookmarks"] if r["id"]=="hero")
    require(sample["fixedTime"]["numerator"]==1 and sample["fixedTime"]["denominator"]==60,"Different clock")
    original = projection._view_projection(camera,EXTENT)
    evidence = {}
    for api in joint.APIS:
        label = prefix+"-gorge-joint-"+api
        envelope = joint.load_evidence(ledger,label,LAB/(label+".json"))
        report = checked_launch(envelope,prefix,api)
        require([f["tick"] for f in report["frames"]]==[118,119,120],"Missing final camera samples")
        for row in report["frames"]:
            for field in ("velocityDraws","directionalDraws","frame"):
                uint(row,field,minimum=1)
            require(row["geometry"]["meshIndex"]==214 and row["surfaces"]["velocity"] and
                    row["surfaces"]["depth"],"Missing runtime mesh or velocity inputs")
        evidence[api] = dict(reportSha256=digest(checked_bytes(LAB/(label+".json"))),
                             frames=[{k:f[k] for k in ("tick","frame","jitter","directionalDraws","velocityDraws")}
                                     for f in report["frames"]])
    observed = []
    for dx,vk in zip(evidence["dx12"]["frames"],evidence["vulkan"]["frames"],strict=True):
        require(dx["jitter"]==vk["jitter"],"No common camera sampling offset")
        item = evaluate(meshes,actors,wind,dx["tick"],projection._apply_jitter(original,dx["jitter"],EXTENT))
        expect(item["counts"],uniqueWindMeshes=truth["windUInt32ClassifierMeshes"],
               windInstances=truth["windUInt32ClassifierInstances"])
        observed.append(dict(tick=dx["tick"],**item))
    target = ("Render/Shaders/Include/NatureWind.hlsli","Render/Shaders/DefaultLit.hlsl",
              "Render/Shaders/ObjectVelocity.hlsl","Render/Shaders/DepthOnly.hlsl",
              "Render/Private/Renderer/SceneRenderer.cpp","Render/Private/RayTracing/RayTracingScene.cpp",
              "Engine/Private/Engine.cpp")
    return dict(wind=wind,maximumMeters=float(np.linalg.norm(vector(wind))),scene=NAME,
                layoutSha256=digest(layout),compiledLayoutSha256=digest(generated),
                inputs={k:record[k]for k in ("meshSha256","modelSha256","instancesSha256","manifestSha256")},
                sourceFiles={name:digest(checked_bytes(ROOT/"Source/Runtime"/name)) for name in target},
                frames=observed,measurements=evidence)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--prefix",required=True,choices=MATRIX_PREFIXES)
    cli.add_argument("--output",required=True,type=Path)
    args = cli.parse_args()
    summary = dict(schema="RVX.WindSourceDisplacement.v1",prefix=args.prefix,errors=[],passed=False,evidenceComplete=False,
                   screenCoverage=False,hardwareRayAccuracy=False,performanceQualification=False,visualApproval=False,
                   scope="One sample per referenced, positively weighted instance vertex. CPU float wind model "
                         "relative to rest geometry. Screen distances include only points still inside the Hero "
                         "frustum and ignore occlusion, transparency and alpha. No measured ray miss is inferred.")
    try:
        result = collect(parse(checked_bytes(ROOT/"feature_list.json")),args.prefix)
        summary.update(**result,passed=True,evidenceComplete=True)
    except (KeyError,ValueError,TypeError,OSError,RuntimeError,IndexError,OverflowError) as exc:
        summary["errors"] = [str(exc)]
    from matrix import write_output
    write_output(args.output,summary)
    print(summary.get("frames",summary["errors"]))
    return 0 if summary["passed"] else 1


if __name__=="__main__":
    raise SystemExit(main())
