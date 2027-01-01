"""Audit complementary 8x8 tile schedules over the complete eight-phase jitter cycle."""
import csv
from hashlib import sha256
import json


def check(ok,message):
    if not ok:
        raise ValueError(message)


def count_pairs(reference, candidate):
    # The native reference shades every edge. Each pair of equal-jitter
    # frames must select complementary subsets of those same receivers.
    check(set(reference)==set(candidate),"Different edge ticks")
    pairs = 0
    count = 0
    for tick,(n,pixels,extras) in candidate.items():
        full = reference[tick]
        check((n,pixels)==full[:2],"Receiver population or policy changed")
        if n==4:
            check(full[2]==extras==0,"Cold-start or motion budget changed")
            continue
        check(n==1 and 0<extras<full[2]<=pixels,"No edge subset was observed")
        count += 1
        if tick+8 in candidate and candidate[tick+8][0]==1:
            check(reference[tick+8]==full and candidate[tick+8][1]==pixels and
                  extras+candidate[tick+8][2]==full[2],"Edge samples do not complement at equal jitter")
            pairs += 1
    check(count==0 or pairs>0,"No matched jitter phases in stable interval")
    return dict(activeTicks=count,matchedPairs=pairs)


def timeline(root, row):
    path = root/row["directory"]
    for name in ("edge.csv","present.csv"):
        check(sha256((path/name).read_bytes()).hexdigest()==row["files"][name],"Changed phase ledger")
    with (path/"present.csv").open(encoding="ascii",newline="") as f:
        epoch = [list(map(int,t)) for t in csv.reader(f)]
    length = 240 if "workload" in row else 120
    frames = {t[0]:t[1] for t in epoch[-length:]}
    check(list(frames.values())==list(range(length)),"Not a deterministic edge sequence")
    entries = {}
    with (path/"edge.csv").open(encoding="ascii",newline="") as f:
        for record in csv.reader(f):
            frame,n,pixels,extras,*_ = map(int,record)
            if frame in frames:
                tick = frames[frame]
                check(tick not in entries,"Duplicated phase sample")
                entries[tick] = n,pixels,extras
    check(len(entries)==length,"Incomplete coverage proof")
    return entries


def audit(root, report):
    baseline = root.parent/("edge-"+report["backend"])
    original = (baseline/"result.json").read_bytes()
    data = json.loads(original)
    check(report["host"]==data["host"] and data["status"]=="measured" and not data["pilot"] and
          data["backend"]==report["backend"] and not data.get("alternateTiles"),
          "Missing fixed edge schedule")
    def index(doc):
        return {item["directory"]:item for item in (*doc["evidence"],*doc["timing"])
                if item.get("policy")=="adaptive"}
    before,after = index(data),index(report)
    check(len(before)==24 and len(after)==(9 if report["pilot"] else 24),"Missing edge-arm captures")
    tests = {}
    for name,row in after.items():
        tests[name] = count_pairs(timeline(baseline,before[name]), timeline(root,row))
    pairs = sum(v["matchedPairs"] for v in tests.values())
    check(pairs>0,"No edge phase pairs")
    return dict(baseline=baseline.name,sha256=sha256(original).hexdigest(),matchedPairs=pairs,tests=tests)
