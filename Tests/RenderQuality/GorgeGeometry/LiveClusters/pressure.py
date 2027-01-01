"""Replay admission limits against recorded, already-validated view requests.

This counterfactual holds each request's issue and completion frames fixed.
It estimates traffic and retained draw reductions, never frame time.
"""
import argparse
from collections import Counter
import csv
import json
from pathlib import Path
import re

from audit_pages import HOME, INPUT, ROOT, audit, digest, require, save

LIMITS = (4,8,12,16,24,32,38)
SLOTS = 12
ORIGINAL_REPORT = "2def6fe58f680609a7e821a5d253efb9cfc19338919df47a08f96e61d034362b"


def uncapped(doc, pin):
    # The first study predates the budget field. Its immutable report still
    # identifies its uncapped host, driver, complete requests and uploads.
    require(("pageBudget" not in doc and pin==ORIGINAL_REPORT) or
            (doc.get("pageBudget")==38 and all(r["upload"].get("pageBudget")==38 for r in doc["runs"]
                                               if r["arm"]=="stream")), "Expected uncapped page candidates")


def choose(candidates, limit):
    # There are at most nine visible instances. Exhaust all subsets, sharing
    # physical pages. Tie-break by page count, upload bytes and node IDs.
    require(0<limit<=38 and len(candidates)<=9,"Unbounded selection")
    best, selection = (0,0,0,()), ((),set(),0)
    for mask in range(1,1<<len(candidates)):
        ids, pages = [],set()
        saved = size = 0
        for bit,(node,demand,benefit,cost) in enumerate(candidates):
            if (mask>>bit)&1:
                ids.append(node)
                pages.update(demand)
                saved += benefit
                size += cost
        key = (-saved,len(pages),size,tuple(sorted(ids)))
        if len(pages)<=limit and key<best:
            best = key
            selection = (key[-1],pages,size)
    return selection


def request_sets(requests,leaf_pages):
    plans = []
    for r in requests:
        require(r["status"] in ("ready","stale","stopped") and not r["failed"],"Invalid source transaction")
        candidates = []
        if r["status"]=="ready":
            for region in r["ranges"]:
                mask = int.from_bytes(bytes.fromhex(region["omissions"]),"little")
                require(mask.bit_length()<=len(leaf_pages),"Out-of-bounds leaf")
                kept = [page for i,page in enumerate(leaf_pages) if not (mask>>i)&1]
                require(0 < 3*128*len(kept)==region["indexCount"]<460416,"Invalid original range")
                candidates.append((region["node"],set(kept),mask.bit_count()*128,region["indexCount"]*4))
            full = choose(candidates,38)
            require(len(full[0])==len(candidates) and sorted(full[1])==r["demand"] and full[2]==r["bytes"],
                    "Incomplete physical page set")
        plans.append((r,candidates))
    return plans


def touch(lru, demand, slots):
    hits = sorted(demand & lru.keys())
    reads = sorted(demand-lru.keys())
    for page in hits:
        lru[page] = lru.pop(page)
    for page in reads:
        if len(lru)==slots:
            del lru[next(iter(lru))]
        lru[page]=True
    return reads,hits


def estimate(plans, slots, limit, measured, sizes, benefit):
    lru = {}
    totals = Counter()
    for r,candidates in plans:
        if r["status"]=="ready":
            nodes,demand,size = choose(candidates,limit)
        else:
            # We have no publication masks for late or stopped requests.
            # Charge their actual demand equally to every counterfactual.
            nodes,demand,size = (),set(r["demand"]),0
        reads,hits = touch(lru,demand,slots)
        if limit == 38 and slots == SLOTS:
            require(reads==r["reads"] and hits==r["hits"],"Cache replay did not reproduce native requests")
        if r["issueFrame"] in measured:
            totals.update(requests=1,overCapacity=int(len(demand)>slots),
                          readLowerBound=max(0,len(demand)-slots),pageReads=len(reads),pageHits=len(hits),
                          readBytes=sum(sizes[p] for p in reads),untouched=int(r["status"]!="ready"))
        if r["settledFrame"] in measured:
            totals.update(uploadedBytes=size)
        totals.update(savedMainTriangles=sum(benefit[r["generation"],node] for node in nodes))
    return dict(slots=slots,limit=limit,**totals)


def trial(root,item,info):
    folder = root/item["tag"]
    require(folder.resolve(strict=True)==folder and
            all(digest(folder/k)==h for k,h in item["files"].items()),"Live artifacts changed")
    report = json.loads((folder/"live.json").read_bytes())
    require(report==item["upload"] and report["valid"] and report["mode"]=="stream" and
            report["directorySha256"]==info["directorySha256"],"Unbound stream")
    first,last = item["sequences"]
    require(last-first+1==2049,"Incomplete measurement window")
    measured = range(first,last+1)
    benefit = Counter()
    with (folder/"draws.csv").open("r",encoding="ascii",newline="") as source:
        for row in csv.DictReader(source):
            if int(row["frame"]) in measured and row["decision"]=="selected":
                benefit[int(row["page"]),int(row["node"])] += (int(row["inputCount"])-int(row["submittedCount"]))//3
    pages = info["wallPageDetails"]
    mapping = [p["page"] for p in pages for _ in range(p["clusterCount"])]
    sizes = {p["page"]:p["byteCount"] for p in pages}
    require(len(mapping)==1199 and len(sizes)==38,"Not the 211 page layout")
    plans = request_sets(report["requests"],mapping)
    limits = [estimate(plans,SLOTS,n,measured,sizes,benefit) for n in LIMITS]
    capacities = [estimate(plans,n,38,measured,sizes,benefit) for n in LIMITS]
    require(all(limits[-1][k]==item["measuredStream"][k] for k in
                ("requests","pageReads","pageHits","readBytes","uploadedBytes","savedMainTriangles")),
            "Unlimited replay disagrees with measurements")
    return dict(tag=item["tag"],admission=limits,caches=capacities)


def main(tag,timing):
    require(Path.cwd().resolve()==ROOT and HOME.resolve()==HOME and tag!=timing and
            all(re.fullmatch("[a-z][a-z0-9-]{0,36}",s) for s in (tag,timing)), "Expected local inputs")
    root = HOME/timing
    path = root/"result.json"
    pin = digest(path)
    doc = json.loads(path.read_bytes())
    uncapped(doc,pin)
    require(doc["passed"] and doc["kind"]=="timing" and doc["schema"]=="RVX.Gorge.LiveComparison.v1" and
            [r["arm"] for r in doc["runs"]]==["source","stream","stream","source"] and
            re.fullmatch("[a-z][a-z0-9-]{0,36}",doc["archive"]), "Missing measured stream")
    archive = audit(INPUT/doc["archive"]/"geometry.rvpages",128)
    rows = [trial(root,item,archive) for item in doc["runs"] if item["arm"]=="stream"]
    require(digest(path)==pin,"Changed measurement")
    out = HOME/tag
    out.mkdir()
    save(out/"result.json",dict(schema="RVX.Gorge.Pressure.v1",timing=timing,sha256=pin,driver=digest(Path(__file__)),
                                passed=True,rows=rows,scope="Fixed measured availability and candidate set; no FPS inference"))
    for row in rows:
        print(row["tag"],[(s["limit"],s["pageReads"],s["uploadedBytes"],s["savedMainTriangles"])
                          for s in row["admission"]])


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--timing",required=True)
    main(**vars(parser.parse_args()))
