"""Bind same-frame Gorge irradiance replays to two registered presentation windows."""
import argparse
import json
from pathlib import Path
import re

import gorge_sampling as audit
from matrix import checked_bytes, expect, parse, require, uint
import scene_transport as scene


ARMS = ("compare","compare-shared")
MODES = ("compare","full","alpha","alpha","full")
FLAGS = (13,4,5,5,4)
PATH = ("traced","shared","rays","hits","transmission","evaluations","shadows","visible")
CANDIDATES = ("candidates","fast","ignored")
FIELDS = ("frame","request","tick","slot","flags","width","height","seed","inputs","plan","raw",
          *PATH,*CANDIDATES,"different","first")
PAIRS = {"fullRepeat":((1,4),),"alphaRepeat":((2,3),),
         "fullAlpha":((1,2),(1,3),(4,2),(4,3)),"primary":((0,1),(0,2),(0,3),(0,4))}
MARKER = "RVX_SCENE_GI_REPLAY"
PREFIX = r"\[(?:[01][0-9]|2[0-3]):[0-5][0-9]:[0-5][0-9]\] \[RENDER\] \[info\] "
SHA = r"[0-9a-f]{64}"
FORMATS = {"inputs":SHA,"plan":f"(?:{SHA}|none)","raw":SHA}
LINE = re.compile(PREFIX + MARKER + "".join(
    f" {key}=(?P<{key}>{FORMATS.get(key,'[0-9]+')})" for key in FIELDS))


def select(prefix, api, overrides):
    require(all(spec.partition("=")[0] in ARMS for spec in overrides), "Only comparison arms may be replayed")
    runs = audit.selected_runs(prefix,api,overrides)
    for arm in ARMS:
        base = f"{prefix}-window-{arm}-{api}"
        require(re.fullmatch(re.escape(base)+r"(?:-r[1-9][0-9]*)?",runs[arm]), "Rerun outside replay prefix")
    return {arm:runs[arm] for arm in ARMS}


def parse_log(raw):
    """Never drop malformed, duplicated, or out-of-window records."""
    entries = {}
    for line_number,line in enumerate(raw.decode("utf-8-sig",errors="replace").splitlines(),1):
        if MARKER not in line:
            continue
        match = LINE.fullmatch(line)
        require(match, f"Malformed replay at line {line_number}")
        record = match.groupdict()
        for key in FIELDS:
            if key not in FORMATS:
                record[key] = int(record[key])
                uint(record,key,bits=64 if key in ("frame","request","tick") else 32)
        key = record["request"],record["slot"]
        require(key not in entries, f"Duplicate replay {key}")
        entries[key] = record
    expected = {(request,slot) for request in (1,2,3) for slot in range(5)}
    require(set(entries) == expected, f"Wrong replay set. Missing {sorted(expected-entries.keys())}, "
            f"unexpected {sorted(entries.keys()-expected)}")
    return entries


def sampling_phase(tick, seed):
    # DiffuseGI.cpp SamplingPhase, including unsigned 32-bit arithmetic.
    return (tick ^ (seed * 0x9e3779b9)) & 0xffffffff


def bind_slot(record, row, reference, index, arm, seed):
    shared = arm == "compare-shared"
    mask = FLAGS[index] | (2 if shared else 0)
    # Engine::RenderAfterWorlds consumes the zero-based effect tick before
    # increment. SampleRunner captures the one-based nextLogicalTick.
    effect_tick = row["tick"]-1
    expect(record,frame=row["frameSequence"],request=row["requestId"],tick=effect_tick,slot=index,
           flags=mask,width=2560,height=1440,seed=sampling_phase(effect_tick,seed),
           inputs=reference["inputs"],plan=reference["plan"])
    require((record["plan"] != "none") == shared,"Missing or unexpected receiver plan")
    count,first = record["different"],record["first"]
    require((count == 0) == (first == 0) == (record["raw"] == reference["raw"]) and
            first + count <= scene.PIXELS+1, "Conflicting raw digest, pixel count or first mismatch")
    # InspectPlane counts traced/shared from the raw alpha encodings. One
    # changed pixel can move at most one receiver between the two classes.
    require(all(abs(record[k]-reference[k]) <= count for k in ("traced","shared")),
            "Receiver partition change exceeds raw differences")
    data = row["sceneGI"]
    if index == 0:
        gi, observed = row["diffuseGI"],data["sampling"]
        expect(record,flags=row["sceneGISamplingFlags"],traced=observed["tracedReceivers"],
               shared=observed["sharedReceivers"],rays=gi["rays"],hits=gi["hits"],
               evaluations=data["lightEvaluations"],shadows=data["shadowRays"],visible=data["shadowVisible"],
               candidates=observed["maskCandidates"],fast=observed["fastMaskCandidates"],
               ignored=observed["ignoredMaskCandidates"])
    # Feed each slot's measured work through the same segment, receiver and
    # visibility constraints as the window. The reported transmission count
    # is additionally constrained by ReadSceneCounters in DiffuseGI.cpp.
    sampling = dict(data["sampling"],flags=mask,tracedReceivers=record["traced"],sharedReceivers=record["shared"],
                    maskCandidates=record["candidates"],fastMaskCandidates=record["fast"],
                    ignoredMaskCandidates=record["ignored"])
    stats = dict(data,sampling=sampling,lightEvaluations=record["evaluations"],shadowRays=record["shadows"],
                 shadowVisible=record["visible"])
    gi = dict(row["diffuseGI"],rays=record["rays"],hits=record["hits"])
    audit.temporal.validate_scene_counters(stats,gi,record["frame"],"diffuse",1,sampling_flags=mask)
    require(record["transmission"] + record["evaluations"] <= record["hits"],"Impossible transmission count")
    return dict(record,mode=MODES[index],firstXY=[(first-1)%2560,(first-1)//2560] if count else None)


def compare_slots(a,b):
    # Fast evaluations are intentionally disabled in Full. Always publish
    # their signed difference, but compare it only for like strategies.
    comparable = (a["flags"] & 1) == (b["flags"] & 1)
    path = {k:b[k]-a[k] for k in PATH}
    counts = {k:b[k]-a[k] for k in CANDIDATES}
    return dict(left=a["slot"],right=b["slot"],rawEqual=a["raw"] == b["raw"],
                pathEqual=not any(path.values()),pathDelta=path,candidateDelta=counts,
                fastComparable=comparable,candidatesEqual=not counts["candidates"] and not counts["ignored"]
                and (not comparable or not counts["fast"]))


def verify_frame(entries, row, arm, seed):
    request = row["requestId"]
    slots = []
    for i in range(5):
        try:
            slots.append(bind_slot(entries[request,i],row,entries[request,0],i,arm,seed))
        except (ValueError,KeyError,TypeError) as exc:
            raise ValueError(f"Tick {row['tick']} request {request} slot {i}: {exc}") from exc
    by_digest = {}
    for slot in slots:
        differences = slot["different"],slot["first"],slot["traced"],slot["shared"]
        require(by_digest.setdefault(slot["raw"],differences) == differences,
                "Identical raw images have inconsistent differences from the primary")
    groups = {}
    for key,pairs in PAIRS.items():
        checks = [compare_slots(slots[i],slots[j]) for i,j in pairs]
        groups[key] = dict(pairs=checks,**{field:all(c[field] for c in checks)
                                         for field in ("rawEqual","pathEqual","candidatesEqual")})
    checks = {field:all(group[field] for group in groups.values())
              for field in ("rawEqual","pathEqual","candidatesEqual")}
    checks["coverage"] = all(slot["traced"] and (slot["shared"] or not slot["flags"] & 2) and
                             slot["visible"] and slot["candidates"] and (slot["fast"] or not slot["flags"] & 1)
                             for slot in slots)
    return dict(tick=row["tick"],effectTick=slots[0]["tick"],request=request,frame=row["frameSequence"],
                displaySha256=row["imageSha256"],
                slots=slots,comparisons=groups,checks=checks,passed=all(checks.values()))


def verify_window(raw, rows, arm, seed):
    require(arm in ARMS,"Unknown replay arm")
    audit.validate_frames(rows,arm)
    entries = parse_log(raw)
    frames = [verify_frame(entries,row,arm,seed) for row in rows]
    # The input prefix includes the sampling seed. Shared plans also encode
    # the low ten seed bits. No two of these three ticks can share either.
    for key in (("inputs","plan") if arm == "compare-shared" else ("inputs",)):
        seen = {}
        for frame in frames:
            value = frame["slots"][0][key]
            tick = frame["tick"]
            prior = seen.setdefault(value,tick)
            require(prior == tick, f"Repeated {key} digest at logical ticks {prior} and {tick}: {value}")
    return dict(frames=frames,passed=all(f["passed"] for f in frames),
                failedTicks={key:[f["tick"] for f in frames if not f["checks"][key]]
                             for key in ("rawEqual","pathEqual","candidatesEqual","coverage")})


def pair_inputs(replays):
    # The 112-byte input block precedes the flags at byte 180. The density
    # choice must therefore leave this digest unchanged at a given tick.
    frames = []
    for tick,full,shared in zip(audit.TICKS,replays["compare"]["frames"],
                                replays["compare-shared"]["frames"],strict=True):
        for frame in (full,shared):
            expect(frame,tick=tick,effectTick=tick-1)
        a,b = full["slots"][0]["inputs"],shared["slots"][0]["inputs"]
        frames.append(dict(tick=tick,effectTick=tick-1,fullInputs=a,sharedInputs=b,passed=a == b))
    failed = [f["tick"] for f in frames if not f["passed"]]
    return dict(frames=frames,failedTicks=failed,passed=not failed)


def collect(result):
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    product = result["product"] = audit.product()
    seed = uint(product["fixedTime"],"deterministicSeed",bits=32,minimum=1)
    runs,replays = result["observations"],result["replays"]
    for arm,run in result["selection"].items():
        try:
            state = runs[arm] = audit.capture(run,result["backend"],arm,ledger,product)
            raw = checked_bytes(scene.CAPTURES/run/(audit.STEM+".log"),state["logSha256"])
            replays[arm] = verify_window(raw,state["frames"],arm,seed)
        except (ValueError,KeyError,OSError,TypeError,IndexError,AttributeError,OverflowError) as exc:
            result["errors"].append(f"{run}: {type(exc).__name__}: {exc}")
    if set(replays) == set(ARMS):
        result["inputPairing"] = pair_inputs(replays)
    if set(runs) == set(ARMS):
        # This comparison is only for the original two presented passes.
        # Replay dispatches do not produce independent displayed images.
        result["display"] = audit.compare(*ARMS,runs)
    require(product == audit.product(),"Product changed during audit")
    if result["errors"]:
        return
    require(set(replays) == set(ARMS),"Incomplete replay evidence")
    result["evidenceComplete"] = True
    result["rawEqual"] = all(not r["failedTicks"]["rawEqual"] for r in replays.values())
    result["pathEqual"] = all(not r["failedTicks"]["pathEqual"] for r in replays.values())
    result["candidatesEqual"] = all(not r["failedTicks"]["candidatesEqual"] for r in replays.values())
    result["replayPassed"] = all(r["passed"] for r in replays.values())
    result["displayPassed"] = result["display"]["passed"]
    result["passed"] = result["inputPairing"]["passed"] and result["replayPassed"] and result["displayPassed"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix",required=True)
    parser.add_argument("--backend",required=True,choices=scene.APIS)
    parser.add_argument("--run",action="append",default=[],metavar="ARM=RUN_ID")
    parser.add_argument("--output",type=Path,required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.GorgeIncidentReplay.v1",backend=args.backend,prefix=args.prefix,
                  evidenceComplete=False,passed=False,visualApproval=False,performanceQualification=False,
                  observations={},replays={},errors=[],displayLimits=audit.LIMITS,
                  scope="Logical ticks 898–900 use effect ticks 897–899. Each registered log binds a primary "
                        "and four same-frame raw RGBA16F "
                        "digests with pixel differences relative to slot zero. Only the primary was displayed. "
                        "Deltas are right minus left. Equality of measured path counters cannot prove per-ray "
                        "identity. AnyHit counts can depend on traversal. Full disables fast evaluation, so fast "
                        "counts are compared only when both slots have the same opacity policy. The shared and "
                        "full-density displayed windows retain their separate optical criteria. This audit does "
                        "not establish attachment equality, timing, root cause or production qualification.")
    with args.output.open("x",encoding="utf8") as out:
        try:
            result["selection"] = select(args.prefix,args.backend,args.run)
            collect(result)
        except Exception as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        finally:
            json.dump(result,out,allow_nan=False,indent=2)
            out.write("\n")
    for error in result["errors"]:
        print(error)
    for arm,run in result["replays"].items():
        print(arm,run["failedTicks"])
    if "inputPairing" in result:
        print("Unmatched density inputs",result["inputPairing"]["failedTicks"])
    print("Evidence complete",result["evidenceComplete"],"passed",result["passed"])
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
