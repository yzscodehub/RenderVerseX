"""Track the registered Vulkan Gorge AO history into the three-frame presentation audit."""
import argparse
from itertools import combinations
import json
from pathlib import Path
import re

import gi_ao_repeat as ao
from matrix import checked_bytes, expect, parse, require, uint
import scene_transport as scene


TAG = "RVX_AOPATH"
ZERO = "0"*64
FIRST_FULL = 898
END = 900
PLANES = ("normal", "velocity") + ao.PREVIOUS + ao.AO
LINE = re.compile(ao.linear.pairs.replay.PREFIX + TAG +
                  r" frame=([1-9][0-9]*) tick=([1-9][0-9]*) data=([0-9a-f]{512})" +
                  "".join(" "+k+r"=([0-9a-f]{64})" for k in PLANES))
GROUPS = dict(geometry=("normal", "velocity", "preparedDepth"), priorAO=ao.PREVIOUS,
              historyState=("historyEnabled",),
              spatial=("horizon", "horizontal", "vertical"), temporal=("temporalVisibility",),
              ao=ao.AO, constants=ao.FIELDS)


def record(frame, tick, constants, planes):
    require(0 < frame < 1 << 64 and 1 <= tick <= END, "Invalid AO frame or tick")
    enabled = constants["historyEnabled"]
    for name in PLANES:
        missing = name in ao.PREVIOUS and not enabled
        require((planes[name] == ZERO) == missing, f"Invalid {name} sentinel at frame {frame}")
    return dict(frame=frame, tick=tick, historyEnabled=enabled, constants=constants["sha256"],
                fields=constants["fields"], planes=planes)


def decode(log):
    """Completion callbacks can arrive out of order. No frame may be selected twice."""
    records = {}
    for line in log.decode("utf-8-sig", "replace").splitlines():
        if TAG not in line:
            continue
        match = LINE.fullmatch(line)
        require(match, "Malformed AO path packet")
        frame, tick = int(match[1]), int(match[2])
        require(frame not in records, f"Duplicate absolute AO frame {frame}")
        require(tick < FIRST_FULL, f"Unexpected compact observation for tick {tick}")
        planes = dict(zip(PLANES, match.groups()[3:], strict=True))
        records[frame] = record(frame, tick, ao.constants(match[3]), planes)
    return [records[k] for k in sorted(records)]


def tail(rows):
    result = []
    for i, row in enumerate(rows):
        expect(row, requestId=i+1, tick=FIRST_FULL+i)
        # AmbientOcclusionFeatureAdapter supplies GBuffer1 as the deferred normal field.
        planes = {k: row["ao"]["gbuffer1" if k == "normal" else k]["plane"] for k in PLANES}
        result.append(record(uint(row, "frameSequence", minimum=FIRST_FULL), row["tick"],
                             row["aoConstants"], planes))
    require(len(result) == 3, "Missing full AO observations")
    return result


def link(old, new):
    result = dict(toTick=new["tick"], toFrame=new["frame"], enabled=new["historyEnabled"],
                  observed=False, passed=None)
    if not new["historyEnabled"] or old is None:
        return result
    require(old["frame"]+1 == new["frame"], "Non-adjacent AO source")
    checks = {dst: old["planes"][src] == new["planes"][dst]
              for src, dst in zip(("preparedDepth", "temporalVisibility"), ao.PREVIOUS, strict=True)}
    return dict(result, fromTick=old["tick"], fromFrame=old["frame"], observed=True,
                checks=checks, passed=all(checks.values()))


def chain(rows):
    """Never treat an unobserved first input or a disabled read as a successful comparison."""
    links = [link(a, b) for a, b in zip(rows, rows[1:])]
    seen = [v for v in links if v["observed"]]
    matched = sum(v["passed"] for v in seen)
    return dict(frames=len(rows), firstFrame=rows[0]["frame"], lastFrame=rows[-1]["frame"],
                initial=link(None, rows[0]), disabled=[r["frame"] for r in rows if not r["historyEnabled"]],
                startReset=not rows[0]["historyEnabled"], observedLinks=len(seen), matchedLinks=matched,
                all899Observed=len(seen) == END-1, all899Matched=matched == END-1,
                failures=[v for v in seen if not v["passed"]])


def timeline(log, rows):
    full = tail(rows)
    first = full[0]["frame"] - (FIRST_FULL-1)
    compact = decode(log)
    require(all(r["frame"] < full[0]["frame"] for r in compact), "Compact records overlap the full window")
    warm = [r for r in compact if r["frame"] < first]
    path = compact[len(warm):] + full
    require(first > 0 and len(path) == END, "Incomplete 900-tick AO path")
    for tick, row in enumerate(path, 1):
        expect(row, tick=tick, frame=first+tick-1)
    info = chain(path)
    info["bridge897To898"] = link(path[896], path[897])
    info["disabledTicks"] = [r["tick"] for r in path if not r["historyEnabled"]]
    # A warmup timestamp never replaces a missing formal tick. Its last output, if
    # adjacent, may corroborate the first read independently of the formal chain.
    info["warmup"] = dict(frames=len(warm), records=[dict(frame=r["frame"], tick=r["tick"],
                           historyEnabled=r["historyEnabled"], constants=r["constants"],
                           planes=r["planes"]) for r in warm])
    if warm:
        gaps = [b["frame"] for a, b in zip(warm, warm[1:]) if b["frame"] != a["frame"]+1]
        previous = warm[-1] if warm[-1]["frame"]+1 == first else None
        bridge = link(previous, path[0])
        checks = [link(a, b) for a, b in zip(warm, warm[1:]) if a["frame"]+1 == b["frame"]]
        info["warmup"].update(gapsBefore=gaps, first=link(None, warm[0]), bridgeToFormal=bridge,
                              observedLinks=sum(v["observed"] for v in checks),
                              failures=[v for v in checks+[bridge] if v["passed"] is False])
    # ResetEffectFrameTime and RequestRenderTemporalReset start the deterministic epoch.
    # Even a byte-exact warmup read cannot substitute for a cold first tick.
    info["linksValid"] = not info["failures"] and not info["warmup"].get("failures")
    info["independentChain"] = info["startReset"] and info["linksValid"] and info["all899Matched"]
    return path, info


def profile(ticks):
    """List every affected tick as inclusive intervals, without filling gaps."""
    spans = []
    for t in ticks:
        if spans and t == spans[-1][1]+1:
            spans[-1][1] = t
        else:
            spans.append([t, t])
    return dict(count=len(ticks), first=ticks[0] if ticks else None, last=ticks[-1] if ticks else None,
                intervals=spans)


def differences(a, b):
    require(len(a) == len(b) == END, "Incomplete comparison")
    ticks = {k: [] for k in (*PLANES, *ao.FIELDS, "historyEnabled")}
    comparable_history = []
    groups = {k: [] for k in GROUPS}
    any_change, temporal_only, prior_only, breaks, carried = [], [], [], [], []
    first = {}
    for t, (x, y) in enumerate(zip(a, b, strict=True), 1):
        expect(x, tick=t)
        expect(y, tick=t)
        both = x["historyEnabled"] and y["historyEnabled"]
        if both:
            comparable_history.append(t)
        # A skipped texture is represented by a zero sentinel, not a plane digest.
        planes = [k for k in PLANES if (both or k not in ao.PREVIOUS) and x["planes"][k] != y["planes"][k]]
        fields = [k for k in ao.FIELDS if x["fields"][k] != y["fields"][k]]
        require(bool(fields) == (x["constants"] != y["constants"]), "Inconsistent AO constant digest")
        changed = set(planes + fields)
        if x["historyEnabled"] != y["historyEnabled"]:
            changed.add("historyEnabled")
        if not changed:
            continue
        any_change.append(t)
        for k in changed:
            ticks[k].append(t)
        for name, keys in GROUPS.items():
            if changed.intersection(keys):
                groups[name].append(t)
                if name not in first:
                    first[name] = dict(tick=t, frames=[x["frame"], y["frame"]], planes=planes,
                                       historyEnabled=[x["historyEnabled"], y["historyEnabled"]],
                                       constantFields=fields)
        incoming, outgoing = "previousVisibility" in changed, "temporalVisibility" in changed
        if changed == {"temporalVisibility"}:
            temporal_only.append(t)
        if changed == {"previousVisibility"}:
            prior_only.append(t)
        if incoming and outgoing:
            carried.append(t)
        if incoming and not outgoing:
            breaks.append(t)
    return dict(changed=profile(any_change), groups={k: profile(v) for k, v in groups.items()},
                firstChanges=first, fields={k: profile(v) for k, v in ticks.items()},
                comparableHistory=profile(comparable_history),
                temporalOutputAlone=profile(temporal_only), incomingVisibilityAlone=profile(prior_only),
                incomingAndOutgoingVisibility=profile(carried), incomingWithoutOutgoingVisibility=profile(breaks),
                passed=not any_change)


def read(prefix, index, ledger, host):
    data = ao.read(prefix, index, ledger, host)
    run = data[0]
    expect(run, run=f"{prefix}-r{index}-window-adaptive-observe-vulkan")
    log = scene.CAPTURES/run["run"]/(ao.capture.SHOTS["window"]+"-deferred.log")
    path, info = timeline(checked_bytes(log, run["logSha256"]), run["frames"])
    run["longHistory"] = info
    # Preserve the full early hashes. The 256-byte constants can be recovered
    # from the registered log. Their individual field digests drive comparison.
    run["compactFrames"] = [{k: v for k, v in row.items() if k != "fields"} for row in path[:897]]
    return data, path


def compare(left, right):
    (a, x), (b, y) = left, right
    # Keep the original three-frame audit intact, including its unobserved boundary.
    full = ao.compare(a, b)
    path = differences(x, y)
    histories = [state[0]["longHistory"] for state in (a, b)]
    chains = [h["independentChain"] for h in histories]
    return dict(reference=full["reference"], trial=full["trial"], path=path, terminal=full,
                linksValid=[h["linksValid"] for h in histories], independentChains=chains,
                passed=full["passed"] and path["passed"] and all(chains))


def collect(result):
    prefix, count = result["prefix"], result["count"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix) and type(count) is int and count >= 3,
            "Expected at least three independent AO runs")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    host = ao.capture.first.product(prefix, "vulkan", ledger)
    result.update(archiveSha256=host["archiveSha256"], executableSha256=host["executableSha256"])
    data = [read(prefix, i, ledger, host) for i in range(1, count+1)]
    runs = result["observations"] = [item[0][0] for item in data]
    ao.repeat.independent(runs)
    ao.validate_digests(runs)
    pairs = result["comparisons"]
    for a, b in combinations(data, 2):
        pairs.append(compare(a, b))
    frames = [f for p in pairs for f in p["terminal"]["frames"]]
    require(len(pairs) == count*(count-1)//2 and len(frames) == 3*len(pairs), "Missing terminal comparisons")
    require(ao.capture.first.product(prefix, "vulkan", ledger) == host, "Archive changed")
    histories = [r["longHistory"] for r in runs]
    changes = {}
    for k in GROUPS:
        hits = [0]*(END+1)
        for pair in pairs:
            for lo, hi in pair["path"]["groups"][k]["intervals"]:
                for t in range(lo, hi+1):
                    hits[t] += 1
        changes[k] = dict(ticks=profile([i for i, n in enumerate(hits) if n]),
                          multiplePairs=profile([i for i, n in enumerate(hits) if n > 1]),
                          changedPairTicks=sum(hits))
    result.update(pairCount=len(pairs), pairTicks=len(pairs)*END, terminalPairFrames=len(frames),
                  changes=changes, terminalFailedChecks={k: sum(not f["checks"][k] for f in frames if k in f["checks"])
                     for k in sorted({key for f in frames for key in f["checks"]})},
                  history=dict(outsideFormalWindow=count, observedLinks=sum(h["observedLinks"] for h in histories),
                               matchedLinks=sum(h["matchedLinks"] for h in histories),
                               bridges897To898=sum(h["bridge897To898"]["passed"] is True for h in histories),
                               startReset=all(h["startReset"] for h in histories),
                               all899Observed=all(h["all899Observed"] for h in histories),
                               all899Matched=all(h["all899Matched"] for h in histories),
                               linksValid=all(h["linksValid"] for h in histories),
                               valid=all(h["independentChain"] for h in histories)),
                  evidenceComplete=True, passed=all(p["passed"] for p in pairs))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--count", type=int, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.GorgeAOHistory.v1", prefix=args.prefix, count=args.count, backend="vulkan",
                  diagnosticOnly=True, visualApproval=False, performanceQualification=False,
                  observations=[], comparisons=[], evidenceComplete=False, passed=False, errors=[],
                  scope="Ticks 1-897 are GPU completions. Only enabled adjacent reads can corroborate history. "
                        "Only 898-900 have capture and presentation receipts. The terminal-only audit cannot see "
                        "897. Its bridge is checked separately against the compact path. A cold tick 1 and all "
                        "899 matched links are required for an independent chain. Incoming plane comparisons "
                        "require both reads to be enabled. Pre-roll is separate. "
                        "All intervals are inclusive. Pairs share runs. Co-occurrence does not prove causation.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except ao.capture.first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    print(result.get("history", result["errors"]))
    for pair in result["comparisons"]:
        print(pair["reference"], pair["trial"], pair["path"]["changed"], pair["terminal"]["passed"])
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
