"""Prepare local side-by-side viewers only from registered, presented 2K frames."""
import argparse
import json
from pathlib import Path

from PIL import Image

import evidence
from evidence import capture, bind, require, digest, verify, ROOT, HOME

HERE = Path(__file__).resolve().parent
TEMPLATE = HERE/"view.html.in"
PAGES = {"reflection":"RoomSpecular.html", "reset":"RoomRecovery.html"}


def put(assets,pins,tag,api,pose,tick,seed,arm):
    group=bind(tag,pins)
    rows=[r for r in group["runs"] if (r["pose"],r["tick"],r["seed"])==(pose,tick,seed)]
    require(len(rows)==1 and group["backend"]=={"dx":"dx12","vk":"vulkan"}[api]
            and group["sensor"]==str(capture.station.LIVE),"Missing fixed-path image")
    row=rows[0]
    folder=HOME/tag/row["name"]
    path=folder/"frame.ppm"
    require(path.resolve(strict=True)==path and folder.parent==HOME/tag,"Invalid image")
    for k in ("sample.json","frame.ppm","command.json"):
        require(digest(folder/k)==row["files"][k],"Unverified observation")
        pins[folder/k]=row["files"][k]
    s=capture.read(folder/"sample.json")
    v=s["visualContractReceipt"]
    require(s["pass"] and s["presentedFrameSequence"]==row["frame"]==v["captureCarryingFrameSequence"] and
            v["captureTick"]==tick and v["deterministicSeed"]==seed and v["renderExecutionReceipt"]["presented"] and
            Path(s["assetRoot"])==capture.station.LIVE/capture.station.ROOM, "Wrong camera or stage")
    key=f"{api}-{pose.removeprefix('warm')}-{tick}-{seed}-{arm}.png"
    require(key not in assets, "Duplicate published file")
    assets[key]=path
    return dict(image=key,rays=row["signal"]["rays"],reused=row["signal"]["reuse"],active=row["signal"]["active"])


def recovery(assets,pins,api):
    data = {}
    for study in ("timeline","second"):
        doc = bind(f"spec-pair-{study}-judge-{api}",pins)
        require(doc["quality"]["qualified"] and not doc["quality"]["exceptions"],"Unapproved recovery comparison")
        seed = doc["seed"]
        for key,entry in doc["entries"].items():
            pose,tick = entry["trigger"],entry["tick"]
            group = data[f"{pose}-{tick}-{seed}"] = dict(
                age=entry["age"],stages=len(entry["passes"]),delta=entry["finalDelta"],modes={})
            require(all(entry["equal"][k] for k in ("candidate","depth","input")), "Protected GI diverged")
            for arm,name in (("base","control"),("on","trial"),("warm","warm")):
                item=put(assets,pins,doc[name],api,"warm"+pose if arm=="warm" else pose,tick,seed,arm)
                if arm!="warm":
                    role = "base" if arm=="base" else "candidate"
                    regions=entry["display"]
                    for metric in ("mae","p95"):
                        item[metric]=sum(regions[k][role][metric] for k in ("ceiling","wall","sofa"))/3
                    item["window"]=regions["windowEdge"][role]["mae"]
                    item["contrast"]=regions["windowEdge"][role]["strongGradientGain"]
                group["modes"][arm] = item
    return data


def reflection(assets,pins,api):
    reports={k:bind("spec-fixed-score-"+k+"-"+api,pins) for k in ("smooth","fast")}
    late=bind("spec-fixed-late-"+api,pins)
    require(late["qualified"] and all(v["quality"]["passed"] and not v["quality"]["exceptions"]
            for v in reports.values()) and reports["smooth"]["base"]==reports["fast"]["base"],
            "Unqualified optical comparison")
    data={}
    for pose,tick in (*capture.NORMAL,*capture.LATE):
        for seed in capture.SEEDS:
            modes={}
            for arm in (("raw","fast") if tick==360 else ("raw","smooth","fast")):
                doc=late if tick==360 else reports["smooth" if arm=="raw" else arm]
                tag=doc["base"] if arm=="raw" else doc["trial"]
                role="raw" if arm=="raw" else "filtered"
                item=put(assets,pins,tag,api,pose,tick,seed,arm)
                if tick==360:
                    metrics=doc["regions"]["floor"][role]
                    item.update(flicker=metrics["movingNoise" if pose=="move" else "heldNoise"],
                                endpoint=metrics["endpoint"],edge=metrics["coherentGradient"])
                elif pose=="fixed":
                    roi=doc["fixed"][str(seed)][role]
                    item.update(left=roi["leftGloss"]["mae"],right=roi["rightGloss"]["mae"],wood=roi["wood"]["mae"])
                else:
                    left=doc["moving"]["leftGloss"]["modes"][role]
                    right=doc["moving"]["rightGloss"]["modes"][role]
                    item.update(left=left["flickerRMS"],right=right["flickerRMS"],endpoint=right["endpointMAE"])
                modes[arm]=item
            data[f"{pose}-{tick}-{seed}"]=dict(modes=modes)
    return data


def main(tag):
    root = capture.destination(tag)
    pins = {p:digest(p) for p in (Path(__file__).resolve(),Path(evidence.__file__),Path(capture.__file__),TEMPLATE)}
    pages={k:ROOT/"ArchitectureReview"/v for k,v in PAGES.items()}
    require(not any(p.exists() for p in pages.values()), "Preserve previously issued viewers")
    assets={}
    dataset={name:{api:builder(assets,pins,api) for api in ("dx","vk")}
             for name,builder in (("reset",recovery),("reflection",reflection))}
    verify(pins)
    template=TEMPLATE.read_text("utf8")
    require(all(template.count(k)==1 for k in ("__STUDY__","__ARCHIVE__","__DATA__")),"Wrong viewer placeholders")
    report=dict(schema="RVX.Specular.Comparisons.v1",passed=False,images={},pages={},
                sources={key:str(p) for key,p in assets.items()},pins={str(p):h for p,h in pins.items()})
    root.mkdir()
    try:
        images=root/"images"
        images.mkdir()
        for name,src in assets.items():
            dest=images/name
            with Image.open(src) as raw:
                require(raw.size==(2560,1440) and raw.mode=="RGB","Invalid display format")
                raw.save(dest,format="PNG",compress_level=4)
                with Image.open(dest) as stored:
                    require(stored.mode=="RGB" and stored.size==raw.size and raw.tobytes()==stored.tobytes(),
                            "Pixel change in lossless export")
            report["images"][name]=digest(dest)
        verify(pins)
        for k,page in pages.items():
            encoded=json.dumps(dataset[k],separators=(",",":"),allow_nan=False)
            body=template.replace("__STUDY__",k).replace("__ARCHIVE__",tag).replace("__DATA__",encoded)
            with page.open("x",encoding="utf-8",newline="\n") as out:
                out.write(body)
            report["pages"][page.name]=digest(page)
        report.update(passed=True)
        print("Lossless 2560x1440 frames",len(assets),list(report["pages"]))
    finally:
        capture.write_json(root/"result.json",report)


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    main(**vars(cli.parse_args()))
