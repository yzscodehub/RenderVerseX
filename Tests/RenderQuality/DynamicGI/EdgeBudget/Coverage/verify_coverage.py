"""Verify same-program full and interleaved edge populations over repeated jitter phases."""
from collections import Counter
import csv
from hashlib import sha256
from io import StringIO
import json
from pathlib import Path
import re

MASK = (1 << 32)-1
SEEDS = (2603,2609,2617,2621)
MODES = ("both","moved","jump","sweep","settle")
ARMS = ("fixed","edge")
MOVES = {"jump":(119,), "sweep":range(60,100), "settle":range(20,60)}


def check(ok, message):
    if not ok:
        raise ValueError(message)


def records(root, item, name, width):
    folder = root/item["directory"]
    path = folder/name
    check(folder.parent == root and folder.name == item["directory"] and path.resolve(strict=True) == path,
          "Redirected ledger path")
    data = path.read_bytes()
    check(sha256(data).hexdigest() == item["files"][name], f"Changed {name}")
    return decode(data,name,width)


def decode(data,name,width):
    result = {}
    for fields in csv.reader(StringIO(data.decode("ascii")),strict=True):
        check(len(fields)==width and all(re.fullmatch("[0-9]{1,20}",s) for s in fields), f"Malformed {name}")
        frame,*values = map(int,fields)
        bound = 2**64 if name=="present.csv" else 2**32
        check(0 < frame < 2**64 and frame not in result and all(v < bound for v in values),
              f"Duplicate or out-of-range {name} row at frame {frame}")
        result[frame] = values
    check(result,f"Empty {name}")
    return result


def timeline(root, item, policy):
    """Bind the deterministic interval by physical sequence, never by CSV row order."""
    present = records(root,item,"present.csv",11)
    edges = records(root,item,"edge.csv",9)
    coverage = records(root,item,"coverage.csv",9) if policy is not None else {}
    return join(item,policy,present,edges,coverage)


def join(item,policy,present,edges,coverage):
    check(edges.keys() <= present.keys() and coverage.keys() <= present.keys(), "Orphan GPU record")
    timing = "workload" in item
    length = 240 if timing else 120
    seed = 2603 if timing else item["seed"]
    adaptive = item["policy"] == "adaptive"
    track = item["trajectory"]
    first,last = track["first"],track["last"]
    check(last == max(present) == first+length-1 and (timing or last == item["frame"]) and
          (track["firstTick"],track["lastTick"]) == (0,length-1), "Wrong endpoint or epoch length")
    moves = (range(100,140) if item["workload"]=="sweep" else ()) if timing else MOVES.get(item["mode"],())
    mass = 0
    active = {}
    for tick in range(length):
        frame = first+tick
        check(frame in present and frame in edges and (policy is None or frame in coverage),
              f"Missing deterministic evidence at tick {tick}, frame {frame}")
        moving = tick in moves
        if moving:
            mass = 0
        n = 1 if adaptive and mass >= 256 else 4
        after = min(1024,mass+n)
        expected = [tick,seed,int(adaptive),int(tick>0),int(tick>0 and not moving),int(moving),mass,n,after]
        check(present[frame][:-1] == expected, f"Unbound Present, motion or budget at tick {tick}")
        mass = after
        nominal,receivers,extra,directions,rays,hits,visible,truncated = edges[frame]
        check(n == nominal and 0 < receivers <= 2560*1440 and directions == receivers*n+extra and
              directions <= rays and 0 < hits <= rays and 0 < visible <= rays and truncated == 0 and
              (extra == 0 if n==4 else 0 < extra < receivers), f"Invalid edge work at tick {tick}")
        if policy is None:
            if n == 1:
                active[tick] = (receivers,extra)
            continue
        mode,nominal,count,selected,total,part,xor,part_xor = coverage[frame]
        check(mode == policy and n == nominal and selected == extra, f"Wrong policy or selection at tick {tick}")
        if n == 4:
            check(not any(coverage[frame][2:]), f"Unexpected edge coverage on cold/moving tick {tick}")
            continue
        whole,subset = (count,total,xor),(selected,part,part_xor)
        check(0 < count <= receivers and (whole == subset if policy == 0 else 0 < selected < count),
              f"Missing full population or inactive interleave at tick {tick}: {whole}, {subset}")
        active[tick] = (receivers,whole,subset)
    return active


def reference_by_phase(active):
    phases,errors = {},[]
    for phase in range(8):
        observations = [(tick,(receivers,*whole)) for tick,(receivers,whole,_) in active.items() if tick%8 == phase]
        check(len(observations)>1, f"Missing repeated full reference at phase {phase}")
        expected = Counter(value for _,value in observations).most_common(1)[0][0]
        phases[phase] = expected
        for tick,value in observations:
            if value != expected:
                errors.append(dict(tick=tick,phase=phase,expected=expected,observed=value))
    return phases,errors


def combine(left,right):
    return left[0]+right[0], (left[1]+right[1]) & MASK, left[2]^right[2]


def compare(active,phases,expected_active):
    matched = Counter()
    tested = 0
    discrepancies = []
    for tick,(receivers,whole,subset) in active.items():
        phase = tick%8
        expected = phases[phase]
        if (receivers,*whole) != expected:
            discrepancies.append(dict(kind="population",tick=tick,expected=expected,observed=(receivers,*whole)))
        if tick+8 not in active:
            continue
        tested += 1
        other_receivers,other_whole,other_subset = active[tick+8]
        combined = combine(subset,other_subset)
        if combined != expected[1:] or subset == other_subset:
            discrepancies.append(dict(kind="complement",tick=tick,nextTick=tick+8,expected=expected[1:],
                                      selected=subset,other=other_subset,combined=combined))
        elif (receivers,*whole) == (other_receivers,*other_whole) == expected:
            matched[phase] += 1
    if bool(active) != expected_active or (expected_active and set(matched) != set(range(8))):
        discrepancies.append(dict(kind="missing-cycle",activeExpected=expected_active,
                                  matchedPhases=sorted(matched)))
    return dict(passed=not discrepancies,activeTicks=len(active),testedPairs=tested,matchedPairs=sum(matched.values()),
                phasePairs={str(k):matched[k] for k in range(8)},mismatches=discrepancies)


def runs(report):
    seeds = SEEDS[:1] if report["pilot"] else SEEDS
    captures = report["evidence"]
    expected = Counter((s,a,m) for s in seeds for a in ARMS for m in MODES)
    check(Counter((r["seed"],r["arm"],r["mode"]) for r in captures)==expected, "Missing or repeated quality arm")
    timing = report["timing"]
    check([(r["workload"],r["arm"]) for r in timing] ==
          [(w,a) for w in ("static","sweep") for a in ("fixed","edge","edge","fixed")], "Incomplete timing ABBA")
    items = [*captures,*timing]
    check(len({r["directory"] for r in items}) == len(items), "Repeated measurement directory")
    check(all(r["policy"] == ("adaptive" if r["arm"]=="edge" else "fixed") for r in items),
          "Wrong edge policy assignment")
    return items


def historical(root,backend,active):
    """Separate comparison only. Never use legacy values to accept a paired run."""
    result = dict(gating=False,available=False)
    try:
        check(backend in ("dx12","vulkan"), "Unknown historical backend")
        legacy = root.parent/("phase-"+backend)/"result.json"
        if legacy.is_file():
            data = legacy.read_bytes()
            old = json.loads(data)
            result["priorInterleave"] = dict(sha256=sha256(data).hexdigest(),status=old.get("status"),
                                              error=old.get("error"),qualified=old.get("qualified"))
        baseline = root.parent/("edge-"+backend)
        path = baseline/"result.json"
        if not path.is_file():
            return result
        data = path.read_bytes()
        doc = json.loads(data)
        check(doc["status"]=="measured" and not doc["pilot"] and doc["backend"]==backend
              and not doc.get("alternateTiles"), "Not the original full edge program")
        rows = {r["directory"]:r for r in runs(doc)}
        deltas = []
        per_run = {}
        for name,current in active.items():
            if not current:
                continue
            before = timeline(baseline,rows[name],None)
            check(current.keys() == before.keys(), "Different legacy active intervals")
            changes = [(r-before[t][0],whole[0]-before[t][1]) for t,(r,whole,_) in current.items()]
            per_run[name] = dict(comparedTicks=len(changes),changedEdgeTicks=sum(e!=0 for _,e in changes),
                                 maxAbsEdgeDelta=max(abs(e) for _,e in changes))
            deltas.extend(changes)
        result.update(available=True,baseline=baseline.name,sha256=sha256(data).hexdigest(),comparedTicks=len(deltas),
                      changedEdgeTicks=sum(e!=0 for _,e in deltas),changedReceiverTicks=sum(r!=0 for r,_ in deltas),
                      maxAbsEdgeDelta=max((abs(e) for _,e in deltas),default=0),
                      maxAbsReceiverDelta=max((abs(r) for r,_ in deltas),default=0),runs=per_run)
    except (OSError,KeyError,ValueError,TypeError,csv.Error) as exc:
        result["error"] = str(exc)
    return result


def audit(root,report,reference):
    root = Path(root).resolve(strict=True)
    result = dict(passed=False,matchedPairs=0,activeTicks=0,referencePhases={},runs={},errors=[],
                  fingerprintFields=["receivers","eligible","eligibleSum32","eligibleXor32"])
    active = {}
    try:
        items = runs(report)
        check(reference["seed"]==2603 and reference["mode"]=="both" and reference["policy"]=="adaptive" and
              "workload" not in reference and reference["directory"] not in {r["directory"] for r in items},
              "Expected an independent adaptive full-coverage reference")
        phases,drift = reference_by_phase(timeline(root,reference,0))
        result["referencePhases"] = {str(p):x for p,x in phases.items()}
        result["referenceMismatches"] = drift
        if drift:
            result["errors"].append("The full reference changed across equal jitter phases")
        for item in items:
            name = item["directory"]
            try:
                active[name] = timeline(root,item,1)
                required = item["arm"]=="edge" and ("workload" in item or item["mode"] in ("both","moved","jump"))
                row = compare(active[name],phases,required)
                result["runs"][name] = row
                result["matchedPairs"] += row["matchedPairs"]
                result["activeTicks"] += row["activeTicks"]
                if not row["passed"]:
                    result["errors"].append(name+": edge coverage mismatch")
            except (OSError,KeyError,ValueError,TypeError,csv.Error) as exc:
                result["errors"].append(f"{name}: {exc}")
                result["runs"][name] = dict(passed=False,error=str(exc))
        result["passed"] = not result["errors"] and result["matchedPairs"] > 0
    except (OSError,KeyError,ValueError,TypeError,csv.Error) as exc:
        result["errors"].append(str(exc))
    result["crossProgram"] = historical(root,report.get("backend"),active)
    return result
