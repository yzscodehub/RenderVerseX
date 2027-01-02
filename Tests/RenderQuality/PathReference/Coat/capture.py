"""Paired display-space qualification for the room's opt-in incident-lit clearcoat estimator."""
import argparse
from pathlib import Path
import re
import shutil
import sys

import numpy as np
from PIL import Image

import cook_coat as cook

HERE=Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent))
from compare import LUMA, bound, display
from run import (DEPTH, HERE as LAB, HOME, PACKAGE, REGIONS, ROOT, SEEDS, STOCK, TREE,
                 assets, destination, digest, film, read, require, verify, write_json)

sys.path.insert(0,str(cook.GI))
import room

require(Path(room.__file__).resolve()==cook.GI/"room.py","Unexpected capture driver")
FOCUS=("leftGloss","rightGloss")
ORDER=((2603,"stock"),(2603,"candidate"),(2617,"candidate"),(2617,"stock"))


def reference_patches(label,pins):
    doc=bound(HOME/label/"result.json",pins)
    require(doc["passed"] and doc["schema"]=="RVX.PathReference.Comparison.v1" and doc["regionSPP"]==1024 and
            doc["depth"]==DEPTH and doc["camera"]==assets()[0],"Unverified regional reference")
    src=HOME/doc["capture"]
    reference=bound(src/"result.json",pins)
    require(reference["passed"] and reference["mode"]=="fine","Missing fine comparison")
    patches={}
    for name,rect in REGIONS.items():
        layers=[]
        for seed in SEEDS:
            key=f"{name}-{seed}"
            path=src/(key+".bin")
            row=reference["images"][key]
            require(row["seed"]==seed and tuple(row["rect"])==rect and row["spp"]==512 and
                    row["depth"]==DEPTH and row["sha256"]==doc["pins"][str(path)]==digest(path),
                    "Reference sensor or payload changed")
            pins[path]=row["sha256"]
            layers.append(film(path,rect)["color"].sum(axis=2,dtype=np.float64))
        patches[name]=display((layers[0]+layers[1])*.5)@LUMA
        require(abs(patches[name].mean()-doc["regions"][name]["patch"]["cpuY"])<.001,"Display mapping drift")
    return patches


def values(actual,reference):
    require(actual.shape==reference.shape and actual.size>0 and np.isfinite(actual).all() and
            np.isfinite(reference).all(),"Invalid display crop")
    err=actual-reference
    return dict(mean=float(actual.mean()),target=float(reference.mean()),mae=float(np.abs(err).mean()),
                bias=float(err.mean()),p95=float(np.percentile(np.abs(err),95)))


def grade(measures,change):
    checks={}
    for seed in SEEDS:
        a,b=measures[seed,"stock"],measures[seed,"candidate"]
        checks[str(seed)]=dict(
            highlights=all(b[n]["mae"]<a[n]["mae"] and abs(b[n]["bias"])<abs(a[n]["bias"]) for n in FOCUS),
            protected=all(b[n]["mae"]-a[n]["mae"]<=1 for n in REGIONS if n not in FOCUS))
    checks["repeatability"]=dict(seedSensitivity=all(change["candidate"][k]<=change["stock"][k]+1 for k in FOCUS))
    return dict(gates=checks,passed=all(all(x.values()) for x in checks.values()))


def run(tag,backend,cook_name,reference,engine=False):
    require(len({tag,cook_name,reference})==3 and all(re.fullmatch("[a-z][a-z0-9-]{0,36}",v)
            for v in (tag,cook_name,reference)),"Independent local paths required")
    root=destination(tag)
    target="DX12" if backend=="dx12" else "Vulkan"
    fixture=TREE/"Tests/Fixtures/Gfx25CandidateShaders"/target
    pack=HOME/cook_name/"Shaders"
    camera,pins=assets()
    recipe=bound(HOME/cook_name/"result.json",pins)
    if engine:
        import cook_engine as builder
    else:
        builder=cook
    require(recipe["schema"]==builder.SCHEMA and recipe["passed"] and recipe["backend"]==backend and
            recipe["entry"]==cook.ENTRY and recipe["asset"]==cook.RAY and
            recipe["stock"]==cook.inventory(fixture) and recipe["shaders"]==cook.inventory(pack) and
            recipe["coatMaterials"]==cook.room_inputs()[0],"Cook or material applicability changed")
    primary=recipe["primary"]
    producer=[recipe["producer"]] if engine else []
    builder.check_package(recipe["stock"],recipe["shaders"],recipe["changed"],primary,*producer)
    require(all(re.fullmatch(target+"/[0-9a-f]{16}[.]rvxshader",name) for name in recipe["changed"]),
            "Unexpected private shader name")
    for k,v in recipe["pins"].items():
        require(pins.setdefault(ROOT/k,v)==v,"Mixed inputs")
    for p in (Path(__file__).resolve(),Path(cook.__file__),Path(builder.__file__),Path(room.__file__),LAB/"run.py",
              LAB/"compare.py",STOCK,*STOCK.parent.glob("*.dll")):
        require(pins.setdefault(p,digest(p))==digest(p),"Tool or asset drift")
    patches=reference_patches(reference,pins)
    verify(pins)
    root.mkdir()
    report=dict(schema="RVX.PathReference.CoatComparison.v1",backend=backend,passed=False,primary=primary,
                engine=engine,variant=cook_name,changed=recipe["changed"],
                camera=camera,pins={str(k):v for k,v in pins.items()},runs=[],
                scope="Static incident-lit beauty only. RGB8 against independent CPU patches. No SSR, motion or FPS claim.")
    try:
        app=root/"app"
        files=room.stage(app,fixture)
        require(files[STOCK.name]==pins[STOCK] and
                all(files["Assets/AuthoredLivingRoomCooked/"+p.relative_to(PACKAGE).as_posix()]==v
                    for p,v in pins.items() if p.is_relative_to(PACKAGE)),"Staged asset drift")
        report["initialStage"]=dict(files)
        base=None
        samples,measures={},{}
        for index,(seed,arm) in enumerate(ORDER):
            expected=recipe["stock" if arm=="stock" else "shaders"]
            require(cook.inventory(app)==files,"Unexpected private stage")
            for name in recipe["changed"]:
                changed=app/"Shaders"/name
                require(changed.resolve(strict=True)==changed and changed.stat().st_nlink==1 and
                        changed.is_relative_to(app),"Unsafe private destination")
                if files["Shaders/"+name]!=expected[name]:
                    shutil.copyfile((fixture if arm=="stock" else pack)/name,changed)
                    files["Shaders/"+name]=expected[name]
            require(cook.inventory(app)==files,"Unexpected staged difference")
            folder=root/f"{index}-{arm}-{seed}"
            _,inputs,summary=room.capture(app,folder,seed,"beauty",backend=backend)
            doc=read(folder/"report.json")
            diag=doc["renderDiagnostics"]
            trace=diag["litReflectionRays"]
            base=base or inputs
            require(inputs==base and inputs["manifest"]==pins[PACKAGE/"renderverse-samples.json"] and
                    "IncidentLitSelectedLobeReflections" in doc["enabledFeatures"] and
                    "presentedSSRTrace" not in diag and not diag.get("pointLightsEnabled") and
                    not doc.get("showcaseTour") and diag["renderSceneLightCount"]==0 and
                    not diag["renderSceneValueLightCount"] and 0<trace<=summary["rays"] and
                    Path(doc["runtimeComposition"]["cookedShaderRoot"])==app/"Shaders" and
                    all(a["verified"] for a in doc["assets"]) and len(doc["assets"])==2 and
                    cook.inventory(app)==files,"Different light path, scene, camera or exposure")
            with Image.open(folder/"frame.ppm") as frame:
                rgb=np.asarray(frame)
            require(rgb.shape==(1440,2560,3) and rgb.dtype==np.uint8,"Expected 2K RGB8")
            crop={n:rgb[y:y+h,x:x+w]@LUMA for n,(x,y,w,h) in REGIONS.items()}
            samples[seed,arm]=crop
            metrics=measures[seed,arm]={k:values(v,patches[k]) for k,v in crop.items()}
            report["runs"].append(dict(arm=arm,seed=seed,folder=folder.name,shader=expected[primary],
                                      pair={k:expected[k] for k in recipe["changed"]},
                                      reflectionRays=trace,capture=summary,inputs=inputs,regions=metrics))
            print(arm,seed,[(k,round(metrics[k]["mean"],2),round(metrics[k]["mae"],2)) for k in FOCUS],flush=True)
        change={a:{k:float(np.mean(np.abs(samples[SEEDS[0],a][k]-samples[SEEDS[1],a][k])))
                   for k in REGIONS} for a in ("stock","candidate")}
        report.update(seedMeanAbsDelta=change,quality=grade(measures,change))
        verify(pins)
        require(cook.inventory(app)==report["initialStage"] and cook.inventory(pack)==recipe["shaders"] and
                all(digest(root/r["folder"]/k)==v for r in report["runs"] for k,v in r["capture"]["files"].items()),
                "Measured capture changed")
        report["passed"]=True
        print("Quality",report["quality"],flush=True)
    except Exception as exc:
        report["failure"]=str(exc)
        raise
    finally:
        write_json(root/"result.json",report)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend",required=True,choices=("dx12","vulkan"))
    parser.add_argument("--cook",required=True,dest="cook_name")
    parser.add_argument("--reference",required=True)
    parser.add_argument("--engine",action="store_true")
    run(**vars(parser.parse_args()))
