"""Audit four independent receiver-selection outputs per registered Gorge colour request."""
import argparse
import json
from pathlib import Path
import re

import gorge_inputs as inputs
import gorge_sampling as audit
from matrix import checked_bytes, expect, parse, require, uint
import scene_transport as scene


ARMS = ("shared","both")
MARKER = "RVX_SCENE_GI_SELECTION"
QUEUE = re.compile(inputs.replay.PREFIX + MARKER + r"_QUEUE frame=[1-9][0-9]* request=[1-9][0-9]* queue=[01]")
FIELDS = ("frame","request","tick","slot","flags","seed","constants","plan","shared","gained","lost","first","target")
HASHES = ("constants","plan")
LINE = re.compile(inputs.replay.PREFIX + MARKER + "".join(
    f" {k}=(?P<{k}>{inputs.replay.SHA if k in HASHES else '[0-9]+'})" for k in FIELDS))
NONE = 0xffffffff
COLUMNS,ROWS = 2560//4,1440//4
CELLS = COLUMNS*ROWS
ORDER = tuple(k for layer in inputs.LAYERS for k in (("constants","plan") if layer=="plan" else (layer,)))


def parse_log(raw):
    entries = {}
    for number,line in enumerate(raw.decode("utf-8-sig",errors="replace").splitlines(),1):
        if MARKER not in line or QUEUE.fullmatch(line):
            continue
        match = LINE.fullmatch(line)
        require(match,f"Malformed selection evidence on line {number}")
        row = match.groupdict()
        for key in FIELDS:
            if key not in HASHES:
                row[key] = int(row[key])
                uint(row,key,bits=64 if key in ("frame","request","tick") else 32,minimum=int(key=="target"))
        pair = row["request"],row["slot"]
        require(pair not in entries,f"Duplicate selection {pair}")
        entries[pair] = row
    expected = {(r,i) for r in (1,2,3) for i in range(4)}
    require(expected == set(entries),f"Missing selections {sorted(expected-entries.keys())}, "
            f"unexpected {sorted(entries.keys()-expected)}")
    return entries


def verify_frame(frame, slots):
    primary = frame["incidentInputs"]
    origin = slots[0]
    expect(origin,plan=primary["plan"],shared=primary["shared"],gained=0,lost=0,first=NONE)
    require(len(slots) == 4 and len({s["target"] for s in slots}) == 4,"Missing or reused selection target")
    identities = {}
    checks = []
    for index,s in enumerate(slots):
        expect(s,frame=frame["frameSequence"],tick=frame["tick"]-1,request=frame["requestId"],
               slot=index,flags=primary["flags"],seed=primary["seed"])
        first,gained,lost = s["first"],s["gained"],s["lost"]
        same = s["plan"] == origin["plan"]
        # Each 4x4 mask excludes two rotating self samples. The anchor
        # may coincide with a self sample, so fourteen is an upper bound.
        require(lost <= origin["shared"] and origin["shared"]+gained <= CELLS*14 and
                s["shared"] == origin["shared"]+gained-lost, f"Inconsistent shared population in slot {index}")
        # ComparePlanMasks checks decoded bits. The byte digest can also
        # distinguish encodings such as the two half-precision signed zeros.
        require((first == NONE and gained+lost == 0) or
                (not same and first < CELLS and 0 < gained+lost <= (CELLS-first)*14),
                f"Conflicting plan hash, first cell or changed bits in slot {index}")
        stats = s["shared"],gained,lost,first
        require(identities.setdefault(s["plan"],stats) == stats,"Conflicting counts for identical selection plans")
        checks.append(dict(**s,constantsEqual=s["constants"] == origin["constants"],planEqual=same,
                           firstCellXY=None if first == NONE else [first%COLUMNS,first//COLUMNS]))
    constants = all(s["constantsEqual"] for s in checks)
    plans = all(s["planEqual"] for s in checks)
    return dict(tick=frame["tick"],effectTick=primary["tick"],frame=frame["frameSequence"],slots=checks,
                constantsEqual=constants,planEqual=plans,passed=constants and plans)


def same_frame(raw, arm, frames, seed):
    require(arm in ARMS,"Expected a sharing arm")
    inputs.bind_inputs(raw,"window",arm,frames,seed)
    entries = parse_log(raw)
    observed = []
    for frame in frames:
        try:
            observed.append(verify_frame(frame,[entries[frame["requestId"],i] for i in range(4)]))
        except (KeyError,TypeError,ValueError) as exc:
            raise ValueError(f"Logical tick {frame['tick']}: {exc}") from exc
    # The b4 block contains SamplingPhase, which is distinct on all three ticks.
    require(len({f["slots"][0]["constants"] for f in observed}) == len(audit.TICKS),
            "Repeated primary b4 across distinct sampling phases")
    return dict(frames=observed,passed=all(f["passed"] for f in observed),
                failedTicks=[f["tick"] for f in observed if not f["passed"]])


def cross_process(runs, repeats):
    pair = inputs.compare("shared","both","window",runs)
    for i,frame in enumerate(pair["frames"]):
        hashes = [repeats[arm]["frames"][i]["slots"][0]["constants"] for arm in ARMS]
        frame["checks"]["constants"] = hashes[0] == hashes[1]
        if hashes[0] != hashes[1]:
            frame["hashDifferences"]["constants"] = hashes
        layers = frame["differentLayers"] = [key for key in ORDER if not frame["checks"][key]]
        frame["firstDifference"] = next(iter(layers),None)
        frame["passed"] = not layers
    pair["failedTicks"]["constants"] = [f["tick"] for f in pair["frames"] if not f["checks"]["constants"]]
    pair["equal"] = {k:not pair["failedTicks"][k] for k in ORDER}
    first = next((f for f in pair["frames"] if not f["passed"]),None)
    pair.update(passed=first is None,firstFailedTick=first["tick"] if first else None,
                firstDifference=first["firstDifference"] if first else None)
    return pair


def collect(result):
    prefix,api = result["prefix"],result["backend"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*",prefix),"Invalid capture prefix")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    product = result["product"] = inputs.archive(prefix,api,ledger)
    seed = uint(product["fixedTime"],"deterministicSeed",bits=32,minimum=1)
    runs,repeats = result["observations"],result["sameFrame"]
    for arm in ARMS:
        run = f"{prefix}-window-{arm}-{api}"
        try:
            state = runs[arm] = audit.capture(run,api,arm,ledger,product)
            expect(state,shaderFixtureSha256=product["shaderFixtureSha256"])
            raw = checked_bytes(scene.CAPTURES/run/(audit.STEM+".log"),state["logSha256"])
            repeats[arm] = same_frame(raw,arm,state["frames"],seed)
        except (ValueError,KeyError,OSError,IndexError,TypeError,AttributeError,OverflowError) as exc:
            result["errors"].append(f"{run}: {type(exc).__name__}: {exc}")
    if result["errors"]:
        return
    result["sameFramePassed"] = all(r["passed"] for r in repeats.values())
    pair = result["crossProcess"] = cross_process(runs,repeats)
    result["crossProcessPassed"] = pair["passed"]
    expect(product,**audit.product())
    result["evidenceComplete"] = True
    result["passed"] = result["sameFramePassed"] and result["crossProcessPassed"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix",required=True)
    parser.add_argument("--backend",required=True,choices=scene.APIS)
    parser.add_argument("--output",type=Path,required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.GorgeSelectionRepeats.v1",prefix=args.prefix,backend=args.backend,
                  passed=False,evidenceComplete=False,observations={},sameFrame={},errors=[],layerOrder=ORDER,
                  scope="Ticks 898–900 only. Slot zero feeds the displayed path. Three additional selection "
                        "dispatches compare the 256-byte b4 and plan digests on distinct graph targets. Gained and "
                        "lost count receiver bits relative to slot zero. Cell coordinates start at the top left "
                        "of a 640 by 360 grid. Only primary outputs enter the cross-process comparison. "
                        "These observations cannot establish causality, timing or long-term stability.")
    with args.output.open("x",encoding="utf8") as out:
        try:
            collect(result)
        except Exception as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        finally:
            json.dump(result,out,allow_nan=False,indent=2)
            out.write("\n")
    for error in result["errors"]:
        print(error)
    for arm,report in result["sameFrame"].items():
        print(arm,"same-frame failures",report["failedTicks"])
    if "crossProcess" in result:
        print("Cross-process failures",result["crossProcess"]["failedTicks"])
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
