"""Qualify a single private any-hit change against the retained full-Gorge control."""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[5] / "Scripts"))
from render_evidence import load_index


HERE=Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent))
import bench_joint as bench
from bench_joint import BUDGET,HOME,ROOT,combo,digest,gorge,inventory,live,read,require,retention,verify_pins,write
import cook_alpha

SCHEMA="RVX.Gorge.AlphaComparison.v1"


def bind(pins,path,checksum):
    require(pins.setdefault(path,checksum)==checksum,"Mismatched shared input: "+str(path))


def shared_capture(reference,pins):
    # The attachment and timing hosts intentionally link different units.
    # Require the actual common inputs, not only a shared git commit.
    previous=reference["pins"]
    headers=HERE.parent
    required={live.STOCK,combo.native.PACK,headers/"NativePlan.h",headers/"PackedDispatch.inl",
              headers/"PackedProof.h",headers/"RetainedPack.h",headers/"build_native.py",headers/"build_combo.py",
              ROOT/"Source/Runtime/Render/Private/RayTracing/DiffuseGI.cpp",
              ROOT/"Source/Runtime/Render/Private/Resources/RenderUploadProcessor.cpp",
              ROOT/"Samples/RenderVerseSamples/Scenes/RainfallGorgeSample.cpp"}
    required.update(gorge.pinned_assets(live.VIEW))
    required.update(p for p in pins if p.suffix.lower()==".dll" or gorge.STOCK_SHADERS in p.parents)
    common={p for p in pins if str(p) in previous}
    require(required<=common and all(previous[str(p)]==pins[p] for p in common),
            "Changed renderer, assets, or packing inputs after optical qualification")
    return len(common)


def delta(current,candidate):
    changed={k:v for k,v in candidate.items() if current.get(k)!=v}
    require(set(current)==set(candidate) and len(changed)==1,"Expected exactly one private replacement")
    key,=changed
    require(re.fullmatch("DX12/[0-9a-f]{16}[.]rvxshader",key),"Invalid shader key")
    return key


def replace_shader(stage,previous,expected,source,key):
    # Never touch the built fixture. Only replace a validated single-link
    # regular file in this run's freshly staged working directory.
    require(stage.resolve(strict=True)==stage and stage.name=="Shaders" and stage.parent.parent==HOME and
            inventory(stage)==previous and (expected==previous or delta(previous,expected)==key),
            "Changed or unexpected staging area")
    dst=stage/key
    require(dst.resolve(strict=True)==dst and dst.is_file() and dst.stat().st_nlink==1 and
            digest(source/key)==expected[key] and dst!=source/key,"Unsafe trial replacement")
    if previous!=expected:
        shutil.copyfile(source/key,dst)
    require(inventory(stage)==expected,"Shader staging mismatch")


def capture(root,item,inputs,commit):
    src,exe,shaders,pins,archive=inputs
    folder=root/item["tag"]
    folder.mkdir()
    verify_pins(pins)
    settings=dict(RVX_VALIDATION_PRESET=gorge.PRESET,RVX_VALIDATION_SOURCE_COMMIT=commit,
                  RVX_VALIDATION_RUN_ID="alpha-"+root.name+"-"+item["tag"],RVX_LIVE_MODE="stream",
                  RVX_LIVE_ARCHIVE=str(archive),RVX_LIVE_REPORT=str(folder/"draws.csv"),
                  RVX_LIVE_PAGE_BUDGET=str(BUDGET),RVX_N0_MODE="stats",RVX_N0_OUTPUT=str(folder/"queries.csv"),
                  RVX_C7_OUTPUT=str(folder/"velocity.csv"),RVX_DX12_DEBUG_QUEUE_REPORT_PATH=str(folder/"native.json"),
                  RVX_GORGE_PACK="1",RVX_GORGE_REUSE="retain")
    scene=gorge.stock_control.Scene(gorge.SCENE_ID,live.VIEW,combo.END,3,gorge.PACKAGE.name,gorge.ASSET_ID,gorge.SEED)
    args=gorge.stock_control.arguments(scene,folder)
    args[args.index("--cooked-shader-root")+1]=str(shaders)
    env={k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_","GTEST_"))}
    env["PATH"]=os.pathsep.join([str(live.RELEASE),str(live.TREE/"vcpkg_installed/x64-windows/bin"),env["PATH"]])
    write(folder/"launch.json",dict(args=args,executable=str(exe),image=digest(exe),settings=settings,
                                    shaders=inventory(shaders)))
    print("Optical",item["tag"],flush=True)
    with (folder/"stdout.log").open("xb") as log:
        subprocess.run(args,executable=str(exe),cwd=live.RELEASE,env={**env,**settings},
                       stdout=log,stderr=subprocess.STDOUT,timeout=600,check=True,creationflags=subprocess.CREATE_NO_WINDOW)
    require(not re.search(rb"\[(?:critical|error)\]",(folder/"stdout.log").read_bytes(),re.I),"Dirty native execution")
    upload=read(folder/"live.json")
    item.update(arm="stream",enabled=True,upload=upload)
    frames,draws=live.trace(live.numbers(folder/"frames.csv",live.FRAMES),
                           live.numbers(folder/"draws.csv",live.DRAWS),upload,src,"stream")
    item["stream"]=live.stats(frames,draws,upload["requests"])
    live.optical(folder,settings,shaders,combo.END,frames,draws,item)
    log=retention.checked_journal((folder/"packing.txt").read_text(encoding="ascii"))
    use=item["retention"]=retention.totals(log,frames,item["window"][-1]["frameSequence"],"retain")
    item["transport"]=combo.native.check_window(folder,item["window"],True,reused=use["finalHit"])
    combo.bind(item)
    item["files"]=inventory(folder)


def compare_raw(a,b):
    left,right=a["transport"],b["transport"]
    require(all(left["gi"][k]==right["gi"][k] for k in ("hits","rays","history")),
            "Changed completed ray workload or history")
    require(a["retention"]["population"]==b["retention"]["population"],"Different mesh populations")
    require(len(left["probes"])==len(right["probes"])==3,"Missing GPU readback")
    for x,y in zip(left["probes"],right["probes"],strict=True):
        require(all(x[k]==y[k] for k in ("metadataSha256","addressSha256","landscape","bytes")),
                "Buffer addresses, packed work or LOD changed")


def verify_optical(result):
    require(result["schema"]==SCHEMA and result["mode"]=="capture" and result["passed"] and
            [r["tick"] for r in result["exact"]]==combo.TICKS and
            all(r["colorExact"] and r["csmExact"] and r["velocityExact"] and r["drawIdentityExact"] and
                not any(r["pixelDifferences"].values()) for r in result["exact"]) and
            [r["tick"] for r in result["comparison"]]==combo.TICKS and
            all(r["geometryWorkExact"] for r in result["comparison"]),"Missing exact alpha optical comparison")
    compare_raw(*result["runs"])


def verify_timing(runs,work,shapes):
    require([item["choice"] for item in runs]==["stock","candidate","candidate","stock"],"Wrong ABBA order")
    pairs=[]
    for left,right in ((0,1),(3,2)):
        a,b=runs[left],runs[right]
        diff=bench.differences(work[left],work[right])
        require(not any(v for k,v in diff.items() if k not in bench.GPU_SCENE),"Non-streaming workload drift")
        for obj in (a,b):
            require(obj["fingerprint"]==runs[0]["fingerprint"] and obj["routeHash"]==runs[0]["routeHash"] and
                    obj["packing"]["populationSha256"]==runs[0]["packing"]["populationSha256"] and
                    obj["measured"]["timestampFrequency"]==runs[0]["measured"]["timestampFrequency"],
                    "Different path, device, packed population or GPU frequency")
        require(all(a["gi"][k]==b["gi"][k] for k in ("rays","hits","tick","historySampled","historyCommitted")),
                "Changed final ray workload or history")
        pair=live.clusters.compare_pair("stock-first" if left==0 else "candidate-first",a,b)
        pair.update(workDifferences=diff,submittedSliceDifferences=sum(x!=y for x,y in
                    zip(shapes[left],shapes[right],strict=True)),
                    geometryCopyDelta=b["packing"]["measured"]["totalCopyBytes"]-
                                      a["packing"]["measured"]["totalCopyBytes"])
        pairs.append(pair)
    return pairs


def main(tag,host,cook,archive,mode,proof=None):
    labels=[tag,host,cook,archive]+([proof] if proof else [])
    require(__debug__ and Path.cwd().resolve()==ROOT and HOME.resolve(strict=True)==HOME and
            len(labels)==len(set(labels)) and all(re.fullmatch("[a-z][a-z0-9-]{0,32}",n) for n in labels) and
            bool(proof)==(mode=="benchmark"),"Independent local tags required")
    root=HOME/tag
    require(not os.path.lexists(root),"Use a new tag")
    commit=gorge.revision()
    result=dict(schema=SCHEMA,mode=mode,tag=tag,cook=cook,host=host,commit=commit,passed=False,
                runs=[],proofs={},scope="Only the validated single-layer Gorge. No invalid-input or general shader parity.")
    root.mkdir()
    try:
        if proof:
            src,exe,stock,pins,location=bench.setup(host,archive,"journal-route",commit,result)
        else:
            src,exe,stock,pins,location=retention.setup(host,archive)
        entries = load_index(ROOT)["evidence"]
        recipe=bench.receipt(entries,cook,pins)
        candidate=HOME/cook/"Shaders"
        require(candidate.resolve(strict=True)==candidate and recipe["passed"] and
                recipe["schema"]=="RVX.Gorge.AlphaCook.v1" and recipe["entry"]=="DiffuseGIAnyHit" and
                recipe["asset"]==cook_alpha.RAY and recipe["stock"]==inventory(stock) and
                recipe["shaders"]==inventory(candidate),"Unbound alpha package")
        key=delta(recipe["stock"],recipe["shaders"])
        require(recipe["changed"]=={key:recipe["shaders"][key]},"Mismatched private change")
        result.update(key=key,stock=recipe["stock"][key],candidate=recipe["shaders"][key])
        if proof:
            reference=bench.receipt(entries,proof,pins)
            verify_optical(reference)
            require(all(reference[k]==result[k] for k in ("key","stock","candidate","commit","cook")),
                    "Timing image does not match optical proof")
            result["proofs"][proof]=pins[HOME/proof/"result.json"]
        for name,value in recipe["pins"].items():
            bind(pins,ROOT/name,value)
        for module in (Path(__file__).resolve(),Path(cook_alpha.__file__),Path(bench.__file__),Path(retention.__file__)):
            bind(pins,module,digest(module))
        if proof:
            result["commonInputCount"]=shared_capture(reference,pins)
        verify_pins(pins)
        result["pins"]={str(p):v for p,v in pins.items()}
        stage=root/"Shaders"
        shutil.copytree(stock,stage)
        previous=recipe["stock"]
        work,shapes=[],[]
        order=["stock","candidate","candidate","stock"] if proof else ["stock","candidate"]
        for i,choice in enumerate(order,1):
            target=recipe["stock" if choice=="stock" else "shaders"]
            replace_shader(stage,previous,target,stock if choice=="stock" else candidate,key)
            previous=target
            item=dict(tag=f"{i:02d}-{choice}",choice=choice,condition="stream-retain",shader=target[key])
            result["runs"].append(item)
            inputs=(src,exe,stage,{**pins,**{stage/k:v for k,v in target.items()}},location)
            if proof:
                w,s=bench.run(root,item,inputs,commit)
                work.append(w)
                shapes.append(s)
                print(item["tag"],item["metrics"],flush=True)
            else:
                capture(root,item,inputs,commit)
            verify_pins(inputs[3])
            require(inventory(stage)==target,"Stage changed while executing")
        if proof:
            result["pairs"]=verify_timing(result["runs"],work,shapes)
        else:
            a,b=result["runs"]
            result["comparison"]=combo.compare_frames(root,a,b)
            result["exact"]=live.compare(root,a,b)
            require(all(r["geometryWorkExact"] for r in result["comparison"]),"Different visible cluster work")
            compare_raw(a,b)
        verify_pins(pins)
        require(gorge.revision()==commit and inventory(candidate)==recipe["shaders"] and
                all(inventory(root/r["tag"])==r["files"] for r in result["runs"]),"Changed optical or timing input")
        result["passed"]=True
    except Exception as exc:
        result["error"]=f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json",result)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host",required=True)
    parser.add_argument("--cook",required=True)
    parser.add_argument("--archive",required=True)
    parser.add_argument("--mode",choices=("capture","benchmark"),required=True)
    parser.add_argument("--proof")
    main(**vars(parser.parse_args()))
