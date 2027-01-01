"""Pair the original room with a pass-through and a real selective ray dispatch."""
import argparse
from collections import Counter
import os
from pathlib import Path
import re
import shutil
import struct
import sys

HERE = Path(__file__).resolve().parent
FINISH = HERE.parent/"RoomFinish"
sys.path.insert(0,str(FINISH))
import contact
import support
from contact import BIN, EXE, HOME, ROOT, TREE, check, finish, inventory, np, pixels, read, room, sha, write

ROIS = ("full","hearth","mirror","floor","window")
COUNT_FIELDS = ("examined","eligible","applied","allMiss")
PASSES = ("RoomRetraceClear","RoomRetrace","RoomRetraceReadback")
ARMS = ("stock","private","copy","trace")


def check_counters(log,frame,mode):
    matches = [s for s in log.splitlines() if "RVX_RETRACE" in s]
    check(mode in ARMS and len(matches) == int(mode in ("copy","trace")), "Unexpected readback multiplicity")
    if not matches:
        return None
    line, = matches
    check(re.fullmatch(r"RVX_RETRACE(?: [0-9]+){67}",line), "Malformed readback")
    sequence,request,completion,*data = map(int,line.split()[1:])
    check(sequence == frame and all(0 < k < 2**64-1 for k in (sequence,request,completion)) and
          all(0 <= k < 2**32 for k in data) and data[1] == 0 and not any(data[4:8]+data[29:]),
          "Unbound, invalid or overflowing transport")
    rays,_,hits,through = data[:4]
    regions = {}
    for index,name in enumerate(ROIS):
        x,y,r,b = contact.ROIS[name]
        start = 8+index*4
        area,eligible,applied,miss = data[start:start+4]
        check(area == (r-x)*(b-y) and eligible <= area and
              applied+miss <= (eligible if mode=="trace" else 0), "Invalid classification for "+name)
        regions[name] = dict(zip(COUNT_FIELDS,(area,eligible,applied,miss),strict=True))
    full = regions["full"]
    for field in COUNT_FIELDS:
        check(sum(regions[k][field] for k in ROIS[1:]) <= full[field], "Disjoint count exceeds full dispatch")
    if mode == "trace":
        check(sum(r["eligible"]-r["applied"]-r["allMiss"] for k,r in regions.items() if k!="full")
              <=data[28],"Disjoint regions exceed non-launch budget")
    check(through <= hits <= rays <= (full["applied"]+full["allMiss"])*4*32 and
          (rays == data[28] == 0 if mode=="copy" else
           full["eligible"] == full["applied"]+full["allMiss"]+data[28] and
           hits-through >= full["applied"] and rays-hits >= full["allMiss"] and rays > 0),
          "Unexpected ray workload")
    return dict(frame=frame,request=request,completion=completion,rays=rays,hits=hits,transmission=through,
                regions=regions,noValidDirection=data[28],words=data)


def unpack_mask(raw,telemetry,arm):
    header = struct.pack("<3Q64I",telemetry["frame"],telemetry["request"],telemetry["completion"],
                         *telemetry["words"])
    check(arm in ("copy","trace") and len(raw)==len(header)+1843200 and raw.startswith(header),
          "Unbound outcome mask")
    pairs = np.frombuffer(raw,dtype=np.uint8,offset=len(header))
    mask = np.empty((1440,2560),dtype=np.uint8)
    mask[:,0::2] = (pairs & 15).reshape(1440,1280)
    mask[:,1::2] = (pairs >> 4).reshape(1440,1280)
    check(int(mask.max()) <= (1 if arm=="copy" else 4) and
          (arm=="copy" or not np.any(mask==1)) and int(np.sum(mask==4))==telemetry["noValidDirection"],
          "Invalid pixel outcome")
    for name,stats in telemetry["regions"].items():
        x,y,r,b = contact.ROIS[name]
        counts = np.bincount(mask[y:b,x:r].ravel(),minlength=5)
        check([stats[k] for k in COUNT_FIELDS] ==
              [int(counts.sum()),int(counts[1:].sum()),int(counts[2]),int(counts[3])],
              "Mask and GPU count mismatch at "+name)
    return mask


def opening_checks(images,ray,mask):
    trace,copy = images["trace"],images["copy"]
    points = support.point_scores(trace,copy,ray)
    for name,(x,y) in support.POINTS.items():
        points[name]["route"] = int(mask[y,x])
    x,y,r,b = support.REGIONS["opening"]
    region = support.stats(trace[y:b,x:r],copy[y:b,x:r])
    return dict(points=points,opening=region,
                openingSafe=points["opening"]["route"]!=2 and region["maxChannel"]<=1 and
                            points["opening"]["error"]<=points["opening"]["stockError"]+1,
                panelsImproved=all(points[k]["route"]==2 and points[k]["error"] < points[k]["stockError"]
                                   for k in ("panelA","panelB")))


def validate_capture(directory,app,arm,backend):
    record = read(directory/"sample.json")
    info = contact.capture_identity(record,backend,False)
    command = read(directory/"command.json")
    mode = arm if arm in ("copy","trace") else None
    args = command["args"]
    check(command["settings"].get("RVX_ROOM_RETRACE") == mode and
          args[0] == str(app/EXE) and args.count("--room-gi-ssr")==1 and "--showcase-tour" not in args and
          "--room-gi-lights" not in args and "--room-gi-layers" not in args and
          "RoomLocalSpecularOcclusion" in record["enabledFeatures"], "Unmatched room mode")
    features = record["visualContractReceipt"]["renderExecutionReceipt"]["features"]
    stages = [p for k in features for p in k["graphPassNames"]]
    counts = Counter(stages)
    check(all(counts[p] == int(mode is not None) for p in PASSES), "Missing or unexpected retrace graph")
    if mode:
        order = ["RayTracedDiffuseGI","DiffuseGIReplacement","SSRProbeIBLResolve",*PASSES]
        check([p for p in stages if p in order] == order, "Missing or reordered dependency")
    telemetry = check_counters((directory/"host.log").read_text(encoding="utf-8",errors="replace"),info["frame"],arm)
    check((directory/"retrace.bin").is_file() == bool(telemetry),"Missing or unexpected GPU classifications")
    return info,telemetry


def host_inputs(host):
    summary = read(host/"result.json")
    exe = Path(summary["image"])
    independent = summary["schema"] == "RVX.Room.IndependentRetrace.v1"
    extra = {"RayTracingPipelines"} if independent else set()
    check((independent or summary["schema"] == "RVX.Room.RetraceHost.v1") and exe == host/EXE and
          Path(summary["stockPath"]) == BIN/EXE and summary["stock"] == sha(BIN/EXE) and
          set(summary["objects"]) == {"DiffuseGI","ReflectionFeatureAdapter","RenderSubsystem"}|extra,
          "Wrong Release base or private host substitutions")
    pins = {Path(k):v for k,v in summary["sources"].items()}
    pins.update({host/"result.json":sha(host/"result.json"),exe:summary["imageSHA256"],
                 exe.with_suffix(".map"):summary["mapSHA256"]})
    for unit in summary["objects"].values():
        for key in ("source","generated","object"):
            pins[Path(unit[key])] = unit[key+"SHA256"]
    for name in ("build_retrace.py","Retrace.h","Retrace.inl"):
        check(HERE/name in pins,"Unpinned host source")
    check(all(sha(p)==h for p,h in pins.items()),"Host inputs changed")
    return exe,pins,independent


def shader_inputs(cook,backend,target,fixture,independent):
    summary = read(cook/"result.json")
    pack = cook/"Shaders"
    source = inventory(fixture)
    shaders = inventory(pack)
    diff = {name:h for name,h in shaders.items() if source.get(name)!=h}
    variant = summary["variant"]
    check(variant in (("contact","full","grazing") if independent else ("shared",)), "Shader and pipeline disagree")
    extra = set(shaders)-set(source)
    if independent:
        check(summary["primary"] in source and summary["primary"] not in diff and len(extra)==1 and
              summary["overrides"][next(iter(extra))]=="RayTracing/RoomRetrace.hlsl",
              "Primary transport changed or second raygen unavailable")
    check(summary["schema"] == "RVX.Room.RetraceCook.v1" and summary["backend"] == backend and
          summary["status"] == "measured" and summary["passed"] is True and set(source)<=set(shaders) and
          len(extra)==int(independent) and
          len(diff)==2 and all(k.endswith(".rvxshader") for k in diff),"Unexpected shader substitutions")
    check(source==summary["stock"] and shaders==summary["shaders"] and diff==summary["changed"] and
          all(Path(k).parts[0] == target for k in diff) and
          {a for a in summary["overrides"].values()} ==
              {"RayTracing/RoomRetrace.hlsl" if independent else "RayTracing/RayTracedDiffuseGI.hlsl",
               "Reflection/HiZScreenSpaceReflection.hlsl"} and
          set(summary["overrides"])==set(diff) and all(sha(ROOT/k)==v for k,v in summary["pins"].items()) and
          inventory(contact.SOURCE)==summary["originalSources"] and inventory(cook/"source")==summary["privateSources"],
          "Unverified private shader files")
    return pack,shaders,diff,variant


def differences(stock,image):
    delta = np.abs((image.astype(np.float32)-stock)@contact.LUMA)
    return dict(pixels=int(np.any(image!=stock,axis=2).sum()),mae=float(delta.mean()),
                p99=float(np.percentile(delta,99)),maximum=float(delta.max()))


def qualify(runs,regions):
    trace,copy = (runs[a]["telemetry"] for a in ("trace","copy"))
    check(all(trace["regions"][n]["eligible"] == copy["regions"][n]["eligible"] for n in ROIS),
          "Different eligibility on aligned inputs")
    # A single image can motivate a larger experiment but cannot establish a default.
    gates = dict(unchangedDiffuse=len({(r["receipt"]["rays"],r["receipt"]["hits"]) for r in runs.values()}) == 1,
                 passThrough=runs["copy"]["fromPrivate"]["mae"] < .01,
                 matchedPrograms=runs["private"]["fromStock"]["mae"] < .01,
                 mirror=regions["mirror"]["deltaMae"] < -1 and trace["regions"]["mirror"]["applied"] > 0,
                 hearth=regions["hearth"]["deltaMae"] < -1 and trace["regions"]["hearth"]["applied"] > 0,
                 broadHearth=regions["hearthWide"]["deltaMae"] <= 0,
                 full=regions["full"]["deltaMae"] <= 0,
                 protected=all(regions[k]["deltaMae"]<=.5 for k in
                               ("hearthSide","floor","pot","potLeft","mirrorEdge","sofa","window","ceiling")))
    return dict(passed=all(gates.values()),gates=gates)


def stage_independent(app,stock,exe,pack,diff):
    # Only a fresh copy is changed. Keep an immutable stock sibling, and
    # reuse identical absolute cooked paths for all four launch commands.
    check(app.resolve(strict=True)==app and app.parent.parent==HOME and app.name=="experiment" and
          inventory(app)==stock and inventory(app.parent/"original")==stock,"Private staging area changed")
    updates = {EXE:exe}
    for name,digest in diff.items():
        path = Path(name)
        check(len(path.parts)==2 and path.parts[0] in ("DX12","Vulkan") and
              re.fullmatch("[0-9a-f]{16}[.]rvxshader",path.name) and sha(pack/path)==digest,
              "Untrusted private shader filename")
        updates["Shaders/"+name] = pack/path
    expected = dict(stock)
    for name,src in updates.items():
        dst = app/name
        check(dst.resolve()==dst and (not os.path.lexists(dst) or
              (dst.is_file() and dst.stat().st_nlink==1 and sha(dst)==stock[name])),
              "Refusing to update a redirected or shared staged copy")
        shutil.copyfile(src,dst)
        expected[name] = sha(src)
    check(inventory(app)==expected and inventory(app.parent/"original")==stock,"Unexpected staging change")
    return expected


def main(tag,backend,host,cook):
    check(__debug__ and ROOT == Path.cwd().resolve() and HOME.resolve(strict=True)==HOME and
          len({tag,host,cook})==3 and all(re.fullmatch("[a-z][a-z0-9-]{0,30}",s) for s in (tag,host,cook)),
          "Use separate local tags")
    root,guest,package = HOME/tag,HOME/host,HOME/cook
    check(not os.path.lexists(root) and all(p.resolve(strict=True)==p for p in (guest,package)), "Unsafe inputs")
    target = "DX12" if backend=="dx12" else "Vulkan"
    fixture = TREE/"Tests/Fixtures/Gfx25CandidateShaders"/target
    exe,pins,independent = host_inputs(guest)
    pack,shaders,diff,variant = shader_inputs(package,backend,target,fixture,independent)
    for item in (BIN/EXE,package/"result.json",HERE/"cook_retrace.py",HERE/"Retrace.hlsli",
                 Path(__file__).resolve(),FINISH/"study_finish.py",FINISH/"contact.py",FINISH/"support.py",
                 HERE.parent/"compare.py",
                 HERE.parents[1]/"room.py"):
        pins[item]=sha(item)
    ray,reference = contact.reference(backend,fixture)
    root.mkdir()
    runs = {}
    report = dict(schema="RVX.Room.Retrace.v1",backend=backend,variant=variant,status="invalid",runs=runs,reference=reference,
                  pins={str(k):v for k,v in pins.items()},changed=diff,rois=contact.ROIS,
                  scope="One fixed Hero, seed 2603. Display luma against incident-lit reflections. No timing claim.")
    try:
        stockApp,privateApp = root/"original",root/"experiment"
        stockFiles = room.stage(stockApp,fixture)
        check(room.stage(privateApp,fixture)==stockFiles and stockFiles[EXE]==pins[BIN/EXE],"Wrong launch base")
        report.update(stockFiles=stockFiles,sameAppPath=True)
        images,masks = {},{}
        for arm in ARMS:
            app = privateApp
            if arm=="private":
                privateFiles = stage_independent(app,stockFiles,exe,pack,diff)
                check({k for k,v in privateFiles.items() if v!=stockFiles.get(k)}=={EXE,*("Shaders/"+k for k in diff)},
                      "Unexplained program, asset or DLL drift")
                report["privateFiles"] = privateFiles
            launchFiles = stockFiles if arm=="stock" else privateFiles
            check(inventory(app)==launchFiles, "Mixed stage before launch")
            mode = arm if arm in ("copy","trace") else None
            capture = finish.launch(root,app,backend,120,False,True,True,label="-"+arm,production=True,retrace=mode)
            folder = root/capture["name"]
            info,telemetry = validate_capture(folder,app,arm,backend)
            check(inventory(app)==launchFiles, "Changed stage after launch")
            item = runs[arm] = dict(capture=capture,receipt=info,telemetry=telemetry,
                                    executableSHA256=launchFiles[EXE],stage="stock" if arm=="stock" else "private")
            check(info["identity"]==reference["identity"] and
                  capture["controls"]==runs["stock"]["capture"]["controls"],"Changed view, exposure, or jitter")
            image = images[arm] = pixels(folder/"frame.ppm")
            item["fromStock"] = differences(images["stock"],image)
            if arm in ("copy","trace"):
                masks[arm] = unpack_mask((folder/"retrace.bin").read_bytes(),telemetry,arm)
                item["fromPrivate"] = differences(images["private"],image)
                print(arm,telemetry["rays"],telemetry["regions"],flush=True)
        check(np.array_equal(masks["copy"]!=0,masks["trace"]!=0),"Eligible pixels changed between arms")
        report["eligibilityExact"] = True
        detail = report["closeups"] = opening_checks(images,ray,masks["trace"])
        regions = report["regions"] = contact.compare(images["copy"],images["trace"],ray)
        report["againstStock"] = contact.compare(images["stock"],images["trace"],ray)
        checks = qualify(runs,regions)["gates"]
        checks.update(opening=detail["openingSafe"],panels=detail["panelsImproved"],
                      againstStock=contact.grade(report["againstStock"])["passed"])
        report["quality"] = dict(passed=all(checks.values()),gates=checks)
        if variant in ("contact","grazing"):
            contact_only = dict(checks)
            del contact_only["mirror"],contact_only["panels"]
            contact_only.update(mirrorPreserved=regions["mirror"]["deltaMae"]<=.5,
                                bothPanelsStable=all(detail["points"][k]["maxChannelChange"]<=1
                                                    for k in ("panelA","panelB")))
            report["contactOnly"] = dict(passed=all(contact_only.values()),gates=contact_only)
        check(inventory(stockApp)==stockFiles and inventory(privateApp)==privateFiles and inventory(pack)==shaders and
              all(inventory(root/x["capture"]["name"])==x["capture"]["files"] for x in runs.values()) and
              all(sha(k)==v for k,v in pins.items()) and inventory(Path(reference["directory"]))==reference["files"],
              "Files changed during replay")
        report["status"] = "measured"
        print(report["quality"],flush=True)
    except Exception as exc:
        report["failure"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json",report)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend",required=True,choices=("dx12","vulkan"))
    parser.add_argument("--host",required=True)
    parser.add_argument("--cook",required=True)
    main(**vars(parser.parse_args()))
