"""Recompute matched, interleaved performance series from raw samples and queue timestamps."""
import argparse
import importlib.util
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "Scripts"))
from render_evidence import load_index

import re
import numpy as np

import evidence
from evidence import require,verify
from capture import HOME,read,digest,finish,write_json,destination
import station

spec=importlib.util.spec_from_file_location("timing_protocol",Path(__file__).with_name("profile.py"))
protocol=importlib.util.module_from_spec(spec)
spec.loader.exec_module(protocol)
SCHEMA="RVX.Specular.TimingReport.v1"


def audit_stages(tag,stages,pins):
    # Inspect the returned archives only. The live sensor may already be in use.
    for name,files in stages.items():
        folder=HOME/tag/name
        require(folder.is_dir() and station.inventory(folder)==files,"Changed timing stage: "+str(folder))
        for file,h in files.items():
            require(pins.setdefault(folder/file,h)==h,"Conflicting stage input")


def audit_deployment(tag,doc,pins):
    ordinary=doc["suite"]=="ordinary"
    require(doc["sensor"]==str(station.LIVE) and doc["frames"]==(300 if ordinary else 180) and
            type(doc["budget"]) is int and doc["budget"] in (1,2,4,8,16) and
            type(doc["adaptive"]) is bool and type(doc["tour"]) is bool and
            set(doc["stages"])==({"original","app"} if ordinary else {"app"}),"Wrong timing deployment")
    require(all(re.fullmatch("[a-z][a-z0-9-]{0,35}",doc[k]) for k in ("build","package")),"Invalid input tag")
    for name,h in doc["pins"].items():
        p=Path(name)
        require(p.resolve(strict=True)==p and pins.setdefault(p,h)==h,"Conflicting timing input")

    # The host build receipt, unlike the cook receipt, has no passed field.
    hp=HOME/doc["build"]/"result.json"
    cp=HOME/doc["package"]/"result.json"
    require(str(hp) in doc["pins"] and str(cp) in doc["pins"] and
            (hp.relative_to(evidence.ROOT).as_posix(),pins[hp]) in evidence.receipts() and
            digest(hp)==pins[hp],"Unverified timing binary")
    host=read(hp)
    package=evidence.bind(doc["package"],pins)
    exe=hp.parent/protocol.timing_host.EXE
    stock=protocol.STOCK
    require(package["schema"]==protocol.cook.SCHEMA and package["backend"]==doc["backend"] and
            pins[cp]==doc["pins"][str(cp)] and host["schema"]==protocol.timing_host.SCHEMA and
            Path(host["image"])==exe and Path(host["stockPath"])==stock and
            host["imageSHA256"]==doc["pins"].get(str(exe)) and host["stock"]==doc["pins"].get(str(stock)),
            "Wrong timing program or shader package")

    # Reconstruct room.stage without mounting or copying any files.
    base=stock.parent
    shared={}
    for path in (*base.glob("*.dll"),base/"Assets/Samples/renderverse-samples.json",
                 *(base/station.ROOM).rglob("*")):
        if path.is_file():
            h=digest(path)
            require(path.resolve(strict=True)==path and pins.setdefault(path,h)==h,"Changed room input")
            shared[path.relative_to(base).as_posix()]=h
    for name,files in doc["stages"].items():
        app=name=="app"
        shaders=package["perfShaders" if app else "stock"]
        expected={**shared,stock.name:host["imageSHA256" if app else "stock"],
                  **{"Shaders/"+p:h for p,h in shaders.items()}}
        require(files==expected,"Stage differs from registered program, shaders or assets")
    audit_stages(tag,doc["stages"],pins)


def expected_command(folder,doc,arm,passes):
    live=station.LIVE
    args=[str(live/protocol.timing_host.EXE),"--sample",protocol.SCENE,"--backend",doc["backend"],
          "--cooked-shader-root",str(live/"Shaders"),"--pipeline","deferred","--render-path","direct",
          "--quality","high","--view","hero","--smoke","--borderless-window","--fixed-delta","0.0166666666666667",
          "--wait-ready","--ready-timeout-ms","240000","--ready-max-frames","2400","--width","2560",
          "--height","1440","--no-validation","--showcase-profile","cinematic","--room-gi","--room-gi-ssr",
          "--room-gi-seed","2603","--room-exposure-ev100","1","--frames",str(doc["frames"]),
          "--assessment-profile","benchmark","--assessment-report",str(folder/"assessment.json"),
          "--benchmark-frame-series",str(folder/"frames.json"),"--report",str(folder/"sample.json")]
    if doc["tour"]:
        args.append("--showcase-tour")
    settings=dict(RVX_VALIDATION_RUN_ID=folder.parent.name+"-"+folder.name,
                  RVX_VALIDATION_SOURCE_COMMIT=doc["commit"],RVX_VALIDATION_PRESET="win_x64_release")
    if arm!="stock":
        settings.update(RVX_COAT_MODE="0" if arm=="raw" else "3",
                        RVX_COAT_SPP=str(doc["budget"]) if arm=="candidate" else "16",
                        RVX_COAT_ADAPTIVE="1" if arm=="candidate" and doc["adaptive"] else "0")
    if passes:
        settings["RVX_COAT_TIMING"]="1"
    return dict(args=args,settings=settings)


def audit_runs(tag,doc,pins,partial=False):
    plan=protocol.plan(doc["suite"])
    if partial:
        require(len(doc["runs"])<len(plan),"Only an interrupted series can be retried")
        plan=plan[:len(doc["runs"])]
    require(all(type(r["passes"]) is bool for r in doc["runs"]) and
            [(r["arm"],r["passes"]) for r in doc["runs"]]==plan,
            "Timing order differs from reverse design")
    work=None
    arms={}
    for index,r in enumerate(doc["runs"]):
        n=r["name"]
        folder=HOME/tag/n
        require(n==f"{index:02d}-{r['arm']}-{doc['suite']}" and
                folder.resolve(strict=True)==folder and folder.parent==HOME/tag and
                finish.inventory(folder)==r["files"] and
                all((folder/file).resolve(strict=True)==folder/file for file in r["files"]),"Changed trace")
        require(read(folder/"command.json")==expected_command(folder,doc,r["arm"],r["passes"]),
                "Wrong timing command: "+n)
        sample=read(folder/"sample.json")
        runtime=sample["runtimeComposition"]
        require(sample["assetRoot"]==runtime["cookedResourceRoot"]==str(station.LIVE/station.ROOM) and
                runtime["cookedShaderRoot"]==str(station.LIVE/"Shaders"),"Wrong timing sensor: "+n)
        check,shape=protocol.measure(folder,doc["backend"],tag+"-"+n,doc["frames"],r["passes"],doc["tour"])
        require(all(check[k]==r[k] for k in check),"A reported time differs from its raw series")
        if work is None:work=shape
        require(work==shape,"Different submission geometry")
        for file,h in r["files"].items():
            pins[folder/file]=h
        arms.setdefault(r["arm"],[]).append(r)
    return arms


def audit_retry(original,tag,doc,pins):
    # A failed receipt cannot qualify a measurement. Audit it separately and
    # retain the completed prefix for provenance only, never for the averages.
    path=HOME/original/"result.json"
    require(path.resolve(strict=True)==path,"Redirected original measurement")
    pins[path]=digest(path)
    feature = load_index(evidence.ROOT)

    def receipt(label,status):
        result=HOME/label/"result.json"
        artifact=result.relative_to(evidence.ROOT).as_posix()
        matches=[r for r in feature["evidence"] if r["verificationId"]==label or r.get("artifact")==artifact]
        require(len(matches)==1,"Missing or conflicting timing evidence: "+label)
        r=matches[0]
        require(r["verificationId"]==label and r["artifact"]==artifact and r["artifactSha256"]==pins[result]
                and r["result"]==status and type(r["exitCode"]) is int and (r["exitCode"]==0)==(status=="passed"),
                "Unmatched timing receipt: "+label)
        return {k:r[k] for k in ("verificationId","artifact","artifactSha256","result","exitCode","command")}

    failed=receipt(original,"failed")
    replacement=receipt(tag,"passed")
    invocation="profile.py "+original+" "
    require(failed["command"].count(invocation)==1 and
            failed["command"].replace(invocation,"profile.py "+tag+" ")==replacement["command"],
            "Different timing invocation")
    old=read(path)
    require(old["passed"] is False and doc["backend"]=="vulkan" and doc["suite"]=="ordinary" and
            doc["tour"] is True and doc["frames"]==300,"Expected interrupted Vulkan tour")
    for key in ("schema","backend","suite","tour","frames","build","package","budget","adaptive","commit","pins"):
        require(type(old[key]) is type(doc[key]) and old[key]==doc[key],"Changed retry input: "+key)
    # The interrupted run never published a stage inventory. Compare both
    # retained deployments byte-for-byte with the independently verified retry.
    audit_stages(original,doc["stages"],pins)
    audit_runs(original,old,pins,partial=True)
    return dict(failed=failed,replacement=replacement,excludedRuns=len(old["runs"]))


def reduce_series(tag,pins,retry=None):
    original=tag
    if retry is not None:
        require(re.fullmatch("[a-z][a-z0-9-]*-rate-vk",original) and
                re.fullmatch(re.escape(original)+"-r[1-9][0-9]*",retry),"Invalid Vulkan rate retry label")
        tag=retry
    doc=evidence.bind(tag,pins)
    require(doc["schema"]==protocol.SCHEMA and doc["suite"] in ("ordinary","passes"),"Not a timed series")
    audit_deployment(tag,doc,pins)
    provenance={} if retry is None else dict(retry=audit_retry(original,tag,doc,pins))
    arms=audit_runs(tag,doc,pins)
    out={}
    for k,pair in arms.items():
        require(len(pair)==2,"Two orders required")
        rows=[t for run in pair for t in read(HOME/tag/run["name"]/"frames.json")["rows"]]
        present=protocol.describe([t["presentIntervalNs"]*1.e-6 for t in rows])
        result=dict(presentMs=present,fps=1000/present["mean"],
                    gpuMs=protocol.describe([t["gpu"]["terminalCriticalPathMs"] for t in rows]),
                    repFPS=[r["fps"] for r in pair],repP95=[r["presentMs"]["p95"] for r in pair],
                    count=len(rows),overBudget=sum(r["overBudget"] for r in pair))
        if all("deviceLocalMiB" in r for r in pair):
            result["peakDeviceLocalMiB"]=max(r["deviceLocalMiB"]["peak"] for r in pair)
        if pair[0]["passes"]:
            for key in ("rayMs","filterMs","combinedMs"):
                result[key]=float(np.mean([r[key]["mean"] for r in pair]))
        out[k]=result
    a,b=out["filtered"],out["candidate"]
    return dict(**provenance,source=tag,backend=doc["backend"],package=doc["package"],suite=doc["suite"],tour=doc["tour"],
                build=doc["build"],budget=doc["budget"],adaptive=doc["adaptive"],arms=out,
                fasterBoth=all(x>y for x,y in zip(b["repFPS"],a["repFPS"])),
                p95Both=all(x<y for x,y in zip(b["repP95"],a["repP95"])),
                fpsRatio=b["fps"]/a["fps"],p95Ratio=b["presentMs"]["p95"]/a["presentMs"]["p95"],
                atTarget=min(b["repFPS"])>=60 and max(b["repP95"])<=16.67)


def main(tag,prefix,retry_rate_vk=None):
    root=destination(tag)
    pins={p:digest(p) for p in (Path(__file__).resolve(),Path(evidence.__file__),Path(protocol.__file__))}
    root.mkdir()
    result=dict(schema=SCHEMA,passed=False,comparisons={})
    try:
        for t,api in (("dx","dx12"),("vk","vulkan")):
            rows=result["comparisons"][api]={}
            for kind in ("steady","rate","gpu"):
                retry=retry_rate_vk if (kind,t)==("rate","vk") else None
                item=reduce_series(prefix+"-"+kind+"-"+t,pins,retry)
                require(item["backend"]==api and item["tour"]==(kind!="steady") and
                        item["suite"]==("passes" if kind=="gpu" else "ordinary"),"Unmatched timing lane")
                rows[kind]=item
            require(all(len({r[k] for r in rows.values()})==1 for k in ("package","build","budget","adaptive")),
                    "Mixed program identities")
            print(api,[(n,round(rows["rate"]["arms"][n]["fps"],2)) for n in rows["rate"]["arms"]])
        verify(pins)
        result.update(passed=True,pins={str(p):h for p,h in pins.items()})
    finally:
        write_json(root/"result.json",result)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--prefix",default="spec")
    parser.add_argument("--retry-rate-vk",help="Complete replacement for an interrupted <prefix>-rate-vk series, tagged <prefix>-rate-vk-rN")
    main(**vars(parser.parse_args()))
