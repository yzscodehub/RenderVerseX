"""Compare uninstrumented and side-readback room captures at an identical Vulkan resource path."""
import argparse
from itertools import combinations
import re
import shutil

import replay as stages
from replay import (BIN, EXE, HERE, HOME, ROOT, Path, check, finish, inventory, lab, np, pixels,
                    read, room, sha, write)


def run(tag,host,cook):
    check(__debug__ and Path.cwd()==ROOT and HOME.resolve(strict=True)==HOME and
          len({tag,host,cook})==3 and all(re.fullmatch("[a-z][a-z0-9-]{0,30}",k) for k in (tag,host,cook)),
          "Expected new checkout-local tags")
    root,guest,package=HOME/tag,HOME/host,HOME/cook
    check(all(k.resolve(strict=True)==k for k in (guest,package)),"Redirected evidence")
    instrumented,shaders,pins=stages.setup(guest,package,"vulkan")
    for path in (Path(__file__).resolve(),HERE/"replay.py"):
        pins[path]=sha(path)
    root.mkdir()
    report=dict(schema="RVX.Room.Crosscheck.v1",backend="vulkan",status="invalid",runs=[],pairs=[],
                pins={str(k):v for k,v in pins.items()},
                scope="Same staged path. Only instrumented captures have internal stage samples and recorded camera bytes.")
    try:
        app=root/"app"
        base=room.stage(app,package/"Shaders")
        check(base[EXE]==pins[BIN/EXE] and all(base["Shaders/"+k]==v for k,v in shaders.items()),
              "Original stage mismatch")
        report["stockFiles"]=base
        expected=dict(base)
        records=[]
        for index,mode in enumerate(("release","probe","probe","release","release","probe")):
            probe=mode=="probe"
            src=instrumented if probe else BIN/EXE
            target=app/EXE
            check(target.resolve(strict=True)==target and target.stat().st_nlink==1 and inventory(app)==expected,
                  "Foreign or changed private stage")
            if expected[EXE]!=pins[src]:
                shutil.copyfile(src,target)
                expected[EXE]=pins[src]
            check(inventory(app)==expected,"Executable not staged exactly")
            folder=root/("visit-"+str(index))
            folder.mkdir()
            capture=finish.launch(folder,app,"vulkan",360,True,True,True,production=True,
                                  label="-tour-copy" if probe else "-tour-stock",retrace="copy" if probe else None)
            capture.pop("scores")
            folder=folder/capture["name"]
            command=read(folder/"command.json")
            check(inventory(app)==expected and command["args"][0]==str(app/EXE) and
                  command["settings"].get("RVX_ROOM_RETRACE")==("copy" if probe else None),
                  "Mode or loaded images changed")
            sample=read(folder/"sample.json")
            execution=sample["visualContractReceipt"]["renderExecutionReceipt"]
            names=[name for f in execution["features"] for name in f["graphPassNames"]]
            check(all(names.count(k)==int(probe) for k in lab.PASSES),"Unexpected graph")
            identity=dict(controls=capture["controls"],revision=execution["frameIdentity"]["sceneRevision"],
                          exposure=sample["renderDiagnostics"]["postProcessActualExecution"]["adaptedEV100"],
                          assets=[x["observedContentIdentity"]["digest"] for x in sample["assets"]])
            check(not index or identity==report["runs"][0]["identity"],"Changed declared scene or camera")
            data=dict(image=pixels(folder/"frame.ppm"))
            proof=dict(mode=mode,folder=folder.relative_to(ROOT).as_posix(),image=expected[EXE],capture=capture,
                       identity=identity)
            if probe:
                data["path"],proof["preRoll"],proof["tail"]=stages.cameras(
                    (folder/"camera.bin").read_bytes(),capture["frame"])
                data["planes"],proof["readback"]=stages.decode((folder/"retrace.bin").read_bytes(),
                    (folder/"host.log").read_text(encoding="utf8",errors="replace"),capture["frame"])
            else:
                check(not (folder/"camera.bin").exists() and not (folder/"retrace.bin").exists(),
                      "Unexpected side readback in production")
            report["runs"].append(proof)
            records.append(data)
            print(index,mode,capture["frame"],capture["rays"],flush=True)
        for i,j in combinations(range(len(records)),2):
            one,two=report["runs"][i],report["runs"][j]
            a,b=records[i],records[j]
            diff=np.abs(a["image"].astype(np.int16)-b["image"]).max(axis=2)
            row=dict(left=i,right=j,sameMode=one["mode"]==two["mode"],changed=int(np.count_nonzero(diff)),
                     displayOverOne=int(np.count_nonzero(diff>1)),peak=int(diff.max()),
                     sameGI=all(one["capture"][k]==two["capture"][k] for k in ("rays","hits")))
            if "path" in a and "path" in b:
                row["probeComparison"]=stages.stage_pair(a,b)
            report["pairs"].append(row)
        check(all(inventory(ROOT/r["folder"])==r["capture"]["files"] for r in report["runs"]) and
              inventory(app)==expected and all(sha(k)==v for k,v in pins.items()),"Changed comparison inputs")
        report["status"]="measured"
    except Exception as exc:
        report["failure"]=f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json",report)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host",required=True)
    parser.add_argument("--cook",required=True)
    run(**vars(parser.parse_args()))
