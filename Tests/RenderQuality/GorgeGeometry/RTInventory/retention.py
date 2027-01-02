"""Compare complete GPU rebasing against reuse of completed immutable packed buffers."""
import argparse
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "Scripts"))
from render_evidence import load_index

import re

import combo
from combo import (BUDGET, END, HOME, ROOT, digest, gorge, inventory, live, native, read, require,
                   verify_pins, write)

MARKER = "RVX_PACK_USE "


def checked_journal(raw):
    lines=raw.splitlines()
    require(len(lines)>1 and lines[-1]=="RVX_PACK_END "+str(len(lines)-1) and
            all(s.startswith(MARKER) for s in lines[:-1]),"Incomplete or mixed pack telemetry")
    return "\n".join(lines[:-1])


def totals(text,frames,last,mode,intervals=END):
    require(mode in ("cold","retain") and "RVX_PACK_REJECT" not in text, "Failed or invalid publication")
    events={}
    for line in text.splitlines():
        if MARKER not in line:
            continue
        require(re.fullmatch(MARKER+r"[0-9]+(?: [0-9]+){6}",line),"Malformed reuse record")
        seq,tick,point,origin,released,size,reused = map(int,line[len(MARKER):].split())
        require(seq not in events and 0<seq<2**64 and 0<point<2**64-1 and 0<size<=4*(64<<20)
                and reused in (0,1),"Duplicate, oversized or unsubmitted snapshot")
        if reused:
            require(mode=="retain" and origin in events and origin<seq and released<point and
                    events[origin]["completion"]==released and not events[origin]["hit"] and
                    events[origin]["bytes"]==size, "Unpublished, replaced or in-flight geometry")
        else:
            require(origin==seq and point==released,"Bad build publication")
        events[seq]=dict(tick=tick,completion=point,source=origin,bytes=size,hit=bool(reused))
    selected=[]
    for tick,seq in enumerate(range(last-intervals+1,last+1)):
        require(seq in events and seq in frames and events[seq]["tick"]==tick and
                events[seq]["completion"]==frames[seq]["completion"] and
                frames[seq]["tick"]==tick and frames[seq]["qualified"]==1,"Incomplete presented route")
        source=events[seq]["source"]
        require(source in frames and frames[source]["qualified"]==1 and
                frames[source]["completion"]==events[source]["completion"] and
                frames[source]["tick"]==events[source]["tick"],"Missing or unqualified source frame")
        selected.append(events[seq])
    rebuilt = [i+1 for i,r in enumerate(selected) if not r["hit"]]
    uploaded = sum(r["bytes"] for r in selected if not r["hit"])
    full = sum(r["bytes"] for r in selected)
    require((mode=="cold" and uploaded==full) or (mode=="retain" and 0<uploaded<full),
            "Expected an actual route with both reuse and replacement")
    return dict(intervals=intervals,rebuildTicks=rebuilt,hits=intervals-len(rebuilt),
                totalCopyBytes=uploaded,fullCopyBytes=full,peakSetBytes=max(r["bytes"] for r in selected),
                finalHit=selected[-1]["hit"],population=[r["bytes"] for r in selected],rows=events)


def setup(host,archive):
    location=HOME/archive/"v2/geometry.rvpages"
    companion=HOME/archive/"v1/geometry.rvvg"
    require(all(p.resolve(strict=True)==p for p in (location,companion,HOME/host)),"Redirected joint inputs")
    src,exe,shaders,pins=live.inputs(host,location,False,companion=companion,joint=True)
    src.budget=BUDGET
    feature = load_index(ROOT)
    proof=next(e for e in feature["evidence"] if e["verificationId"]=="gorge-pack-run")
    require(proof["result"]=="passed" and ROOT/proof["artifact"]==native.PACK and
            digest(native.PACK)==proof["artifactSha256"],"Missing validated address source")
    pins[native.PACK]=proof["artifactSha256"]
    for name,value in read(native.PACK)["pins"].items():
        require(pins.setdefault(ROOT/name,value)==value,"Conflicting pack inputs")
    for m in (combo,native,native.parent,native.builder,native.pack,native.pack.ws):
        path=Path(m.__file__).resolve()
        pins[path]=digest(path)
    pins[Path(__file__).resolve()]=digest(Path(__file__))
    verify_pins(pins)
    return src,exe,shaders,pins,location


def main(tag,host,archive):
    require(__debug__ and Path.cwd().resolve()==ROOT and HOME.resolve(strict=True)==HOME and
            len({tag,host,archive})==3 and all(re.fullmatch(gorge.NAME_PATTERN,t) for t in (tag,host,archive)),
            "Use fresh local tags")
    src,exe,shaders,pins,location=setup(host,archive)
    root = HOME/tag
    root.mkdir()
    commit = gorge.revision()
    runs=[]
    result=dict(schema="RVX.Gorge.Retained.v1",passed=False,runs=runs,commit=commit,
                pins={str(k):h for k,h in pins.items()},pageBudget=BUDGET,
                scope="Per-dispatch logical geometry copy bytes only. Optical readback and startup preclude FPS claims.")
    try:
        for mode in ("cold","retain"):
            folder=root/mode
            settings,t0,t1=live.launch(folder,exe,shaders,pins,commit,location,"stream",END,BUDGET,
                                         packed=True,retention=mode)
            require(settings["RVX_GORGE_REUSE"]==mode and settings["RVX_GORGE_PACK"]=="1","Wrong retention mode")
            upload=read(folder/"live.json")
            item=dict(tag=mode,arm="stream",enabled=True,upload=upload,wallStartNs=t0,wallEndNs=t1)
            runs.append(item)
            frames,draws=live.trace(live.numbers(folder/"frames.csv",live.FRAMES),
                                    live.numbers(folder/"draws.csv",live.DRAWS),upload,src,"stream")
            item["stream"]=live.stats(frames,draws,upload["requests"])
            live.optical(folder,settings,shaders,END,frames,draws,item)
            last=item["window"][-1]["frameSequence"]
            journal=checked_journal((folder/"packing.txt").read_text(encoding="ascii"))
            stats=item["retention"]=totals(journal,frames,last,mode)
            item["transport"]=native.check_window(folder,item["window"],True,reused=stats["finalHit"])
            combo.bind(item)
            for p in item["transport"]["probes"]:
                require(sum(p["bytes"])==stats["rows"][p["sequence"]]["bytes"],"Copy accounting mismatch")
            item["files"]=inventory(folder)
            print(mode,stats["hits"],stats["totalCopyBytes"],stats["fullCopyBytes"],flush=True)
        a,b=runs
        result["frames"]=combo.compare_frames(root,a,b)
        result["exact"]=live.compare(root,a,b)
        require(a["retention"]["population"]==b["retention"]["population"],"Different terrain resource demand")
        for r in result["frames"]:
            require(r["geometryWorkExact"] and not r["sceneDifferences"],"Different captured geometry work")
        before,after=a["transport"],b["transport"]
        for x,y in zip(before["probes"],after["probes"],strict=True):
            require(all(x[k]==y[k] for k in ("metadataSha256","addressSha256","bytes","landscape")),
                    "Reused GPU geometry differs")
        require(all(before["gi"][k]==after["gi"][k] for k in ("rays","hits","history")),
                "Different completed GI work")
        verify_pins(pins)
        require(gorge.revision()==commit and all(inventory(root/r["tag"])==r["files"] for r in runs),
                "Changed capture input or output")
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
    parser.add_argument("--archive",required=True)
    main(**vars(parser.parse_args()))
