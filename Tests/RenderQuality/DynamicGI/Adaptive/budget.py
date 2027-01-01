"""Private shader edits and independent replay of dual-Present state transitions."""
from collections import Counter
import csv

COLUMNS = "frame tick seed adaptive environment point motion before n after ns".split()
RAY = "RayTracing/RayTracedDiffuseGI.hlsl"
TAA = "PostProcess/TAA.hlsl"
LAYER = "RayTracing/LayeredDiffuseGI.hlsl"


def check(ok, reason):
    if not ok:
        raise ValueError(reason)


def replace(source, old, new):
    check(source.count(old) == 1, "Shader anchor changed: "+old)
    return source.replace(old, new)


def shader(name, source):
    if name == RAY:
        return replace(source, "uint sequenceIndex=GIExtentSamplesSeed.w*GIExtentSamplesSeed.z+sampleIndex;",
                       """// Select a prefix of a pixel-scrambled, no-replacement permutation.
        // A fixed low-bit lane would lock the first Sobol dimension to one quadrant.
        const uint block = GIExtentSamplesSeed.w;
        const uint scramble = RVX_GISequenceHash(seed ^ RVX_GISequenceHash(block ^ 0xbad03b85u));
        const uint lane = GIExtentSamplesSeed.z == 4u ? sampleIndex :
            ((sampleIndex * (1u + 2u * ((scramble >> 2u) & 1u)) + (scramble & 3u)) & 3u);
        const uint sequenceIndex = block * 4u + lane;""")
    check(name == TAA, "Unexpected shader")
    source = replace(source, "float stochasticCount = 1.0;", """// A rejected or unavailable history starts at this frame's sample mass.
    float stochasticCount = max(1.0, ResolvePolicy.z);""")
    return replace(source, """stochasticCount = accepted ? min(historySample.a + 1.0, movingGI ? 8.0 : 256.0) : 1.0;
            historyWeight = 1.0 - 1.0 / stochasticCount;""",
                   """const float n = ResolvePolicy.z;
            const float oldMass = accepted ? min(historySample.a, (movingGI ? 8.0 : 1024.0) - n) : 0.0;
            stochasticCount = oldMass + n;
            historyWeight = oldMass / stochasticCount;""")


def validate(rows, adaptive):
    check(rows, "Empty dual-Present log")
    prev = None
    for r in rows:
        check(r.keys() == set(COLUMNS) and all(type(v) is int and v >= 0 for v in r.values()) and
              r["frame"] > 0 and r["seed"] < 2**32 and r["adaptive"] == int(adaptive) and
              all(r[k] <= 1 for k in ("point", "environment", "motion")), "Invalid Present record")
        if prev:
            check(r["frame"] > prev["frame"] and r["ns"] > prev["ns"], "Repeated or unordered Present")
        if r["motion"]:
            check(not r["point"], "Moving light incorrectly reused its prior history")
        if r["point"]:
            check(r["environment"], "Point-only history reuse in paired experiment")
        if r["point"] or r["environment"]:
            check(prev and r["frame"] == prev["frame"]+1, "History sampled across a missing Present")
        static = r["environment"] and r["point"] and not r["motion"]
        before = prev["after"] if static and r["seed"] == prev["seed"] and r["tick"] > prev["tick"] else 0
        n = 1 if adaptive and before >= 256 else 4
        check((r["before"], r["n"], r["after"]) == (before, n, min(1024, before+n)),
              "Wrong budget or uncommitted confidence")
        prev = r


def epoch(directory, final_frame, count, seed, adaptive, moves):
    with (directory/"present.csv").open("r", encoding="ascii", newline="") as f:
        rows = [dict(zip(COLUMNS, map(int, fields), strict=True)) for fields in csv.reader(f)]
    validate(rows, adaptive)
    by_frame = {r["frame"]: r for r in rows}
    selected = [by_frame[seq] for seq in range(final_frame-count+1, final_frame+1)]
    first = selected[0]
    check(first["tick"] == 0 and first["before"] == 0 and not first["point"] and not first["environment"] and
          all(r["seed"] == seed for r in selected),
          "Unbound deterministic epoch or history carried in from readiness")
    check(all(b["tick"] == a["tick"]+1 for a, b in zip(selected, selected[1:])),
          "Missing deterministic simulation tick")
    blocks = {(r["tick"] ^ (seed*0x9e3779b9)) & 0x3fffffff for r in selected}
    check(len(blocks) == count, "Overlapping sequence blocks")
    observed = [i+1 for i,r in enumerate(selected) if r["motion"]]
    check(observed == list(moves), f"Unexpected light changes: {observed}")
    check(all(r["environment"] and r["point"] == (not r["motion"]) for r in selected[1:]),
          "Unexpected paired history rejection or reuse")
    return selected, dict(first=selected[0]["frame"], last=final_frame, firstTick=selected[0]["tick"],
                          lastTick=selected[-1]["tick"], moves=observed, finalSamples=selected[-1]["n"],
                          sampleHistogram=dict(Counter(r["n"] for r in selected)),
                          samplesPerPixel=sum(r["n"] for r in selected))
