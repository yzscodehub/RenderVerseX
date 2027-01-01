"""Offscreen incident-light controls for the calibrated 2K Cooked material suite.

All arms use the same authored camera. The source panel sits wholly behind
the eye. The blocker intersects the reflected bundle while remaining outside
the primary frustum. A sampling mode is never treated as evidence of a hit.
"""
import argparse
from datetime import datetime, timezone
import math
import os
from pathlib import Path
import struct
import subprocess

import numpy as np

from check_products import BIN, GLTF, fixture_inputs, require, sha as hash_bytes
from material_fixture import encoded
import stage_lab as lab
import check_lab

VARIANTS = ("dark", "red", "blocked")
MODES = ("direct", "diffuse", "lit")
APIS = ("dx12", "vulkan")
EYE = 1.05
FOCAL = 720 / math.tan(math.pi / 8)
RECEIVERS = {"mirror": (0.60, 0.18), "matte": (0.60, -0.17)}
LAMP_Z, STOP_Z = 1.36, 0.85
HALF_REGION = 64
# Set from the projected layout before viewing any rendered control.
# For the specular control demand a red signal, absence of the direct
# observer's signal and suppression by both visibility and mode controls.
MINIMUM_RED_GAIN = 5.0
MAXIMUM_DIRECT_DRIFT = 0.05
MINIMUM_BLOCKER_SUPPRESSION = 0.70


def ray_at(z):
    return [v * (1 + z / EYE) for v in RECEIVERS["mirror"]]


def rect(center):
    x, y = center
    u = round(1280 + FOCAL * x / EYE)
    v = round(720 - FOCAL * y / EYE)
    return [u - HALF_REGION, v - HALF_REGION, 2 * HALF_REGION, 2 * HALF_REGION]


def create(source, variant, output):
    require(variant in VARIANTS, "Unknown fixture")
    rows, gltf, files, source_hash = fixture_inputs(source)
    data = bytearray(files["source/"+BIN])

    def accessor(values, width):
        start = len(data)
        form = struct.Struct("<" + str(width) + ("I" if width == 1 else "f"))
        for value in values:
            data.extend(form.pack(*value))
        index = len(gltf["bufferViews"])
        gltf["bufferViews"].append(dict(buffer=0, byteOffset=start, byteLength=len(data)-start,
                                         target=34963 if width == 1 else 34962))
        a = dict(bufferView=index, componentType=5125 if width == 1 else 5126,
                 type="SCALAR" if width == 1 else f"VEC{width}", count=len(values))
        if width == 3:
            axes = list(zip(*form.iter_unpack(data[start:])))
            a.update(min=list(map(min, axes)), max=list(map(max, axes)))
        gltf["accessors"].append(a)
        return len(gltf["accessors"])-1

    def panel(name, xy, z, size, base, metal, roughness, emission=0.0, facing=1):
        i = len(gltf["materials"])
        uvs = [(0,0),(1,0),(1,1),(0,1)]
        pos = [(xy[0] + facing * (u * 2 - 1) * size[0], xy[1] + (v * 2 - 1) * size[1], z)
               for u,v in uvs]
        attributes = dict(POSITION=accessor(pos,3), NORMAL=accessor([(0,0,facing)]*4,3),
                          TEXCOORD_0=accessor(uvs,2), TANGENT=accessor([(facing,0,0,1)]*4,4))
        indices = accessor([(v,) for v in (0,1,2,0,2,3)],1)
        gltf["meshes"].append(dict(name=name, primitives=[dict(attributes=attributes, indices=indices,
                                                               material=i, mode=4)]))
        gltf["materials"].append(dict(name=name, doubleSided=False, emissiveFactor=[emission,0,0],
            pbrMetallicRoughness=dict(baseColorFactor=[base,base,base,1],
                                       metallicFactor=metal, roughnessFactor=roughness)))
        gltf["nodes"].append(dict(name=name,mesh=i))
        gltf["scenes"][0]["nodes"].append(i)
        rows.append(dict(index=i,name=name,mesh=i,node=i,expectedVersion=2,mode=None,
                         center=[*xy,z],radii=[*size,0],shape="flat",front=facing))

    panel("MirrorReceiver", RECEIVERS["mirror"], 0.0, (0.105,0.105), 0.94, 1.0, 0.045)
    panel("MatteReceiver", RECEIVERS["matte"], 0.0, (0.105,0.105), 0.78, 0.0, 0.80)
    panel("BackEmitter", ray_at(LAMP_Z), LAMP_Z, (0.23,0.205), 0.0, 1.0, 1.0,
          emission=0.0 if variant == "dark" else 1.0, facing=-1)
    stop = ray_at(STOP_Z)
    if variant != "blocked":
        stop[0] += 1.0
    panel("Occluder", stop, STOP_Z, (0.225,0.202), 0.0, 1.0, 1.0, facing=-1)
    require(stop[0] - 0.225 > (EYE-STOP_Z)*1280/FOCAL and LAMP_Z > EYE, "Control inside camera")
    for row in rows[-2:]:
        distance = row["center"][2]
        bounds = HALF_REGION * (EYE + distance) / FOCAL
        in_bundle = all(abs(a - b) + bounds < s for a,b,s in zip(row["center"][:2],ray_at(distance),row["radii"][:2]))
        require(in_bundle == (row["name"] == "BackEmitter" or variant == "blocked"), "Bad bundle coverage")
    gltf["buffers"][0]["byteLength"] = len(data)
    files["source/"+GLTF],files["source/"+BIN] = encoded(gltf),bytes(data)
    record = dict(schema="RVX.SceneGI.Offscreen.v1",variant=variant, units="metres", up="+Y", front="+Z",
                  parentSha256=source_hash,model="source/"+GLTF,profile="transport.profile",
                  files={n:hash_bytes(v) for n,v in files.items()}, controlVersion=2, materials=rows,
                  camera=lab.CAMERA, regions={k:rect(pos) for k,pos in RECEIVERS.items()})
    output.mkdir(parents=True,exist_ok=False)
    (output/"source").mkdir()
    for key,blob in {**files,"fixture.json":encoded(record)}.items():
        with (output/key).open("xb") as file:
            file.write(blob)
    return record


def plan(stage, api, mode, output):
    root = stage.parent
    record = lab.read(stage)
    require(api in APIS and mode in MODES and record["product"]["arm"]=="v3", "Unexpected control")
    require(record["product"]["draws"] == 16 and record["product"]["meshes"] == 16,
            "Incomplete geometry")
    original = lab.launch(root,api,record["commit"])
    require(original == record["runs"][api] and record["camera"] == lab.CAMERA, "Changed view or run identity")
    args = original["arguments"].copy()
    args[args.index("--pipeline")+1] = "deferred"
    args[args.index("--screenshot")+1] = str(output/"frame.ppm")
    args[args.index("--report")+1] = str(output/"sample.json")
    if mode != "direct":
        args.extend(("--scene-gi", mode, "--scene-gi-samples", "1"))
    env = dict(original["environment"])
    env["RVX_VALIDATION_RUN_ID"] = output.name
    key = "RVX_DX12_DEBUG_QUEUE_REPORT_PATH" if api=="dx12" else "RVX_VULKAN_VALIDATION_REPORT_PATH"
    env[key] = str(output/"native.json")
    return record,dict(arguments=args,environment=env,executable=original["executable"])


def run(stage, api, mode, expected, target):
    stage = stage.resolve(strict=True)
    target = target.resolve()
    require(target.is_relative_to(lab.HOME) and not target.exists(), "Need an unused local output")
    require(stage.is_relative_to(lab.HOME) and lab.sha(stage)==expected, "Wrong staged package")
    record,call = plan(stage,api,mode,target)
    def verify():
        require(lab.inventory(stage.parent/"app")==record["files"], "Fixture inventory changed")
        require(lab.inventory(Path(record["shaders"][api]["root"]))==record["shaders"][api]["files"],
                "Unexpected shader generation")
    verify()
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith("RVX_")}
    env.update(call["environment"])
    target.mkdir(parents=True,exist_ok=False)
    start = datetime.now(timezone.utc).isoformat()
    with (target/"host.log").open("xb") as log:
        launched = subprocess.run([call["executable"],*call["arguments"]],cwd=target,env=env,stdout=log,
                                  stderr=subprocess.STDOUT,creationflags=subprocess.CREATE_NO_WINDOW)
    files = ["host.log","frame.ppm","sample.json","native.json"]
    pinned = {f:lab.sha(target/f) for f in files if (target/f).is_file()}
    lab.save(target/"receipt.json",dict(stageSha256=expected,api=api,mode=mode,call=call,start=start,
             end=datetime.now(timezone.utc).isoformat(),exitCode=launched.returncode,files=pinned))
    verify()
    require(launched.returncode==0 and len(pinned)==4, "Failed material render, see host.log")
    check_lab.native_report(target/"native.json",api)
    report = lab.read(target/"sample.json")
    require(report["pass"] is True, "Failed sample")
    print(mode,api,report["presentedFrameSequence"],pinned["frame.ppm"])


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    sub = cli.add_subparsers(dest="command", required=True)
    src = sub.add_parser("create")
    src.add_argument("--source",type=Path,required=True)
    src.add_argument("--variant",choices=VARIANTS,required=True)
    src.add_argument("--output",type=Path,required=True)
    shot = sub.add_parser("run")
    shot.add_argument("--stage",type=Path,required=True)
    shot.add_argument("--backend",choices=APIS,required=True)
    shot.add_argument("--mode",choices=MODES,required=True)
    shot.add_argument("--sha256",required=True)
    shot.add_argument("--output",type=Path,required=True)
    args = cli.parse_args()
    if args.command=="create":
        create(args.source,args.variant,args.output)
    else:
        run(args.stage,args.backend,args.mode,args.sha256,args.output)
