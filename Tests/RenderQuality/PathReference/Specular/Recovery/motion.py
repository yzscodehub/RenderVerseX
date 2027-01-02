"""Ablate the moving-irradiance projection without changing production or disabling feedback."""
import argparse
import itertools
import os
from pathlib import Path
import shutil
import subprocess
import sys

import numpy as np
import compare_recovery as compare
from compare_recovery import capture,evidence,experiment,history_host
from capture import HOME,ROOT,require,digest,verify,cook

HERE=Path(__file__).resolve().parent
TAA="PostProcess/TAA.hlsl"
SCHEMA="RVX.Irradiance.MotionIsolation.v1"
VARIANTS=("center","precise","both")


def shader(source,variant):
    require(variant in VARIANTS and "RVX_MOTION_STUDY" not in source,"Unknown or nested study")
    if variant in ("center","both"):
        source=history_host.once(source,"    const float2 uv = input.TexCoord;",
              """    const float2 uv = ResolvePolicy.z > 0.5 && ResolvePolicy.w == 2.0
        ? (float2(pixel)+0.5) / float2(extent) : input.TexCoord;""")
    if variant in ("precise","both"):
        begin=source.index("bool TryReprojectDiffuseReceiver(")
        end=source.index("struct CurrentColorNeighborhood",begin)
        block=source[begin:end]
        for key in ("float4 previousClip", "float3 previousNDC", "float2 rasterUV", "float2 previousUV",
                    "float2 samplePosition", "float2 phase", "float denominator","float expectedDepth","float weight"):
            block=history_host.once(block,"const "+key+" =","const precise "+key+" =")
        block=history_host.once(block,"    float3 color = 0.0;","    precise float3 color = 0.0;")
        source=source[:begin]+block+source[end:]
    return "// RVX_MOTION_STUDY "+variant+"\n"+source


def control_program(installed, compiled, expected, pins):
    identity = digest(installed)
    require(identity == expected and pins.setdefault(installed, identity) == identity,
            "Changed installed motion control")
    pins[compiled] = digest(compiled)
    return installed


def programs(root,package,recipe,variant,pins):
    src=root/"source"
    src_ref=HOME/package/"source"
    require(cook.inventory(src_ref)==recipe["sources"],"Unexpected measured source")
    shutil.copytree(src_ref,src)
    api = {"vulkan":"Vulkan","dx12":"DX12"}[recipe["backend"]]
    catalog=capture.read(src/"Programs.rvxshadercatalog.json")
    row,=[q for q in catalog["programs"] if q["asset"]==TAA and q["entry"]=="PSResolve"
          and q["stage"]=="Pixel" and api in q["backends"]]
    spec=root/"motion.rvxshadercatalog.json"
    cook.write(spec,{**catalog,"programs":[row]})
    original=cook.hybrid.pilot.compile_one(root,spec,api,"control")
    baseline=cook.parts(original,api)
    key=original.relative_to(root/"control").as_posix()
    installed=HOME/package/"Shaders"/key
    require(key not in recipe["changed"] and baseline==cook.parts(installed,api),
            "Control differs from stock")
    source=src/TAA
    if variant == "control":
        # Use the exact package bytes for a second ABBA run with no change
        # to the shader. The separate compiler check above still applies.
        pins[spec] = digest(spec)
        pins[source] = recipe["sources"][TAA]
        return control_program(installed, original, recipe["shaders"][key], pins), key
    source.write_text(shader(source.read_text("utf-8-sig"),variant),encoding="utf8",newline="\n")
    test=cook.hybrid.pilot.compile_one(root,spec,api,"candidate")
    require(test.relative_to(root/"candidate").as_posix()==key and
            cook.inventory(src)=={**recipe["sources"],TAA:digest(source)},"Expanded shader delta")
    cook.hybrid.compatible(baseline,cook.parts(test,api))
    for f in (spec,original,source,test):
        pins[f]=digest(f)
    return test,key


def frame(live,root,settings,ordinal):
    target=root/(root.name+f"-{ordinal}")
    target.mkdir()
    folder=target/"move-120-2603"
    folder.mkdir()
    cmd=capture.command(target,folder,live,"move",120,2603,settings)
    capture.write_json(folder/"command.json",cmd)
    blank={k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_","GTEST_"))}
    with (folder/"host.log").open("xb") as f:
        subprocess.run(cmd["args"],cwd=folder,stdout=f,stderr=subprocess.STDOUT,env={**blank,**cmd["settings"]},
                       creationflags=subprocess.CREATE_NO_WINDOW,check=True,timeout=420)
    row=experiment.inspect(target,live,"move",120,2603,settings)
    stage=row["recovery"]
    require(stage["age"]==17 and stage["history"] and not stage["passes"] and not stage["changed"],
            "Recovery did not retire or history unavailable")
    return row,folder,evidence.track(folder,row)


def main(tag,package,variant,build):
    root=capture.destination(tag)
    exe,recipe,pins=capture.input_files(build,package,host=history_host,suffix="recovery")
    hp=HOME/build/"result.json"
    require((hp.relative_to(ROOT).as_posix(),pins[hp]) in evidence.receipts() and
            recipe==evidence.bind(package,pins) and recipe["recovery"],"Unbound history experiment")
    for p in (Path(__file__).resolve(),Path(experiment.__file__),Path(compare.__file__),Path(evidence.__file__)):
        pins[p]=digest(p)
    commit=subprocess.check_output(["git","rev-parse","HEAD"],text=True,creationflags=subprocess.CREATE_NO_WINDOW).strip()
    result=dict(schema=SCHEMA,passed=False,variant=variant,build=build,package=package,backend=recipe["backend"],
                sensor=str(capture.station.LIVE),commit=commit,comparisons={},runs=[])
    root.mkdir()
    try:
        test,key=programs(root,package,recipe,variant,pins)
        app=root/"app"
        files=capture.finish.room.stage(app,HOME/package/"Shaders")
        for p,slot in ((exe,exe.name),(test,"Shaders/"+key)):
            shutil.copyfile(p,app/slot)
            files[slot]=digest(p)
        require(cook.inventory(app/"Shaders")=={**recipe["shaders"],key:digest(test)} and
                all(files["Assets/AuthoredLivingRoomCooked/"+p.relative_to(capture.PACKAGE).as_posix()]==h
                    for p,h in pins.items() if p.is_relative_to(capture.PACKAGE)), "Unexpected measured inputs")
        records=[]
        with capture.station.activate(app,files) as live:
            for i,enabled in enumerate((False,True,True,False)):
                cfg=dict(backend=recipe["backend"],commit=commit,mode=3,samples=8,adaptive=True,recovery=enabled)
                row,folder,track=frame(live,root,cfg,i)
                item=dict(folder=folder.relative_to(root).as_posix(),enabled=enabled,**row)
                result["runs"].append(item)
                records.append((row,folder,track))
                print(i,enabled,row["recovery"]["hashes"]["candidate"],flush=True)
        for i,j in itertools.combinations(range(len(records)),2):
            result["comparisons"][f"{i}-{j}"]=compare.compare([records[i],records[j]])
        require(all(capture.finish.inventory(root/r["folder"])==r["files"] for r in result["runs"]),
                "Measurement changed before completion")
        verify(pins)
        result.update(passed=True,stage=files,program=key,pins={str(k):v for k,v in pins.items()},
                      equal=all(all(q["equal"].values()) for q in result["comparisons"].values()))
        print(variant,"all input/candidate pairs exact:",result["equal"])
    except Exception as exc:
        result["failure"]=f"{type(exc).__name__}: {exc}"
        raise
    finally:
        capture.write_json(root/"result.json",result)


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    cli.add_argument("--package",required=True)
    cli.add_argument("--build",default="spec-mounted-history")
    cli.add_argument("--variant",required=True,choices=("control", *VARIANTS))
    main(**vars(cli.parse_args()))
