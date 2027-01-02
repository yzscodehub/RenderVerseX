"""Run a paired, opt-in 2K Gorge GI frame on the actual packed material-hit geometry."""
import argparse
from collections import Counter
import hashlib
import json
import os
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "Scripts"))
from render_evidence import load_index

import re
import subprocess

import build_native as builder
import inventory as parent
from inventory import HOME, ROOT, RELEASE, STOCK, TREE, digest, gorge, read, require, shader_inputs, verify_pins, write
import pack
import numpy as np

HERE = Path(__file__).resolve().parent
PACK = HOME/"gorge-pack-run/result.json"
ASSET_SCHEMA = "RVX.Gorge.RTPack.v1"
MARKER = "RVX_GORGE_PACK "
SCENE = ("tick","cameraIdentity","sceneRuntimeId","jitterX","jitterY","opaqueDraws","shadowDraws",
         "visibleObjects","vegetationVelocityDraws","submission","iblExecuted","aoExecuted","aoConsumed")
REQUIRED = ("GorgePackStreams","GorgePackReadback","RayTracedDiffuseGI","DiffuseGITemporalResolve",
            "DiffuseGIReplacement","DiffuseGIDiagnosticReadback")


def sha(data):
    return hashlib.sha256(data).hexdigest()


def catalog():
    # Require every active stream and occurrence, not just aggregate bytes.
    model = pack.gorge.geo._fields(pack.gorge.MODEL.read_bytes())
    materials = pack.ws.read_materials(model,{})
    _,meshes = pack.decode(pack.gorge.MESH.read_bytes(),materials)
    identities = {}
    for i in meshes:
        mesh=meshes[i]
        require(mesh.stride==4,"This host reads original R32 indices")
        attributes=[]
        for j,key in enumerate(pack.TABLES):
            raw=mesh.streams.get(key)
            hole=raw is None
            if hole:
                require(j==3,"Only tangents may have explicit holes")
                raw=bytes(mesh.vertices*16)
            attributes.append((len(raw),int(hole),sha(raw)))
        identities[i]=(tuple(attributes),mesh.masked)
    return identities


def sources(view,proven):
    selection = proven["views"][view]
    ids = selection["instanceMeshes"]
    require(len(ids)==887 and len(set(ids))==267 and selection["uint16Meshes"]==0,"Wrong source population")
    identities=catalog()
    return Counter(identities[i] for i in set(ids)),Counter(identities[i] for i in ids),selection["packedBytes"]


def terrain_selection(row,identities,actors):
    # A tour may select different terrain LODs from the static bookmarks.
    # Resolve each actual tile by its full four-stream key. Never allow a
    # different object or a second LOD of the same tile to replace a tile.
    keys={identities[i][0]:i for i in range(192)}
    require(len(keys)==192 and all(identities[i][0] not in keys for i in range(192,395)),
            "Terrain geometry cannot be identified uniquely")
    selected={}
    for group in zip(*row["tables"],strict=True):
        streams=tuple(tuple(piece[1:]) for piece in group)
        if streams in keys:
            index=keys[streams]
            require(index%64 not in selected,"Multiple selected LODs for one tile")
            selected[index%64]=index
    require(set(selected)==set(range(64)),"Missing selected landscape tile")
    ids=[selected.get(a["mesh"],a["mesh"]) for a in actors]
    unique=Counter(identities[i] for i in set(ids))
    require(len(ids)==887 and len(set(ids))==267,"Unexpected retained landscape or object count")
    total=sum(sum(x[0] for x in identities[i][0]) for i in set(ids))
    return (unique,Counter(identities[i] for i in ids),total),[selected[i]//64 for i in range(64)]


def validate_table(row,frame,previous,expected):
    require(set(row)=={"sequence","request","completion","tables","addresses","metadata","originals"} and
            re.fullmatch("[0-9a-f]{64}",row["metadata"]) and len(row["originals"])==len(row["addresses"]) and
            row["sequence"]==frame["frameSequence"] and row["request"]==frame["requestId"] and
            0<row["request"] and previous<row["completion"]<2**64-1,"Foreign graphics submission")
    unique,occurrences,total=expected
    n=sum(unique.values())
    tables=row["tables"]
    require(len(tables)==4 and all(len(t)==n>0 for t in tables) and
            len(row["addresses"])==sum(occurrences.values()),"Partial GPU inventory")
    offsets=[0]*4
    mapping={}
    for i in range(n):
        streams=[]
        address=(offsets[0]//4,offsets[1]//8)
        for k in range(4):
            start,size,hole,checksum=tables[k][i]
            require(type(size) is int and size>0 and start==offsets[k] and
                    size%(12,8,12,16)[k]==0 and size+start<=64*2**20 and hole in (0,1) and
                    (not hole or k==3) and re.fullmatch("[0-9a-f]{64}",checksum),"Invalid GPU range or hole")
            offsets[k]+=size
            streams.append((size,hole,checksum))
        require(streams[1][0]//8==streams[2][0]//12==streams[3][0]//16 and address not in mapping,
                "Mismatched attribute origins")
        mapping[address]=tuple(streams)
    require(sum(offsets)==total,"Packed GPU byte total changed")
    found={}
    actual=Counter()
    for (first,base,flags,tangent),(entity,original,expected_flags) in zip(row["addresses"],row["originals"],strict=True):
        require(type(original) is int and 0<=original<n and type(entity) is int and 0<entity<2**64 and
                (first*4,base*8,base*12,base*16)==tuple(t[original][0] for t in tables) and flags==expected_flags,
                "Geometry metadata no longer corresponds to the original instance")
        a=(first,base)
        require(a in mapping and flags&0xb8==0xb8 and not flags&0x40,
                "Missing UV/normal/R32 or foreign geometry address")
        streams=mapping[a]
        hole=streams[3][1]
        require(tangent==(0xffffffff if hole else 0) and bool(flags&256)==(not hole),
                "Tangent sentinel or descriptor alias")
        identity=(streams,bool(flags&1))
        require(a not in found or found[a]==identity,"Shared address changes mask policy")
        actual[identity]+=1
        found[a]=identity
    require(len(found)==n and Counter(found.values())==unique and actual==occurrences,
            "GPU bytes, mask policy, or binding multiplicity changed")
    return dict(tick=frame["tick"],sequence=row["sequence"],request=row["request"],completion=row["completion"],
                slots=[1]*4,bytes=offsets,ranges=n*4,unique=n,bindings=len(row["addresses"]),
                masked=sum(v for (_,mask),v in actual.items() if mask),
                metadataSha256=row["metadata"],
                addressSha256=sha(json.dumps([row["addresses"],row["originals"]],separators=(",",":")).encode()))


def validate_gi(report,enabled,*,reused=False):
    d=report["renderDiagnostics"]
    visual=report["visualContractReceipt"]
    execution=visual["renderExecutionReceipt"]
    passes=Counter(p for f in execution["features"] for p in f["graphPassNames"])
    require({"DirectionalShadow","RainfallGorgeFullyResident","TextureIBL","DirectDrawSubmission"} <=
            set(report["enabledFeatures"]) and all(v["verified"] for v in report["assets"]),
            "Required raster or environment path missing")
    require(passes["RiverSurface"]==passes["ShadowPass"]==1 and
            all(f["selected"] and not f["fallbackUsed"] and f["executedGraphPassCount"]==
                f["graphPassCount"]==len(f["graphPassNames"]) for f in execution["features"]) and
            all(passes[p]==int(enabled and not (reused and p=="GorgePackStreams")) for p in REQUIRED),
            "Incomplete or unexpected packed GI graph")
    require(d["diffuseGIRequested"] is enabled and d["diffuseGICompleted"] is enabled and
            not d["diffuseGIInvalidSamples"] and not d["litReflectionRays"] and not d.get("pointLightsEnabled"),
            "Unexpected transport mode")
    if enabled:
        frame=report["presentedFrameSequence"]
        require(frame==d["diffuseGIFrameSequence"]==d["diffuseGIHistoryFrameSequence"] and
                d["diffuseGIHistorySampled"] and d["diffuseGIHistoryCommitted"] and
                0<d["diffuseGIHits"]<=d["diffuseGIRays"]<=2560*1440*32,"Missing final transport or history")
    else:
        require(d["diffuseGIRays"]==d["diffuseGIHits"]==0,"Unexpected rays")
    return dict(frame=report["presentedFrameSequence"],rays=d["diffuseGIRays"],hits=d["diffuseGIHits"],
                history=d["diffuseGIHistorySampled"],passes=dict(passes))


def check_window(folder,frames,enabled,*,reused=False):
    report=read(folder/(gorge.STEM+".json"))
    gi=validate_gi(report,enabled,reused=reused)
    lines=[s for s in (folder/"stdout.log").read_text(encoding="utf8").splitlines() if MARKER in s]
    require(len(frames)==3 and gi["frame"]==frames[-1]["frameSequence"] and
            len(lines)==(3 if enabled else 0),"Missing joint capture evidence")
    probes=[]
    if enabled:
        proven=read(PACK)
        require(proven["schema"]==ASSET_SCHEMA and proven["passed"],"Missing Cook verification")
        verify_pins({ROOT/k:v for k,v in proven["pins"].items()})
        identities=catalog()
        for line,frame in zip(lines,frames,strict=True):
            require(line.startswith(MARKER),"Mixed packed command output")
            row=json.loads(line[len(MARKER):])
            expected,lods=terrain_selection(row,identities,proven["sourceBindings"])
            proof=validate_table(row,frame,probes[-1]["completion"] if probes else 0,expected)
            probes.append(dict(proof,landscape=lods))
    return dict(gi=gi,probes=probes)


def launch(folder,exe,view,enabled,commit,shaders,expected):
    folder.mkdir()
    scene=gorge.stock_control.Scene(gorge.SCENE_ID,view,gorge.TICKS[-1],3,gorge.PACKAGE.name,
                                    gorge.ASSET_ID,gorge.SEED)
    args=gorge.stock_control.arguments(scene,folder)
    args[args.index("--ready-timeout-ms")+1]="120000"
    settings=dict(RVX_VALIDATION_PRESET=gorge.PRESET,RVX_VALIDATION_SOURCE_COMMIT=commit,
                  RVX_VALIDATION_RUN_ID=folder.parent.name+"-"+folder.name,
                  RVX_DX12_DEBUG_QUEUE_REPORT_PATH=str(folder/"native.json"),RVX_GORGE_PACK=str(int(enabled)))
    env={k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_","GTEST_"))}
    env["PATH"]=os.pathsep.join([str(RELEASE),str(TREE/"vcpkg_installed/x64-windows/bin"),env["PATH"]])
    write(folder/"launch.json",dict(executable=str(exe),image=digest(exe),args=args,settings=settings))
    print(view,folder.name,"launch",flush=True)
    with (folder/"stdout.log").open("xb") as out:
        subprocess.run(args,executable=str(exe),cwd=RELEASE,env={**env,**settings},stdout=out,stderr=subprocess.STDOUT,
                       creationflags=subprocess.CREATE_NO_WINDOW,timeout=330,check=True)
    gorge.stock_control.validate_native(folder)
    log=(folder/"stdout.log").read_text(encoding="utf8")
    require(not re.search(r"\[(?:critical|error)\]",log,re.I),"Renderer diagnostics")
    frames=gorge.validate_window(folder,settings,shaders,view)
    report=read(folder/(gorge.STEM+".json"))
    gi=validate_gi(report,enabled)
    lines=[s for s in log.splitlines() if MARKER in s]
    require(len(lines)==(len(frames) if enabled else 0),"Lost completed buffer readbacks")
    probes=[]
    if enabled:
        for line,frame in zip(lines,frames,strict=True):
            require(line.startswith(MARKER),"Mixed telemetry")
            probes.append(validate_table(json.loads(line[len(MARKER):]),frame,
                                         probes[-1]["completion"] if probes else 0,expected))
        require(len({(t["addressSha256"],t["metadataSha256"]) for t in probes})==1,"Unstable packed addresses")
    else:
        baseline=read(pack.REPORT)
        archive=pack.REPORT.parent/(view+"-stock")
        verify_pins({archive/p:h for p,h in baseline["runs"][view]["reference"].items()})
        historical=read(archive/(gorge.STEM+"-window.json"))["frames"]
        gorge.compare_frames(frames,historical,False)
    return dict(frames=frames,gi=gi,probes=probes,files={p.name:digest(p) for p in folder.iterdir() if p.is_file()})


def compare(root,a,b):
    results=[]
    for first,last in zip(a["frames"],b["frames"],strict=True):
        require(all(first[k]==last[k] for k in SCENE),"Changed camera, submission, occlusion or draw counts")
        def image(where,frame):
            data=(root/where/frame["image"]).read_bytes()
            return np.frombuffer(data,np.uint8,offset=len(gorge.stock_control.PPM_HEADER)).reshape(1440,2560,3)
        old,new=image("off",first),image("packed",last)
        delta=np.abs(old.astype(np.int16)-new)
        require(np.count_nonzero(delta)>0 and np.ptp(new)>16,"Expected a visible GI response in the gorge")
        results.append(dict(tick=first["tick"],changedPixels=int(np.any(delta,axis=2).sum()),
                            meanAbsRGB=float(delta.mean()),peak=int(delta.max())))
    return results


def main(tag,host,view):
    require(__debug__ and Path.cwd().resolve()==ROOT and HOME.resolve(strict=True)==HOME and
            tag!=host and all(re.fullmatch("[a-z][a-z0-9-]{0,29}",a) for a in (tag,host)),"Expected local tags")
    root,guest=HOME/tag,HOME/host
    require(not os.path.lexists(root) and guest.resolve(strict=True)==guest and
            not list(guest.glob("*.dll")),"Take a fresh run with isolated inputs")
    build=read(guest/"result.json")
    exe=Path(build["image"])
    require(build["schema"]==builder.SCHEMA and build["stock"]==digest(STOCK) and exe==guest/"GorgePacked.exe" and
            set(build["objects"])=={Path(x[0]).stem for x in builder.SOURCES},"Wrong private host")
    commit=gorge.revision()
    shaders,library=shader_inputs(True)
    ledger = load_index(ROOT)
    anchor=next(v for v in ledger["evidence"] if v["verificationId"]=="gorge-pack-run")
    require(anchor["result"]=="passed" and ROOT/anchor["artifact"]==PACK and
            digest(PACK)==anchor["artifactSha256"],"Changed offline address plan")
    prior=read(PACK)
    require(prior["schema"]==ASSET_SCHEMA and prior["passed"],"Unverified bindings")
    pins={**gorge.pinned_assets(view),**library,**gorge.launcher_pins(Path(__file__).resolve(),HERE/"inventory.py"),
          STOCK:build["stock"],exe:build["imageSHA256"],guest/"result.json":digest(guest/"result.json"),
          exe.with_suffix(".map"):build["mapSHA256"],PACK:digest(PACK),
          **{Path(p):h for p,h in build["sources"].items()},**{ROOT/p:h for p,h in prior["pins"].items()},
          **{p:digest(p) for p in RELEASE.glob("*.dll")}}
    for obj in build["objects"].values():
        for key in ("source","generated","object"):
            pins[Path(obj[key])]=obj[key+"SHA256"]
        original=Path(obj["source"])
        require(Path(obj["generated"]).read_text(encoding="utf8")==builder.transform(
                original,original.read_text(encoding="utf-8-sig")),"Wrong instrumented source")
    verify_pins(pins)
    expected=sources(view,prior)
    root.mkdir()
    report=dict(schema="RVX.Gorge.PackedGI.v1",view=view,commit=commit,status="invalid",runs={},
                pins={str(p):h for p,h in pins.items()},
                scope="Private packing every frame. Environment and emission only. No wind, terrain-shading or speed parity.")
    try:
        for arm in ("off","packed"):
            report["runs"][arm]=launch(root/arm,exe,view,arm=="packed",commit,shaders,expected)
        report["comparison"]=compare(root,report["runs"]["off"],report["runs"]["packed"])
        verify_pins(pins)
        require(commit==gorge.revision(),"Mixed revision")
        report["status"]="measured"
        print(view,report["runs"]["packed"]["gi"]["rays"],report["comparison"],flush=True)
    except Exception as exc:
        report["failure"]=f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json",report)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host",required=True)
    parser.add_argument("--view",choices=("hero","forest"),required=True)
    main(**vars(parser.parse_args()))
