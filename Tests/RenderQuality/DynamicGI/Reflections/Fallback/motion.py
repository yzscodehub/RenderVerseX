"""Check the isolated contact treatment on moving 2K frames without assigning fixed object labels."""
import argparse
from collections import Counter
import os
from pathlib import Path
import re
import shutil

import measure as lab
from measure import BIN, EXE, HOME, ROOT, TREE, check, finish, inventory, np, pixels, read, room, sha, write

TICKS = (120,360)


def neighborhood(active,radius=3):
    check(active.dtype==np.bool_ and active.ndim==2 and 0<=radius<=8,"Invalid influence region")
    padded = np.pad(active,radius)
    h,w = active.shape
    out = np.zeros_like(active)
    for y in range(2*radius+1):
        for x in range(2*radius+1):
            out |= padded[y:y+h,x:x+w]
    return out


def spatial_delta(before,after,mask):
    check(before.shape==after.shape==(*mask.shape,3) and before.dtype==after.dtype==np.uint8 and
          mask.dtype==np.uint8 and not np.any((mask==1)|(mask>4)),"Expected aligned trace classification")
    diff = np.abs(after.astype(np.int16)-before).max(axis=2)
    active = mask==2
    near = neighborhood(active)
    return dict(total=int(diff.size),replaced=int(active.sum()),changed=int((diff>0).sum()),
                changedOverOne=int((diff>1).sum()),changedInside=int(((diff>1)&active).sum()),
                changedOutside=int(((diff>1)&~active).sum()),fartherThanThree=int(((diff>1)&~near).sum()),
                maxFar=int(diff[~near].max(initial=0)),peak=int(diff.max()),
                selectedMeanAbsMax=float(diff[active].mean()) if active.any() else None)


def exact(folder,mode,frame,tick):
    report = read(folder/"sample.json")
    visual = report["visualContractReceipt"]
    actual = visual["renderExecutionReceipt"]
    diagnostics = report["renderDiagnostics"]
    post = diagnostics["postProcessActualExecution"]
    command = read(folder/"command.json")
    check(visual["captureTick"]==tick and report["showcaseTour"] and
          command["args"].count("--showcase-tour")==command["args"].count("--room-gi-ssr")==1 and
          command["settings"].get("RVX_ROOM_RETRACE")==mode and
          "RoomLocalSpecularOcclusion" in report["enabledFeatures"] and
          frame==actual["frameIdentity"]["frameSequence"]==report["presentedFrameSequence"],
          "Lost moving room controls")
    names = [n for feature in actual["features"] for n in feature["graphPassNames"]]
    checked = ["RayTracedDiffuseGI","DiffuseGIReplacement","SSRProbeIBLResolve",*lab.PASSES]
    check([v for v in names if v in checked]==checked and Counter(names)["TAAResolve"]==1,
          "Lost primary GI, SSR, retrace or presentation")
    values = lab.check_counters((folder/"host.log").read_text(encoding="utf-8",errors="replace"),frame,mode)
    mask = lab.unpack_mask((folder/"retrace.bin").read_bytes(),values,mode)
    identity = dict(camera=actual["viewIdentity"],scene=actual["frameIdentity"]["sceneRevision"],
                    jitter=post["currentJitterPixels"],previous=post["previousJitterPixels"],
                    inputs=[a["observedContentIdentity"]["digest"] for a in report["assets"]])
    check(len(identity["inputs"])==2 and all(a["verified"] for a in report["assets"]),"Invalid asset set")
    return dict(identity=identity,sequence=frame,request=values["request"],completion=values["completion"],
                rays=values["rays"],hits=values["hits"],through=values["transmission"],
                noLaunch=values["noValidDirection"],**values["regions"]["full"]),mask


def main(tag,backend,host,cook):
    check(__debug__ and ROOT==Path.cwd().resolve() and HOME.resolve(strict=True)==HOME and
          len({tag,host,cook})==3 and all(re.fullmatch("[a-z][a-z0-9-]{0,30}",s) for s in (tag,host,cook)),
          "Choose separate checkout-local tags")
    root,guest,package = HOME/tag,HOME/host,HOME/cook
    check(not os.path.lexists(root) and all(p.resolve(strict=True)==p for p in (guest,package)),"Unsafe inputs")
    target = "DX12" if backend=="dx12" else "Vulkan"
    fixture = TREE/"Tests/Fixtures/Gfx25CandidateShaders"/target
    exe,pins,independent = lab.host_inputs(guest)
    pack,shaders,diff,kind = lab.shader_inputs(package,backend,target,fixture,independent)
    check(independent and kind=="grazing","Expected the separately compiled grazing contact treatment")
    for path in (Path(__file__).resolve(),lab.HERE/"measure.py",lab.FINISH/"study_finish.py",lab.FINISH/"contact.py",
                 lab.FINISH/"support.py",lab.HERE.parent/"compare.py",lab.HERE.parents[1]/"room.py",
                 lab.HERE/"Retrace.hlsli",lab.HERE/"cook_retrace.py",package/"result.json",BIN/EXE):
        pins[path] = sha(path)
    root.mkdir()
    report = dict(schema="RVX.Room.MovingRetrace.v1",status="invalid",backend=backend,variant=kind,views={},
                  pins={str(p):v for p,v in pins.items()},changed=diff,
                  scope="Two motion endpoints. No fixed receiver interpretation, sequence quality or timing claim.")
    try:
        app = root/"app"
        baseline = inventory(fixture)
        files = room.stage(app,pack)
        shutil.copyfile(exe,app/EXE)
        files[EXE] = pins[exe]
        report["files"] = files
        check(inventory(app)==files and all(files["Shaders/"+k]==v for k,v in shaders.items()) and
              not set(baseline)-set(shaders),"Changed stage inputs")
        for tick in TICKS:
            controls = {}
            masks,frames = {},{}
            order = ("copy","trace") if tick==TICKS[0] else ("trace","copy")
            for arm in order:
                capture = finish.launch(root,app,backend,tick,True,True,True,production=True,
                                        retrace=arm,label="-tour-"+arm)
                directory = root/capture["name"]
                diag,masks[arm] = exact(directory,arm,capture["frame"],tick)
                frames[arm] = pixels(directory/"frame.ppm")
                # Screen rectangles from a fixed Hero must never become moving object evidence.
                capture.pop("scores")
                controls[arm] = dict(capture=capture,dispatch=diag)
            left,right = controls["copy"],controls["trace"]
            check(left["dispatch"]["identity"]==right["dispatch"]["identity"] and
                  all(left["capture"][k]==right["capture"][k] for k in ("controls","rays","hits")) and
                  np.array_equal(masks["copy"]>0,masks["trace"]>0),"Unequal inputs, GI work or eligible pixels")
            delta = spatial_delta(frames["copy"],frames["trace"],masks["trace"])
            report["views"][str(tick)] = dict(controls=controls,comparison=delta,order=order)
            print(tick,delta,flush=True)
        check(inventory(app)==files and inventory(pack)==shaders and inventory(fixture)==baseline and
              all(sha(p)==v for p,v in pins.items()) and
              all(inventory(root/c["capture"]["name"])==c["capture"]["files"]
                  for row in report["views"].values() for c in row["controls"].values()),
              "Changed moving evidence")
        report["status"] = "measured"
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
