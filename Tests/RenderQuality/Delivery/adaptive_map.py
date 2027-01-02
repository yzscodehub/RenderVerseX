"""Decode observed adaptive GI decisions independently of the aggregate GPU counters."""
import re

import numpy as np

import gorge_retrace as replay
import gorge_sampling as sampling
from matrix import checksum, digest, expect, require, uint


WIDTH, HEIGHT = 2560, 1440
TILES = WIDTH * HEIGHT // 64
BLOCK = 64
MARKER = "RVX_GI_ADAPTIVE_"
IDENTITY = r" frame=(?P<frame>[0-9]+) request=(?P<request>[0-9]+)"
TILE_LINE = re.compile(replay.PREFIX + MARKER + "TILES" + IDENTITY +
                       r" first=(?P<first>[0-9]+) data=(?P<data>[0-9a-f]{4096})")
RESULT_LINE = re.compile(replay.PREFIX + MARKER + "RESULT" + IDENTITY +
                         r" tick=(?P<tick>[0-9]+) seed=(?P<seed>[0-9]+) mode=(?P<mode>observe|reuse)"
                         r" previous=(?P<previous>[0-9]+) raw=(?P<raw>[a-f0-9]{64})"
                         r" plan=(?P<plan>[a-f0-9]{64}) map=(?P<map>[a-f0-9]{64})")
# Fixed, half-open pixel rectangles in the native Hero views. Do not use
# these coordinates on a different view or infer material from the name.
HERO = {
    "rainfall-gorge": {"branches": (32,96,512,704), "ferns": (32,744,624,1128), "shore": (1000,696,1664,1208)},
    "authored-living-room": {"window": (1032,384,1152,992), "plants": (232,776,592,1192), "glass": (1320,680,1472,896)},
    "roadside-station": {"grazing": (2122,824,2250,952), "antenna": (1272,416,1336,816), "tools": (800,264,1232,456)},
    "bistro-showcase": {"railing": (968,8,1472,232), "foliage": (904,248,1504,456), "tables": (440,768,800,1024)},
}
POPCOUNT = np.array([n.bit_count() for n in range(256)], dtype=np.uint8)


def mix(v):
    v = np.array(v, dtype=np.uint32)
    v ^= v >> 16
    v *= np.uint32(0x7feb352d)
    v ^= v >> 15
    v *= np.uint32(0x846ca68b)
    return v ^ (v >> 16)


def tile_tag(words, seed):
    info = words[:,2] & 0xfffff
    ids = np.arange(len(words), dtype=np.uint32)
    h = mix(ids ^ seed) ^ mix(WIDTH ^ (HEIGHT << 16))
    for value in (words[:,0],words[:,1],info):
        h = mix(h ^ value)
    return np.uint32(0x80000000) | (mix(h ^ words[:,3]) & 0x7ff00000)


def groups(words):
    q = np.arange(16, dtype=np.uint32)
    reason = (words[:,4 + (q >> 3)] >> (4*(q & 7))) & 15
    decision = (words[:,6,None] >> (2*q)) & 3
    masked = (words[:,7,None] >> q) & 1
    diagonal = (words[:,7,None] >> (16 + q)) & 1
    return reason, decision, masked, diagonal


def validate(words, seed, row):
    require(words.shape == (TILES, 8) and words.dtype == np.uint32, "Wrong adaptive readback extent")
    a = row["sceneGI"]["sampling"]["adaptive"]
    g = row["sceneGI"]["sampling"]["gather"]
    active = (words[:,2] >> 6) & 127
    anchor = words[:,2] & 63
    receivers = (words[:,2] >> 13) & 127
    mask = words[:,:2].copy()
    count = POPCOUNT[mask.view(np.uint8)].sum(axis=1)
    tile_ids = np.arange(TILES, dtype=np.uint32)
    at = (mask[tile_ids, anchor >> 5] >> (anchor & 31)) & 1
    require(np.array_equal(words[:,2] & 0xfff00000, tile_tag(words, seed)), "Corrupt original tile tag")
    require(np.all((active + count == receivers) & (receivers <= 64)), "Unbalanced original receiver mask")
    require(np.all(np.where(active != 0, (active >= 4) & (words[:,3] != 0xffffffff) & (words[:,3] > 0) & (at == 0),
                            (words[:,3] == 0xffffffff) & (anchor == 0))), "Invalid probe anchor or material")
    probes = int(np.count_nonzero(active))
    fallback = int(count.sum())
    expect(g, width=WIDTH, height=HEIGHT, activeProbes=probes, plannedProbes=probes, probeDirections=4*probes,
           plannedReceivers=int(receivers.sum()), gatheredReceivers=int(active.sum()), fallbackReceivers=fallback,
           plannedFallback=fallback, resolvedFallback=fallback)
    reason, decision, masked, diagonal = groups(words)
    q = np.arange(16, dtype=np.uint32)
    offset = ((q >> 2) << 4) | ((q & 3) << 1)
    full = ((mask[:,offset >> 5] >> (offset & 31)) & 0x303) == 0x303
    require(np.array_equal(full,reason != 0) and np.all(reason <= 6), "Class outside a complete fallback quad")
    candidate = reason >= 5
    require(np.array_equal(candidate,decision != 0) and not np.any(((~full) | (reason == 2)) & (masked != 0)) and
            np.array_equal(candidate & (masked != 0),reason == 6), "Invalid decision or masked classification")
    keys = tile_ids[:,None] * 16 + q
    salt = mix(keys ^ (((seed >> 6)*0x9e3779b9) & 0xffffffff))
    require(np.array_equal(diagonal, candidate & ((salt ^ seed ^ (seed >> 3)) & 1).astype(bool)),
            "Wrong phase, donor diagonal or non-candidate writer")
    classes = np.bincount(reason.ravel(), minlength=7).tolist()
    outcomes = np.bincount(decision.ravel(), minlength=4).tolist()
    safe_masked = int(np.count_nonzero((decision == 3) & (masked == 1)))
    shared = outcomes[3] if a["mode"] == "reuse" else 0
    expect(a, fullQuads=sum(classes[1:]), surfaceRejected=classes[1], materialRejected=classes[2],
           motionRejected=classes[3], historyRejected=classes[4], plannedQuads=sum(classes[5:]),
           plannedMasked=classes[6], testedQuads=sum(outcomes[1:]), contactRejected=outcomes[1],
           varianceRejected=outcomes[2], safeQuads=outcomes[3], safeMasked=safe_masked,
           sharedQuads=shared, physicalFallback=fallback-2*shared, failures=0)
    require(a["sourceFrame"] or not a["plannedQuads"], "Sharing without a previous guide")
    return dict(maskedFull=int(masked.sum()), scheduledPerTile=np.bincount(
        candidate.sum(axis=1).astype(np.int32),minlength=17).tolist(),
        originalFallbackPerTile=np.bincount(count.astype(np.int32),minlength=65).tolist(),
        possibleOmissions=2*outcomes[3], actualOmissions=2*shared,
        exercised=bool(a["sourceFrame"] and outcomes[3] and probes and (a["mode"] == "observe" or shared)))


def bind(raw, rows, mode, seed):
    """Pin each block to the log order, not to a re-sorted frame index."""
    require(mode in ("observe","reuse") and 1 <= len(rows) <= 32, "Invalid adaptive window")
    images, data = [], bytearray()
    for number, line in enumerate(raw.decode("utf8","replace").splitlines(), 1):
        if MARKER not in line:
            require(not any(marker in line for marker in ("RVX_GI_SURFACE_RESULT", "RVX_GI_RADIANCE_RESULT",
                                                          "RVX_GI_GATHER_REJECTIONS")), "Mixed GI observations")
            continue
        require(len(images) < len(rows), "Unexpected extra adaptive request")
        row = rows[len(images)]
        block = len(data) < TILES*32
        match = (TILE_LINE if block else RESULT_LINE).fullmatch(line)
        require(match, f"Invalid or misplaced adaptive record, log line {number}")
        item = match.groupdict()
        for key in ("frame","request","first","tick","seed","previous"):
            if key in item:
                item[key] = int(item[key])
                uint(item,key,bits=32 if key in ("seed","first") else 64)
        request = len(images)+1
        expect(item, frame=row["frameSequence"],request=request)
        expect(row, requestId=request,sceneGIAdaptiveMode=mode)
        if block:
            require(item["first"] == len(data)//32, "Missing, reordered or repeated tile block")
            data.extend(bytes.fromhex(item["data"]))
            continue
        tick = row["tick"]-1
        a = row["sceneGI"]["sampling"]["adaptive"]
        expect(a, mode=mode)
        require(a["sourceFrame"] == 0 or a["sourceFrame"] + 1 == item["frame"], "Non-adjacent guide")
        expect(item, tick=tick, seed=replay.sampling_phase(tick,seed), mode=mode, previous=a["sourceFrame"])
        words = np.frombuffer(bytes(data), dtype="<u4").reshape(TILES,8)
        checksum(item["raw"], "adaptive irradiance")
        expect(item, plan=digest(words[:,:4].tobytes()), map=digest(bytes(data)))
        row["adaptiveResult"] = dict(item, **validate(words, item["seed"],row))
        images.append(words)
        data.clear()
    require(len(images) == len(rows) and not data, "Incomplete adaptive map")
    return images


def raster(groups4):
    # Tile order, quad order => half-size raster.
    return groups4.reshape(HEIGHT//8,WIDTH//8,4,4).transpose(0,2,1,3).reshape(HEIGHT//2,WIDTH//2)


def expand(mask):
    return mask.repeat(2,axis=0).repeat(2,axis=1)


def outlines(rgb):
    y = (rgb.astype(np.int32) @ np.array([54,183,19],np.int32)) >> 8
    edge = np.zeros_like(y,dtype=bool)
    vertical = np.abs(np.diff(y,axis=0)) >= 12
    horizontal = np.abs(np.diff(y,axis=1)) >= 12
    edge[1:] |= vertical
    edge[:-1] |= vertical
    edge[:,1:] |= horizontal
    edge[:,:-1] |= horizontal
    for i in range(2):
        grown = edge.copy()
        grown[1:] |= edge[:-1]
        grown[:-1] |= edge[1:]
        grown[:,1:] |= edge[:,:-1]
        grown[:,:-1] |= edge[:,1:]
        edge = grown
    return edge


def regions(words, reference_rgb, candidate_rgb, scene, hero):
    """Only called for Reuse. Region masks are screen-space coordinates, not object labels."""
    require(reference_rgb.shape == candidate_rgb.shape == (HEIGHT,WIDTH,3) and
            candidate_rgb.dtype == reference_rgb.dtype == np.uint8, "Expected native RGB8 images")
    reason, decision, masked, diagonal = map(raster,groups(words))
    safe = decision == 3
    skipped = np.zeros((HEIGHT,WIDTH),bool)
    skipped[::2,::2] = skipped[1::2,1::2] = safe & (diagonal == 1)
    skipped[::2,1::2] = skipped[1::2,::2] = safe & (diagonal == 0)
    require(np.count_nonzero(skipped) == 2*np.count_nonzero(safe), "Invalid donor partition")
    edge = outlines(reference_rgb)
    delta = candidate_rgb.astype(np.int16) - reference_rgb
    magnitudes = np.abs(delta)
    peak = magnitudes.max(axis=2)
    items = {}

    def score(key, region):
        values = peak[region]
        n = values.size
        if not n:
            items[key] = dict(pixels=0, passed=None)
            return
        p95,p99 = np.percentile(values,[95,99])
        d = delta[region].reshape(-1,3)
        measure = dict(mae=float(np.abs(d).mean()),maxBias=float(np.max(np.abs(d.mean(axis=0)))),
                       p95=float(p95),p99=float(p99),largeFraction=float(np.mean(values>32)))
        items[key] = dict(pixels=int(n), values=measure, maximum=int(values.max()),
                          differentPixels=int(np.count_nonzero(values)),
                          passed=all(value <= sampling.LIMITS[k] for k,value in measure.items()))

    score("edge",edge)
    score("omitted",skipped)
    score("edgeOmitted",edge & skipped)
    score("donors",expand(safe) & ~skipped)
    score("maskedOmitted",expand(masked != 0) & skipped)
    score("maskedFull",expand(masked != 0))
    for code, key in enumerate(("surface", "material", "motion", "history"),1):
        score(key+"Rejected",expand(reason == code))
    score("contactRejected",expand(decision == 1))
    score("varianceRejected",expand(decision == 2))
    if hero:
        for name,(x0,y0,x1,y1) in HERO[scene].items():
            score("hero."+name,np.s_[y0:y1,x0:x1])
    return dict(passed=bool(items["omitted"]["pixels"]) and all(v["passed"] is not False for v in items.values()),
                groups=items, scope="Empty subsets are unobserved. Motion and history failures are conservative "
                "guards, not ground-truth per-object motion or disocclusion labels.")
