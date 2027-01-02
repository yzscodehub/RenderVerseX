"""Compare one and two submitted frames per readback on a frozen pair of terrain cuts."""
import argparse
import csv
from hashlib import sha256
import json
from pathlib import Path
import re
import struct
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent))
import stream
import zones
from cooked import require
from resident import projection
from stage import HOME, ROOT, digest, save

COLUMNS = "tick frameSlot completion lastSubmitted readyBeforeWait waitNs".split()
POLICIES = ("serial-pair","flight-pair")
READBACK = (1,2,20,61,62,149,150,210,255,305,331,420)
FAULT_READBACK = (1,2,61,62,149,150,331,420)
IMMUTABLE = ("resident","peak","published","evicted","uploadedBytes")
TICKS = 420


def read(path):
    return json.loads(path.read_bytes())


def flight_rows(file):
    reader = csv.reader(file,strict=True)
    require(next(reader,None)==COLUMNS,"Wrong flight.csv columns")
    result = []
    for values in reader:
        require(len(values)==len(COLUMNS) and all(re.fullmatch("[0-9]{1,20}",v) for v in values),
                "Malformed flight telemetry")
        row = dict(zip(COLUMNS,map(int,values),strict=True))
        require(max(row.values())<2**64,"Flight counter outside uint64")
        result.append(row)
    return result


def waits(records):
    costs = [r["waitNs"] for r in records]
    depths = [1+r["lastSubmitted"]-r["tick"] for r in records]
    return dict(frames=len(records),maxSubmittedDepth=max(depths),meanSubmittedDepth=sum(depths)/len(depths),
                secondFrameSubmittedBeforeWait=depths.count(2),
                readyBeforeWait=sum(r["readyBeforeWait"] for r in records),
                waitTotalNs=sum(costs),meanWaitNs=sum(costs)/len(costs),
                waitP95Ns=int(np.percentile(costs,95,method="higher")),maxWaitNs=max(costs))


def verify_pairs(policy,poses,rows,flights,feedback):
    require(policy in POLICIES and len(poses)>0 and len(poses)%2==0 and
            len(poses)==len(rows)==len(flights)==len(feedback),"Missing or odd paired timeline")
    first = flights[0]["frameSlot"]
    require(first in (0,1),"Expected two distinct frame slots")
    camera = zones.cameras()
    completion = 0
    varying = []
    for i,(pose,row,f) in enumerate(zip(poses,rows,flights,strict=True)):
        tick = i+1
        expected = tick+int(policy=="flight-pair" and tick%2==1)
        require(pose["tick"]==row["tick"]==f["tick"]==tick and f["lastSubmitted"]==expected and
                f["frameSlot"]==(first+i)%2 and f["readyBeforeWait"] in (0,1) and f["waitNs"]>=0 and
                completion<f["completion"]==row["completion"],f"Unbound slot, submission or fence at tick {tick}")
        completion = f["completion"]
        if i%2:
            require(not pose["cut"] and row["uploads"]==row["detailBytes"]==row["rootBytes"]==0 and
                    all(row[k]==rows[i-1][k] for k in IMMUTABLE),f"Changed page table on pair tail {tick}")
            if np.array_equal(projection(poses[i-1],camera),projection(pose,camera)):
                require(np.array_equal(feedback[i-1],feedback[i]),"Equal cameras selected different frozen cuts")
            elif not np.array_equal(feedback[i-1,:,0],feedback[i,:,0]):
                varying.append([i,tick])
    return dict(**waits(flights),firstSlot=first,distinctDemandPairs=varying,
                firstInPair=waits(flights[::2]),secondInPair=waits(flights[1::2]))


def audit_slots(results,policy,route,table,feedback,rows,corrupted):
    with (results/"flight.csv").open(encoding="ascii",newline="") as f:
        flights = flight_rows(f)
    require(len(flights)==TICKS and route==zones.cameras(),"Unexpected paired route")
    proof = verify_pairs(policy,route["poses"],rows,flights,feedback)
    require(proof["distinctDemandPairs"],"Moving cameras never produced distinct paired demand")
    ledger = zones.audit_slots(results,"retain",route,table,feedback,rows,corrupted)
    require(ledger["clearedAtCuts"]==0,"Unexpected slot flush")
    for phase,summary in ledger["phases"].items():
        phase_rows = [f for f,pose in zip(flights,route["poses"],strict=True) if pose["phase"]==phase]
        summary["cpu"] = waits(phase_rows)
    cold,warm = (ledger["phases"][p] for p in ("cold","return"))
    ledger.update(flight=digest(results/"flight.csv"),submission=proof,
                  returnMinusCold={k:warm[k]-cold[k] for k in ("fallback","published","decodedBytes")})
    return ledger


def archive_inputs(root):
    table,blobs,metadata = zones.compose()
    route = zones.cameras()
    metadata["files"]["route.json"] = digest(root/"route.json")
    require(read(root/"manifest.json")==metadata and read(root/"route.json")==route and
            all((root/name).read_bytes()==data for name,data in blobs.items()),"Changed archive or route")
    require(len(table)==15360 and zones.SLOTS==1088 and zones.LIMIT==32 and zones.POOL==66110208,
            "Different geometry budget")
    return table,route,metadata


def route_bytes(metadata,route,checks):
    data = bytearray(struct.pack("<8s32s32s4I",b"RVXFLOW1",bytes.fromhex(metadata["source"]),
                                bytes.fromhex(metadata["files"]["hierarchy.bin"]),metadata["groups"],
                                len(route["poses"]),zones.SLOTS,zones.LIMIT))
    for pose in route["poses"]:
        data.extend(struct.pack("<4I",pose["tick"],pose["cut"],pose["tick"] in checks,0))
        data.extend(projection(pose,route).tobytes())
    return data


def verify_depths(folder,report,metadata,route,checks,feedback,flights):
    out = folder/"out"
    require(set(report["depths"])=={str(t) for t in checks} and
            {p.name for p in out.glob("*.d32")}=={f"{t}.d32" for t in checks},"Unexpected D32 inventory")
    proof = {}
    for tick in checks:
        ref = report["depths"][str(tick)]
        folder_ref = folder/f"replay-{tick}"
        pose = route["poses"][tick-1]
        selected = feedback[tick-1,:,1]
        cut = (b"RVXCUT01"+bytes.fromhex(metadata["source"])+bytes.fromhex(metadata["files"]["hierarchy.bin"])+
               projection(pose,route).tobytes()+struct.pack("<I",len(selected))+
               np.where(selected==4,255,selected).astype(np.uint8).tobytes())
        require((folder_ref/"cut.bin").read_bytes()==cut and ref["selection"]==sha256(cut).hexdigest() and
                digest(folder_ref/"gpu.log")==ref["log"] and ref["device"]==report["adapter"],
                f"Immediate replay used another camera, device or cut at tick {tick}")
        image = out/f"{tick}.d32"
        depth = np.fromfile(image,dtype="<f4")
        require(depth.size==2560*1440 and np.isfinite(depth).all() and np.all((depth>=0)&(depth<=1)) and
                0<ref["coverage"]==int(np.count_nonzero(depth<1)) and
                digest(image)==ref["depth"]==digest(folder_ref/"output/depth.bin"),
                f"Unpaired or invalid 2K depth at tick {tick}")
        f = flights[tick-1]
        proof[str(tick)] = dict(slot=f["frameSlot"],completion=f["completion"],lastSubmitted=f["lastSubmitted"],
                                depth=ref["depth"],cut=ref["selection"],coverage=ref["coverage"])
    for first in (1,61):
        a,b = proof[str(first)],proof[str(first+1)]
        require(a["slot"]!=b["slot"] and a["completion"]<b["completion"] and
                a["cut"]==b["cut"] and a["depth"]==b["depth"],"Unbound paired depth readbacks")
    require(proof["1"]["depth"]!=proof["61"]["depth"],"No visible warm terrain refinement")
    check_moving_depth(proof)
    return proof


def check_moving_depth(proof):
    a,b = proof["149"],proof["150"]
    require(a["slot"]!=b["slot"] and a["completion"]<b["completion"] and
            a["cut"]!=b["cut"] and a["depth"]!=b["depth"], "Moving D32 pair did not distinguish slots")


def fault_check(root,folder,table,damaged,feedback):
    g,level = damaged
    require(0<=g<len(table) and 0<=level<3 and feedback[0,g,0]==level and
            np.all(feedback[:,g,1]!=level),"Fault missed first demand or reached a draw")
    offset = int(table[g,level]["offset"])
    expected = bytearray((root/"pages.bin").read_bytes())
    expected[offset] ^= 1
    require((folder/"damaged/pages.bin").read_bytes()==expected and
            digest(root/"hierarchy.bin")==digest(folder/"damaged/hierarchy.bin"),"Unexpected fault mutation")
    return dict(group=g,level=level,offset=offset,requestedFrames=int(np.count_nonzero(feedback[:,g,0]==level)),
                selectedFrames=0,pages=sha256(expected).hexdigest())


def run_arm(root,folder,metadata,table,route,policy,backend,fault,pins):
    checks = FAULT_READBACK if fault else READBACK
    stream.run_verified(root,folder,table,route,fault,policy,backend=backend,slots=zones.SLOTS,limit=zones.LIMIT,
                        readback=checks,audit_slots=audit_slots)
    report = read(folder/"result.json")
    out = folder/"out"
    subject = folder/"damaged" if fault else root
    args = [str(stream.EXE),backend,str(subject),str(folder/"route.bin"),str(out),policy]
    launch = read(folder/"launch.json")
    require(launch["args"]==args and launch["fault"]==report["damaged"] and bool(report["damaged"])==fault and
            report["policy"]==policy and report["backend"]==backend and report["geometryPoolBytes"]==zones.POOL and
            report["detailCapacity"]==zones.SLOTS and report["schema"]=="RVX.GridStream.v1" and
            (folder/"route.bin").read_bytes()==route_bytes(metadata,route,checks),"Unbound archive, route or policy")
    for name,value in launch["pins"].items():
        path = Path(name)
        require(pins.get(path,value)==value,"Different pinned program or input across runs")
        pins[path] = value
    ledger = report["residency"]
    for path,expected in ((folder/"launch.json",report["launch"]),(folder/"host.log",report["log"]),
                          (out/"feedback.bin",report["feedback"]),(out/"frames.csv",report["counters"]),
                          (out/"publications.csv",ledger["publications"]),(out/"flight.csv",ledger["flight"])):
        require(digest(path)==expected,"Changed evidence "+str(path))
        pins[path] = expected
    with (out/"flight.csv").open(encoding="ascii",newline="") as f:
        flights = flight_rows(f)
    feedback = np.fromfile(out/"feedback.bin",dtype=np.uint8).reshape(TICKS,len(table),2)
    depth = verify_depths(folder,report,metadata,route,checks,feedback,flights)
    for tick in checks:
        replay = folder/f"replay-{tick}"
        pair = depth[str(tick)]
        pins[out/f"{tick}.d32"] = pins[replay/"output/depth.bin"] = pair["depth"]
        pins[replay/"cut.bin"] = pair["cut"]
        pins[replay/"gpu.log"] = report["depths"][str(tick)]["log"]
    pins[folder/"result.json"] = digest(folder/"result.json")
    return dict(policy=policy,device=report["adapter"],receipt=pins[folder/"result.json"],
                demand=sha256(feedback[:,:,0].tobytes()).hexdigest(),feedback=report["feedback"],
                totals=report["totals"],depth=depth,**ledger,
                fallback=sum(p["fallback"] for p in ledger["phases"].values()),
                fault=fault_check(root,folder,table,report["damaged"],feedback) if fault else None)


def compare(arms):
    require(set(arms)=={*POLICIES,"damaged"} and len({(r["device"],r["demand"]) for r in arms.values()})==1,
            "Different GPU or requested LOD sequence")
    require(len({r["depth"]["1"]["depth"] for r in arms.values()})==1,
            "Initial root-only depth differs across runs")
    a,b = (arms[key] for key in POLICIES)
    return dict(meanWaitDeltaNs=b["submission"]["meanWaitNs"]-a["submission"]["meanWaitNs"],
                fallbackDelta=b["fallback"]-a["fallback"],detailBytesDelta=b["totals"]["uploadedBytes"]-
                a["totals"]["uploadedBytes"],perPhase={phase:dict(
                    fallbackDelta=b["phases"][phase]["fallback"]-p["fallback"],
                    waitDeltaNs=b["phases"][phase]["cpu"]["waitTotalNs"]-p["cpu"]["waitTotalNs"])
                    for phase,p in a["phases"].items()})


def main(archive,output,backend):
    require(ROOT==Path.cwd().resolve() and HOME.resolve()==HOME and archive!=output and
            all(re.fullmatch("[a-z][a-z0-9-]{0,38}",x) for x in (archive,output)),"Expected fresh local tags")
    root,target = HOME/archive,HOME/output
    require(root.resolve(strict=True)==root,"Redirected archive")
    target.mkdir(exist_ok=False)
    arms = {}
    result = dict(schema="RVX.GridFlight.v1",passed=False,backend=backend,archive=archive,runs=arms,
                  slots=zones.SLOTS,detailLimitPerPair=zones.LIMIT,geometryPoolBytes=zones.POOL,
                  scope="Submitted depth at collection and host wait costs. No claim of concurrent GPU execution or FPS.",
                  comparison="Flight minus serial. Each run is checked against its own independent immediate D32 replay.")
    try:
        paths = [Path(__file__).resolve(),Path(zones.__file__),Path(stream.__file__),root/"manifest.json",
                 HOME/"library/manifest.json",*(HERE.parent/name for name in
                 ("library.py","library_gpu.py","hierarchy.py","pack.py","grid_native.py","resident.py","fixture.py"))]
        pins = {p:digest(p) for p in paths}
        table,route,metadata = archive_inputs(root)
        result.update(driver=pins[paths[0]],manifest=pins[root/"manifest.json"],inputs=metadata["files"])
        for name,policy,fault in (("serial-pair","serial-pair",False),("flight-pair","flight-pair",False),
                                  ("damaged","flight-pair",True)):
            arms[name] = run_arm(root,target/name,metadata,table,route,policy,backend,fault,pins)
            print(name,arms[name]["submission"]["meanWaitNs"],"ns mean host wait",arms[name]["fallback"],
                  "fallback selections",flush=True)
        result["delta"] = compare(arms)
        require(all(digest(p)==value for p,value in pins.items()),"Bound inputs or results changed during replay")
        result["pins"] = {str(p):value for p,value in pins.items()}
        result["passed"] = True
    except Exception as exc:
        result["error"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        save(target/"result.json",result)


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive")
    parser.add_argument("output")
    parser.add_argument("--backend",required=True,choices=("dx12","vulkan"))
    main(**vars(parser.parse_args()))
