"""Audit real D32 and diffuse history counts across the private 2K Hero camera cuts."""
import argparse
import json
from pathlib import Path
import re

import numpy as np

import adaptive_capture as capture
import gorge_retrace
import gorge_sampling as audit
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
import scene_transport as scene


HOME = scene.ROOT / "build/RVXBatch01"
SHAPE = (1440, 2560)
TICKS = tuple(range(105, 121))
GRIDS = tuple(range(108, 117))
CUTS = (109, 115)
MOVES = (111, 112)
SHOTS = ("hero-room", "hero-bistro")
IDENTITY = r" frame=([0-9]+) request=([0-9]+) tick=([0-9]+)"
VIEW = re.compile(gorge_retrace.PREFIX + "RVX_CUT_VIEW" + IDENTITY + r" data=([0-9a-f]{464})")
GRID = re.compile(gorge_retrace.PREFIX + "RVX_CUT_GRID" + IDENTITY + r" depth=([0-9a-f]{64}) age=([0-9a-f]{64})")


def offset(tick, track):
    require(track in ("offset-v1", "offset-v2"), "No such camera trajectory")
    if tick < 109 or tick >= 115:
        return [0., 0., 0.]
    step = min(max(tick-110, 0), 2)
    if track == "offset-v1":
        return [.375 + step/256, 0., 0.]
    return [-.25, 0., -.25 - step/128]


def packets(log, rows):
    require(tuple(row["tick"] for row in rows) == TICKS, "Incomplete cut window")
    # Readbacks may lag view recording, but each stream must retain its own request order.
    views, grids = {}, {}
    for line in log.decode("utf-8-sig", "replace").splitlines():
        if "RVX_CUT_" not in line:
            continue
        match = VIEW.fullmatch(line) or GRID.fullmatch(line)
        require(match, "Malformed cut diagnostic")
        table, order = (views, TICKS) if match.re is VIEW else (grids, GRIDS)
        require(len(table) < len(order), "Extra cut diagnostic")
        tick = order[len(table)]
        row = rows[tick-105]
        require(table is views or tick in views, f"Readback precedes the matching view at {tick}")
        require(tuple(map(int, match.groups()[:3])) == (row["frameSequence"], row["requestId"], tick),
                f"Out of order or mismatched cut record at {tick}")
        table[tick] = bytes.fromhex(match[4]) if table is views else dict(depth=match[4], age=match[5])
    require(tuple(views) == TICKS and tuple(grids) == GRIDS, "Missing cut record")
    return views, grids


def pose(raw, row, bookmark):
    """Check the physical camera against the archived bookmark, independent of the logged VP."""
    values = np.frombuffer(raw, "<f4").astype(np.float64)
    require(len(values) == 58 and np.isfinite(values).all(), "Malformed view data")
    eye, direction = values[:3], values[3:6]
    plain, vp, inverse = values[6:54].reshape(3, 4, 4).transpose(0, 2, 1)
    tick = row["tick"]
    position = np.asarray(bookmark["position"], dtype=np.float64)
    forward = np.asarray(bookmark["target"], dtype=np.float64) - position
    forward /= np.linalg.norm(forward)
    position = position + offset(tick, row["cameraCutProbe"])
    require(np.allclose(eye, position, atol=5e-6, rtol=0) and
            np.allclose(direction, forward, atol=5e-6, rtol=0), f"Wrong camera pose at {tick}")
    right = np.cross(forward, [0., 1., 0.])
    right /= np.linalg.norm(right)
    view = np.eye(4)
    view[:3, :3] = [right, np.cross(right, forward), -forward]
    view[:3, 3] = -view[:3, :3] @ position
    n, f = bookmark["nearPlane"], bookmark["farPlane"]
    fy = 1./np.tan(np.radians(bookmark["verticalFieldOfViewDegrees"])/2)
    require(0 < n < f and fy > 0, "Invalid camera frustum")
    projection = np.zeros((4, 4))
    projection[0, 0], projection[1, 1] = fy*SHAPE[0]/SHAPE[1], fy
    projection[2:, 2:] = [[f/(n-f), f*n/(n-f)], [-1., 0.]]
    require(np.allclose(values[-4:], projection[2:, 2:].ravel(), rtol=2e-7, atol=1e-9) and
            np.allclose(plain, projection @ view, atol=8e-5, rtol=2e-6), f"Wrong projection at {tick}")
    jitter = np.array([row["jitterX"], row["jitterY"]], dtype=np.float64)
    expected = plain.copy()
    expected[:2] -= (2*jitter/SHAPE[::-1])[:, None] * plain[3]
    require(np.all(np.abs(jitter) <= .5) and np.allclose(expected, vp, atol=5e-6, rtol=3e-7),
            f"Wrong raster jitter at {tick}")
    # The production float inverse may lose precision near the far plane. Rebuild the
    # relative transform in double from the two recorded forward matrices like DiffuseGIHistory.
    require(np.allclose(vp @ inverse, np.eye(4), rtol=0, atol=.003) and
            np.allclose(inverse, np.linalg.inv(vp), rtol=.003, atol=.003), f"Bad inverse VP at {tick}")
    return dict(vp=vp, projection=values[-4:], jitter=jitter, eye=eye.tolist(),
                direction=direction.tolist(), viewSha256=digest(raw))


def plane(raw, kind, shape=SHAPE):
    data = np.frombuffer(raw, {"depth": "<f4", "age": "<f2"}[kind])
    require(data.size == shape[0]*shape[1] and np.isfinite(data).all(), "Invalid " + kind + " readback")
    if kind == "depth":
        require(data.min() >= 0 and data.max() <= 1 and ((data > 0) & (data < 1)).any(), "Invalid D32 range")
    else:
        require(data.min() >= 1 and data.max() <= 256 and np.all(data == np.floor(data)), "Invalid history count")
    return data.reshape(shape)


def linear_depth(z, proj):
    a, b, c, d = proj
    den = z*c-a
    valid = (np.abs(den) > 1e-8) & (z > 0) & (z < 1)
    return np.where(valid, np.abs((b-z*d)/np.where(valid, den, 1)), 0.)


def footprint(depth, x, y, expected):
    """Coordinates are in pixel centres. Never clamp a missing neighbour into a witness."""
    u, v = np.floor(x).astype(np.int32), np.floor(y).astype(np.int32)
    h, w = depth.shape
    valid = (u >= 0) & (v >= 0) & (u+1 < w) & (v+1 < h) & (expected > 0)
    u, v = np.clip(u, 0, w-2), np.clip(v, 0, h-2)
    lo = np.minimum(np.minimum(depth[v, u], depth[v+1, u]), np.minimum(depth[v, u+1], depth[v+1, u+1]))
    hi = np.maximum(np.maximum(depth[v, u], depth[v+1, u]), np.maximum(depth[v, u+1], depth[v+1, u+1]))
    valid &= lo > 0
    tolerance = np.maximum(.0005, .01*expected)
    hidden = valid & (hi < expected-tolerance)
    supported = valid & (lo >= expected-tolerance) & (hi <= expected+tolerance)
    return valid, hidden, supported


def project(z, start, transform, target, depth):
    """TAA.hlsl TryReprojectDiffuseReceiver, without assumptions about velocity or reactive masks."""
    h, w = depth.shape
    y = np.arange(start, start+len(z), dtype=z.dtype)[:, None]
    x = np.arange(w, dtype=z.dtype)[None, :]
    xx, yy = (x+.5)*(2/w)-1, 1-(y+.5)*(2/h)
    def coord(r):
        return r[0]*xx + r[1]*yy + r[2]*z + r[3]

    cw = coord(transform[3])
    divisor = np.where(cw > 1e-8, cw, 1.)
    expected = linear_depth(coord(transform[2])/divisor, target["projection"].astype(z.dtype))
    valid = (z > 0) & (z < 1) & (cw > 1e-8) & (expected > 0)
    rx = (coord(transform[0])/divisor+1)*(w/2)-.5
    ry = (1-coord(transform[1])/divisor)*(h/2)-.5
    outside = valid & ((rx < -.5) | (rx >= w-.5) | (ry < -.5) | (ry >= h-.5))
    # Raw depth is already on the jittered grid. Only the history lookup removes prior jitter.
    dx, dy = np.asarray(target["jitter"], dtype=z.dtype)
    hx, hy = rx + dx, ry - dy
    raw_ok, raw_hidden, raw_same = footprint(depth, rx, ry, expected)
    hist_ok, hist_hidden, hist_same = footprint(depth, hx, hy, expected)
    moving = ((hx-x)**2 + (hy-y)**2 <= 16.)
    hidden = valid & raw_hidden
    return dict(invalidProjection=~valid, enteredFrame=outside,
                unsupportedFootprint=valid & ~outside & ~raw_ok, supportedFootprint=valid & raw_ok,
                rawHidden=hidden, historyHidden=valid & hist_hidden, withinMotion=valid & hist_ok & moving,
                conservative=hidden & hist_hidden & moving, visible=valid & raw_same & hist_same & moving)


def target_data(inverse, pose, data):
    transform = pose["vp"] @ inverse
    return [(transform.astype(dtype), pose, linear_depth(data.astype(dtype), pose["projection"].astype(dtype)))
            for dtype in (np.float64, np.float32)]


def classify(z, y, targets):
    # Independent double reference and float replay. The latter models GPU storage
    # and arithmetic precision, without presuming a particular vendor's FMA policy.
    full, narrow = (project(z.astype(matrix.dtype), y, matrix, pose, depth)
                    for matrix, pose, depth in targets)
    full["confirmedHidden"] = full["rawHidden"] & narrow["rawHidden"]
    for key in ("conservative", "visible"):
        full[key] &= narrow[key]
    return full


def movement(current, previous, older, poses, tick, strip=80):
    """A cut invalidates history regardless of motion. Only small moves test moving TAA."""
    z, age = current
    cut = tick in CUTS
    require(tick in CUTS+MOVES and z.shape == age.shape == previous.shape and min(z.shape) >= 2 and strip > 0 and
            (cut or (older is not None and older.shape == z.shape)),
            "Invalid movement inputs")
    inverse = np.linalg.inv(poses[tick]["vp"])
    target = target_data(inverse, poses[tick-1], previous)
    if not cut:
        older_target = target_data(inverse, poses[tick-2], older)
    totals, first = {}, None
    for y in range(0, len(z), strip):
        chunk = z[y:y+strip]
        reused = age[y:y+strip] > 1
        masks = classify(chunk, y, target)
        masks["confirmedHiddenReused"] = masks["confirmedHidden"] & reused
        if cut:
            for key in ("historyHidden", "withinMotion", "conservative", "visible"):
                del masks[key]
            suspect = masks["confirmedHiddenReused"]
        else:
            prior = classify(chunk, y, older_target)
            both = masks["conservative"] & prior["conservative"]
            masks.update(bothPreviousHidden=both, bothPreviousReused=both & reused,
                         conservativeReused=masks["conservative"] & reused, visibleReused=masks["visible"] & reused)
            suspect = masks["conservativeReused"]
        if first is None and suspect.any():
            v, u = np.argwhere(suspect)[0]
            first = dict(x=int(u), y=int(v+y), age=float(age[v+y, u]))
        for key, mask in masks.items():
            totals[key] = totals.get(key, 0) + int(np.count_nonzero(mask))
    require(sum(totals[k] for k in ("invalidProjection", "enteredFrame", "unsupportedFootprint",
                                     "supportedFootprint")) == z.size, "Incomplete D32 classification")
    return dict(tick=tick, pixels=z.size, **totals, firstSuspect=first)


def validate_rows(rows, report, item, stem, root):
    visual, diagnostics = report["visualContractReceipt"], report["renderDiagnostics"]
    require(len(rows) == len(TICKS), "Expected sixteen frames")
    initial = uint(rows[0], "cameraCutRevision", minimum=1)
    start_epoch = uint(rows[0], "temporalEpoch", minimum=1)
    expect(diagnostics, activeCameraCutRevision=initial+2, temporalEpoch=start_epoch+2, temporalResetCount=start_epoch+1)
    track = rows[0]["cameraCutProbe"]
    require(track in ("offset-v1", "offset-v2"), "Unexpected cut trajectory")
    revision = 1
    for i, (tick, row) in enumerate(zip(TICKS, rows, strict=True)):
        cut = tick in CUTS
        revision = uint(row, "sourceSceneRevision", minimum=revision)
        require("sceneGISurfaceMode" not in row and "sceneGIRadianceMode" not in row,
                f"Mixed cache request at {tick}")
        image = stem + (f"-frame-{tick}" if tick != 120 else "") + ".ppm"
        expect(row, tick=tick, requestId=i+1, frameSequence=report["presentedFrameSequence"]+tick-120,
               cameraCutProbe=track, cameraCutRevision=initial+sum(tick >= k for k in CUTS),
               cameraIdentity=visual["captureCameraEntityPacked"], temporalEpoch=start_epoch+sum(tick >= k for k in CUTS),
               sceneRuntimeId=visual["captureSceneRuntimeId"], surfaceGeneration=visual["captureSurfaceGeneration"],
               configurationRevision=visual["captureConfigurationRevision"], image=image,
               sceneGISamplingFlags=577, sceneGIAdaptiveMode="reuse", sceneGIRequest="diffuse", sceneGISamples=1,
               taaExecuted=True, aoExecuted=True, aoConsumed=True, iblExecuted=True, fallbackUsed=False,
               historyCommitted=True, historySampled=not cut, historyResetReasons=816 if cut else 0)
        if cut:
            expect(row, stationaryRasterCoverage=False)
        else:
            audit.temporal.validate_history(row, i)
        expect(row["diffuseGI"], historyCommitted=True, historySampled=not cut)
        expect(row["sceneGI"]["sampling"]["adaptive"], sourceFrame=0 if cut else row["frameSequence"]-1)
        for key in ("executedObjectIdHash", "opaqueDraws", "visibleObjects"):
            uint(row, key, minimum=1)
        for key in ("jitterX", "jitterY"):
            audit.temporal.jitter(row[key])
        scene.image_bytes(root/image, row["imageSha256"])
    expect(visual, captureSceneRevision=rows[-1]["sourceSceneRevision"])
    require(checksum(item["imageSha256"], "study image") == checksum(rows[-1]["imageSha256"], "last image"),
            "Wrong final window image")


def check_window_reader(root, study, rows):
    current, frames = audit.temporal.read_gi_camera_cuts(root, capture.REUSE)
    require(current == study and frames == rows, "Cut evidence changed between window readers")


def registered_run(prefix, api, shot, ledger, product):
    name = capture.SHOTS[shot]
    run = f"{prefix}-{shot}-adaptive-reuse-{api}"
    root = scene.CAPTURES/run
    study, pin = audit.registered(root/"study.json", ledger, run)
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    task, = (v for v in feature["verification"] if v["id"] == run)
    expect(task, command=f"$env:RVX_CUT_RUN_ID='{run}'; & ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 "
           f"-RunId {run} -BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release "
           f"-Backend {api} -Scenes {name} -ShowcaseProfile realtime -Pipelines deferred -RenderPath direct "
           "-View hero -CaptureTick 120 -Width 2560 -Height 1440 -BorderlessWindow "
           "-SceneGI diffuse -SceneGISamples 1 -CaptureWindow 16 -SceneGIMask alpha -SceneGIGather -SceneGIAdaptive reuse")
    expect(study, **matrix.COMMON, schema="RVX.RealSceneStudy", runId=run, backend=api, sceneGI="diffuse",
           sceneGISamples=1, sceneGISamplingFlags=577, sceneGIAdaptiveMode="reuse", captureTick=120,
           captureWindow=16, width=2560, height=1440, visualApproval=False, probe="none",
           showcaseProfile="realtime", cookedShaderRoot=product["shaderRoot"])
    require(not any(k in study for k in ("shaderRootOverride", "deferredInstancing", "instancingDisabled",
                                        "renderBudgetMiB")), "Unexpected cut override")
    require(re.fullmatch("[0-9a-f]{40}", study["sourceCommit"]) and
            checksum(study["executableSha256"], run) == product["executableSha256"], "Wrong cut host")
    item, = study["results"]
    stem = name+"-deferred"
    package = scene.BIN/"Assets"/matrix.PACKAGES[name]
    archive = Path(product["archive"])
    saved = archive/package.relative_to(scene.BUILD)
    catalog = parse(checked_bytes(saved/"catalog.json", item["catalogSha256"]))
    manifest = checked_bytes(saved/"renderverse-samples.json")
    doc = parse(manifest)
    entry, = (s for s in doc["samples"] if s["id"] == name)
    bookmark, = (c for c in entry["cameraBookmarks"] if c["id"] == "hero")
    seed = matrix.read_fixed_time(doc, name)["deterministicSeed"]
    expect(item, scene=name, runId=run+"-"+stem, pipeline="deferred", report=str(root/(stem+".json")),
           catalog=str(package/"catalog.json"), deterministicSeed=seed)
    shader = archive/Path(product["shaderRoot"]).relative_to(scene.BUILD)
    inventory = digest(json.dumps(study["shaders"], separators=(",", ":")).encode())
    proof = scene.history.check_shaders(dict(study, cookedShaderRoot=str(shader)), shader,
                                       {"inventorySha256": inventory}, False)
    require(proof == product["shaderFixtureSha256"], "Wrong cut shader fixture")
    t = audit.temporal
    launch = t.document(root, stem+"-launch.json", item["launchSha256"])
    native = t.document(root, stem+"-native.json", item["nativeSha256"])
    window = t.document(root, stem+"-window.json", item["windowSha256"])
    report = t.document(root, stem+".json", item["reportSha256"])
    expect(launch, readyTimeoutMs=1200000 if shot == "hero-bistro" else 120000)
    require("--borderless-window" in launch["arguments"], "Missing borderless capture")
    uint(launch, "processElapsedMs", minimum=1)
    expect(window, schema="RVX.TemporalCaptureWindow", schemaVersion=1, width=2560, height=1440)
    expect(report, screenshotPath=str(root/(stem+".ppm")), diagnostics=True, assetLoaded=True,
           assetId=scene.SCENES[name][0])
    visual = report["visualContractReceipt"]
    expect(visual, fixedTimeNumerator=1, fixedTimeDenominator=60, manifestContentSha256=digest(manifest),
           deterministicSeed=seed, cameraBookmarkId="hero", captureTick=120)
    matrix.asset_location(report, item["catalog"], declared_root=str(package),
                          manifest=str(package/"renderverse-samples.json"))
    assets = scene.history.check_assets(report, package)
    require(sorted(assets) == sorted(a["id"] for a in catalog["assets"]), "Incomplete cut assets")
    rows = window["frames"]
    check_window_reader(root, study, rows)
    for owner in (launch, item, report["renderDiagnostics"]):
        expect(owner, sceneGISamplingFlags=577, sceneGIAdaptiveMode="reuse")
    opts = dict(sampling_flags=577, adaptive_mode="reuse")
    t.validate_launch(launch, study, item, report, stem, **opts)
    t.validate_native(native, report["renderDiagnostics"], api)
    scene.check_native(native, api)
    t.validate_presentation(study, item, report)
    validate_rows(rows, report, item, stem, root)
    t.validate_instancing(study, item, launch, report, rows)
    t.validate_submission(study, report, rows)
    t.validate_scene_history(study, item, report, rows, **opts)
    t.validate_final_frame(rows, report)
    log = root/(stem+".log")
    raw = checked_bytes(log, item["logSha256"])
    scene.check_log(raw.decode("utf8", "replace"), api)
    require(matrix.check_log(log) == digest(raw), "Cut log changed")
    state = dict(run=run, command=task["command"], sourceCommit=study["sourceCommit"], studySha256=pin,
                 shaderInventorySha256=inventory, shaderFixtureSha256=proof, deterministicSeed=seed,
                 manifestSha256=digest(manifest), camera=bookmark, assets=assets,
                 **{k: item[k] for k in audit.event.PINS})
    return state, rows, packets(raw, rows)


def evaluate(frames, moves):
    require(tuple(frames) == GRIDS and tuple(moves) == MOVES, "Incomplete depth evidence")
    checks = {}
    # A dropped maximum constrains the next frame, even during a static hold.
    # Keep the cut-relative ceiling too so a bad sample cannot legitimize the next one.
    for tick in GRIDS[1:]:
        last_cut = max(t for t in CUTS if t <= tick)
        maximum = min(frames[tick-1]["maximumAge"]+1, tick-last_cut+1, 8 if tick in MOVES else 256)
        frames[tick]["maximumAgeLimit"] = maximum
        checks[f"ageBound{tick}"] = 1 <= frames[tick]["maximumAge"] <= maximum
    for tick in CUTS:
        checks[f"reset{tick}"] = frames[tick]["reused"] == 0 and frames[tick]["maximumAge"] == 1
        checks[f"recovered{tick+1}"] = frames[tick+1]["receiverReused"] > 0 and frames[tick+1]["maximumAge"] == 2
    for tick, item in moves.items():
        observed = item["conservative"] > 0
        checks[f"exposureObserved{tick}"] = observed
        checks[f"oldHistoryRejected{tick}"] = item["conservativeReused"] == 0 if observed else None
        checks[f"visibleHistoryRecovered{tick}"] = item["visibleReused"] > 0
    return checks


def analyze(state, rows, records):
    views, grid_pins = records
    poses = {row["tick"]: pose(views[row["tick"]], row, state["camera"]) for row in rows}
    state["track"] = rows[0]["cameraCutProbe"]
    state["views"] = [dict(tick=t, frameSequence=r["frameSequence"], requestId=r["requestId"],
                           temporalEpoch=r["temporalEpoch"],
                           cameraCutRevision=r["cameraCutRevision"], jitter=poses[t]["jitter"].tolist(),
                           **{k: poses[t][k] for k in ("viewSha256", "eye", "direction")})
                      for t, r in zip(TICKS, rows, strict=True)]
    frames, moves, cuts, depths = {}, {}, {}, {}
    for tick, pins in grid_pins.items():
        def load(kind):
            path = HOME/f"{state['run']}-{kind}-{tick}.bin"
            return plane(checked_bytes(path, pins[kind]), kind)
        depth, age = load("depth"), load("age")
        valid = (depth > 0) & (depth < 1)
        frames[tick] = dict(**pins, receivers=int(valid.sum()), reused=int((age > 1).sum()),
                            receiverReused=int((valid & (age > 1)).sum()), maximumAge=int(age.max()))
        if tick in CUTS:
            cuts[tick] = movement((depth, age), depths[tick-1], None, poses, tick)
        elif tick in MOVES:
            moves[tick] = movement((depth, age), depths[tick-1], depths[tick-2], poses, tick)
        if tick in (108, 109, 110, 111, 114):
            depths[tick] = depth
    checks = evaluate(frames, moves)
    state.update(grids=frames, cuts=cuts, movements=moves, checks=checks, passed=all(checks.values()))
    return state


def collect(result):
    prefix, api = result["prefix"], result["backend"]
    require(re.fullmatch("cut56[a-z0-9-]*", prefix) and api in scene.APIS, "Invalid capture label")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    product = capture.first.product(prefix, api, ledger)
    files = parse(checked_bytes(Path(product["archive"])/"index.json", product["archiveSha256"]))["files"]
    require(len(files) == 353, "Expected 353 archived inputs")
    result.update(archiveSha256=product["archiveSha256"], executableSha256=product["executableSha256"])
    for shot in SHOTS:
        try:
            result["shots"][shot] = analyze(*registered_run(prefix, api, shot, ledger, product))
        except BAD as exc:
            result["errors"].append(f"{shot}: {type(exc).__name__}: {exc}")
    require(capture.first.product(prefix, api, ledger) == product, "Inputs changed during audit")
    if not result["errors"]:
        a, b = result["shots"].values()
        expect(b, sourceCommit=a["sourceCommit"], shaderFixtureSha256=a["shaderFixtureSha256"])
        require(all(a[k] != b[k] for k in ("studySha256", "launchSha256", "logSha256", "windowSha256")),
                "Reused launch evidence")
        result.update(evidenceComplete=True, passed=a["passed"] and b["passed"])


BAD = capture.first.BAD_EVIDENCE + (np.linalg.LinAlgError,)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--backend", choices=scene.APIS, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.GICutDepth.v1", prefix=args.prefix, backend=args.backend, diagnosticOnly=True,
                  visualApproval=False, performanceQualification=False, shots={}, evidenceComplete=False,
                  errors=[], passed=False, scope="Private Hero reuse. The conservative set requires four nearer "
                  "D32 neighbours on both prior raster and history grids and motion <=4 px in float64 and float32. "
                  "Cut visibility uses D32 alone with no motion bound. The full cut frame must reset. Two prior frames "
                  "are supplementary. Age >1 measures actual reuse. Velocity, reactive masks and object identity "
                  "are not observed. Null rejection means no qualifying pixels.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except BAD as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    for shot, state in result["shots"].items():
        print(shot, state["checks"])
    if not result["passed"]:
        print(result["errors"])
        raise SystemExit(1)


if __name__ == "__main__":
    main()
