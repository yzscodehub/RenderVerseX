"""Capture and independently replay the immediate tone output and final four-scene RGB8."""
import argparse
from datetime import datetime, timedelta, timezone
import math
from pathlib import Path
import re
import struct
import subprocess
import sys
import time

import numpy as np

for base in Path(__file__).resolve().parents:
    quality = base/"Tests/RenderQuality"
    if (quality/"Delivery/scene_transport.py").is_file():
        sys.path.extend([str(quality/"Delivery"), str(quality/"VirtualGeometry/Delivery")])
        break

import history_parity as history
import matrix
from matrix import checked_bytes, digest, expect, parse, require, uint
import pack_equivalence as bindings
import probe_shader_pair
import scene_transport as scene
import transport_cost


LAB = scene.ROOT/"build/RVXBatch01"
FIXTURES = scene.BUILD/"Tests/Fixtures/Gfx25CandidateShaders"
NAMES = {"room":"authored-living-room", "station":"roadside-station",
         "gorge":"rainfall-gorge", "bistro":"bistro-showcase"}
MANUAL = {"room":1.0, "station":1.35, "gorge":1.15, "bistro":0.85}
A, B = "display82a", "display82b"
MODES = ("reference", "physical", "white", "local", "auto", "neutral")
TRIALS = tuple((p, n, m, api) for p in (A, B) for api in scene.APIS for n in NAMES
               for m in (("reference",) if p == A else MODES))
WIDTH, HEIGHT = 2560, 1440
STRIDE = 8
CONE = (0.94489346, 1.01960327, 1.33122123)
TO_LMS = np.array([[.42265804,.49135664,.02736450], [.05569080,.96155621,.02318937],
                   [.02137924,.08764392,.98074343]], dtype=np.float32)
FROM_LMS = np.array([[2.53844797,-1.29348257,-.04024325], [-.14600037,1.11662241,-.02232852],
                     [-.04228838,-.07159007,1.02250731]], dtype=np.float32)
LUMA = np.array([.2126, .7152, .0722], dtype=np.float32)
ERRORS = (ValueError, KeyError, TypeError, OSError, AttributeError, IndexError, OverflowError,
          FloatingPointError, RuntimeError, subprocess.SubprocessError)


def settings_hash(ev, auto):
    words = struct.unpack("<10I", struct.pack("<I9f", int(auto), ev, 0., .5, .95, .18, -12., 24., 3., 1.))
    value = 14695981039346656037
    for word in words:
        value = ((value ^ word)*1099511628211) & ((1 << 64)-1)
    return value


def number(value):
    require(type(value) in (int, float) and math.isfinite(value), "Invalid numeric display value")
    return value


def close(value, target):
    return math.isclose(number(value), target, rel_tol=2e-6, abs_tol=1e-8)


def decode_exposure(words, manual, auto, identity):
    require(type(words) is list and len(words) == 12 and
            all(type(v) is int and 0 <= v < (1 << 32) for v in words), "Expected twelve raw uint32 words")
    # Never convert the state identity or configuration bits to a floating point number.
    raw = struct.pack("<12I", *words)
    e, p, prior, ev, target, nonce, zero, config, mode, valid = struct.unpack("<5fQIQII", raw)
    require(nonce == identity and nonce > 0 and zero == 0 and mode == int(auto) and valid == 1 and
            config == settings_hash(manual, auto), "Wrong exposure identity, settings or flags")
    require(all(-12. <= n <= 24. for n in (ev, target)) and
            all(4.850638e-11 <= n <= 3495253.5 for n in (e,p,prior)) and
            math.isclose(e, 2.**(-ev)/1.2, rel_tol=2e-6), "Invalid physical exposure scale")
    if auto:
        # At the fixed 60 Hz cadence the prior exposure determines the previous adapted EV.
        # These captures fix compensation at zero. Check that both prior
        # scales are attainable under the actual EV limits and adaptation.
        previous = -math.log2(prior*1.2)
        old = -math.log2(p*1.2)
        lo = previous + (-12.-previous)*(1-math.exp(-3./60.))
        hi = previous + (24.-previous)*(1-math.exp(-1./60.))
        require(-12.00001 <= previous <= 24.00001 and lo-1.e-5 <= old <= hi+1.e-5,
                "Previous pre-exposure cannot produce the observed prior scale")
        speed = 3. if target < old else 1.
        expected = old + (target-old)*(1-math.exp(-speed/60.))
        require(-12.00001 <= old <= 24.00001 and math.isclose(ev, expected, abs_tol=1.e-5),
                "Automatic adaptation differs from the preceding scale and target")
    else:
        require(close(ev, manual) and close(target, manual) and close(e,p) and close(p,prior),
                "Unstable or unexpected manual exposure")
    return dict(scale=e, preExposure=p, previousPreExposure=prior, ev100=ev, target=target,
                identity=nonce, config=config, mode=mode, ratio=e/p, stateSha256=digest(raw))


def validate_metadata(meta, nick, mode, frame, identity):
    require(nick in NAMES and mode in MODES, "Unknown scene or display response")
    fields = {"schema","frameSequence","requestId","width","height","mode","outputFormat","exposureIdentity",
              "exposureWords","hdrSha256","toneSha256","coneGains","localStrength","operator","gamma",
              "exposureMode","manualEV100"}
    require(set(meta) == (fields | ({"physical"} if mode == "physical" else set())), "Unknown readback fields")
    auto = mode == "auto"
    expect(meta, schema="RVX.DisplayReadback.v1", frameSequence=frame, requestId=1, width=WIDTH, height=HEIGHT,
           mode=mode, exposureIdentity=identity, operator="neutral" if mode == "neutral" else "aces",
           exposureMode="histogram-auto" if auto else "manual-ev100")
    require(meta["outputFormat"] in ("bgra8-unorm", "rgba8-unorm"), "Unknown immediate tone format")
    for name in ("hdrSha256", "toneSha256"):
        require(re.fullmatch("[0-9a-f]{64}", meta[name]), "Wrong display plane hash")
    gains = meta["coneGains"]
    require(type(gains) is list and len(gains) == 3 and
            (all(close(v,t) for v,t in zip(gains,CONE,strict=True)) if mode == "white" else
             all(number(v) == 0 for v in gains)) and
            number(meta["localStrength"]) == int(mode == "local") and close(meta["gamma"], 2.2),
            "Wrong cone gains, local strength or output gamma")
    manual = MANUAL[nick]
    if mode == "physical":
        lens = meta["physical"]
        require(set(lens) == {"fNumber","shutterSeconds","isoSpeed"} and close(lens["fNumber"], 2.) and
                close(lens["shutterSeconds"], 1/60) and close(lens["isoSpeed"], 12000), "Wrong physical camera")
        manual = math.log2(lens["fNumber"]**2*100/(lens["shutterSeconds"]*lens["isoSpeed"]))
        require(close(manual, 1.), "Physical camera did not resolve to EV100 1")
    else:
        require("physical" not in meta, "Unexpected physical camera")
    require(close(meta["manualEV100"], manual), "Wrong authored manual exposure")
    return decode_exposure(meta["exposureWords"], meta["manualEV100"], auto, identity)


def raw_buffers(root, stem, metadata):
    require(stem in {v+"-deferred" for v in NAMES.values()}, "Foreign display stem")
    hdr = checked_bytes(root/(stem+"-display.hdr16"), metadata["hdrSha256"])
    tone = checked_bytes(root/(stem+"-display.tone8"), metadata["toneSha256"])
    require(len(hdr) == WIDTH*HEIGHT*8 and len(tone) == WIDTH*HEIGHT*4, "Wrong packed plane length")
    image = np.frombuffer(hdr, "<f2").reshape(HEIGHT, WIDTH, 4)
    rgba = np.frombuffer(tone, np.uint8).reshape(HEIGHT, WIDTH, 4)
    require(np.isfinite(image).all() and np.all(rgba[..., 3] == 255), "Invalid HDR value or tone alpha")
    require(metadata["outputFormat"] in ("bgra8-unorm","rgba8-unorm"), "Unknown tone channel order")
    rgb = rgba[..., :3]
    if metadata["outputFormat"] == "bgra8-unorm":
        rgb = rgb[..., ::-1]
    return image, rgb


def balance(rgb, gains):
    if not any(gains):
        return rgb
    lms = (rgb @ TO_LMS.T) * np.asarray(gains, np.float32)
    return np.maximum(lms @ FROM_LMS.T, 0.)


def luminance_ev(rgb):
    return np.log2(np.maximum(rgb @ LUMA, 1.e-6)/.18)


def render_points(hdr, y, x, metadata, ratio):
    """At native resolution a linear-clamp sample is centered on the corresponding texel."""
    def read(dy, dx):
        source = hdr[np.clip(y+dy, 0, hdr.shape[0]-1), np.clip(x+dx, 0, hdr.shape[1]-1), :3]
        return balance(source.astype(np.float32)*np.float32(ratio), metadata["coneGains"])
    rgb = read(0,0)
    stops = np.zeros(len(rgb), np.float32)
    if metadata["localStrength"]:
        center = luminance_ev(rgb)
        weighted = 4.*center
        total = np.full_like(center, 4.)
        for dy in (-16,0,16):
            for dx in (-16,0,16):
                if not dy and not dx:
                    continue
                ev = luminance_ev(read(dy,dx))
                w = np.exp2(-np.abs(ev-center)) * (2 if not dy else 1) * (2 if not dx else 1)
                weighted += w*ev
                total += w
        stops = np.clip(-.25*weighted/total, -1.5, 1.5)*metadata["localStrength"]
        rgb *= np.exp2(stops[:,None])
    if metadata["operator"] == "aces":
        mapped = (rgb*(2.51*rgb+.03)) / (rgb*(2.43*rgb+.59)+.14)
    else:
        require(metadata["operator"] == "neutral", "Unknown curve")
        def curve(c):
            return ((c*(.2*c+.24*.29)+.272*.02)/(c*(.2*c+.29)+.272*.3))-.02/.3
        mapped = curve(rgb)/curve(np.float32(5.3))
    encoded = np.power(np.clip(mapped, 0., 1.), 1./metadata["gamma"])
    require(np.isfinite(encoded).all(), "Non-finite tone result")
    return np.rint(255*encoded).astype(np.uint8), stops


def audit_points(hdr, tone, metadata, exposure):
    h,w = tone.shape[:2]
    require(hdr.shape == (h,w,4) and tone.shape == (h,w,3), "Mismatched display planes")
    y,x = np.mgrid[STRIDE//2:h:STRIDE, STRIDE//2:w:STRIDE].reshape(2,-1)
    require(len(y) > 0, "Empty sample set")
    expected, stops = render_points(hdr, y, x, metadata, exposure["ratio"])
    actual = tone[y,x]
    difference = np.abs(expected.astype(np.int16)-actual)
    worst = difference.max(axis=1)
    i = int(np.argmax(worst))
    # Only a diagnostic prediction for these exact input samples, never another GPU run.
    original, _ = render_points(hdr, y, x, dict(metadata, coneGains=[0.,0.,0.], localStrength=0., operator="aces"),
                                exposure["ratio"])
    return dict(samples=len(y), stride=STRIDE, offset=STRIDE//2, maxChannel=int(worst[i]),
                overOneCode=int((worst > 1).sum()), exactSamples=int((worst == 0).sum()),
                meanAbsRGB=float(difference.mean()), worst=dict(x=int(x[i]), y=int(y[i]),
                expected=expected[i].tolist(), observed=actual[i].tolist()),
                localStops=dict(min=float(stops.min()), mean=float(stops.mean()), max=float(stops.max()),
                                darkened=int((stops < 0).sum()), lifted=int((stops > 0).sum())),
                predictedVsDefaultSameInput=int((expected != original).any(axis=1).sum()),
                passed=bool(np.all(worst <= 1)))


def task(prefix, nick=None, mode=None, api=None):
    if nick is None:
        require((prefix,mode,api) == (B,None,None), "Invalid comparison")
        label = "display82-compare"
        choice = ["--compare", A]
    else:
        require((prefix,nick,mode,api) in TRIALS, "Unregistered arm")
        label = "-".join((prefix,nick,mode,api))
        choice = ["--scene", nick, "--mode", mode, "--backend", api]
    args = ["--prefix", prefix, *choice, "--output", "build/RVXBatch01/"+label+".json"]
    command = f"& '{Path(sys.executable).as_posix()}' -B -X utf8 Tests/RenderQuality/Delivery/display_response.py "
    return label, args, command+" ".join(args)


def checked_task(ledger, prefix, nick, mode, api, *, new=False):
    import joint_run as joint
    key, args, command = task(prefix,nick,mode,api)
    feature = joint.active(ledger)
    plan, = (t for t in feature["verification"] if t["id"] == key)
    expect(plan, required=True, expectedArtifact=args[-1], command=command)
    path = scene.ROOT/args[-1]
    if new:
        require(sys.argv[1:] == args and not any(e["verificationId"] == key for e in feature["evidence"]),
                "Wrong invocation or reused evidence")
        require(not path.exists() and path.parent.resolve(strict=True) == LAB, "Occupied or redirected output")
    return key, path


def product(ledger, prefix, live=False):
    """The 172-program publication is verified in its own right. No comparison to the 170-program baseline."""
    import joint_run as joint
    require(prefix in (A,B,"media84"), "Unknown display archive")
    key = prefix+"-input-archive"
    path = LAB/(prefix+"-inputs/index.json")
    spec, = (t for t in joint.active(ledger)["verification"] if t["id"] == key)
    cmd = (f"& '{Path(sys.executable).as_posix()}' -B -X utf8 Tests/RenderQuality/Delivery/transport_cost.py "
           f"--prefix {prefix} --archive --output build/RVXBatch01/{prefix}-inputs/index.json")
    expect(spec, command=cmd, expectedArtifact=path.relative_to(scene.ROOT).as_posix(), required=True)
    archive = joint.load_evidence(ledger, key, path)
    expect(archive, schema="RVX.SceneTransportCostInputs.v1", prefix=prefix)
    root, files = probe_shader_pair.load(prefix, ledger)
    require(files == archive["files"] and len(files) == 357, "Missing or changed display inputs")
    if live:
        actual = {p.relative_to(scene.BUILD).as_posix():digest(checked_bytes(p)) for p in transport_cost.inputs(scene.BUILD)}
        require(actual == files, "Installed product differs from the archived display host")
    fixture = {}
    for api in scene.APIS:
        folder = FIXTURES/history.BACKENDS[api]
        relative = folder.relative_to(scene.BUILD)
        programs = [k for k in files if Path(k).parent == relative/folder.name and k.endswith(".rvxshader")]
        require(len(programs) == 172, "Incomplete "+api+" shader inventory")
        pin = files[relative.with_suffix(".sha256").as_posix()]
        raw = checked_bytes((root/relative).with_suffix(".sha256"), pin).decode("ascii").splitlines()
        stamp = (relative/(".rvx-gfx25-candidate-"+api+"-shaders")).as_posix()
        require(re.fullmatch(r"RVX\.ShowcaseShaderFixture\.v2 "+folder.name+r" [0-9a-f]{20}", raw[0]) and
                re.fullmatch("[0-9a-f]{64}", raw[1]) and files[stamp] == digest(b"") and
                raw[2:] == [files[k]+"  "+Path(k).relative_to(relative).as_posix() for k in [stamp,*sorted(programs)]],
                "Wrong archived shader fixture")
        if live:
            require(joint.fixture(api) == pin, "Changed shader source or cooker identity")
        fixture[api] = pin
    packages = {k:v for k,v in files.items() if k.startswith("Samples/") and k != bindings.HOST}
    require(len(packages) == 8, "Missing package catalogs")
    return dict(host=files[bindings.HOST], indexSha256=history.registered_hash(path,ledger,key),
                commit=joint.current_commit(), verifiedFixtures=fixture, packages=packages, inputCount=357)


def paths(prefix,nick,mode,api):
    key = task(prefix,nick,mode,api)[0]
    root = scene.CAPTURES/key
    stem = root/(NAMES[nick]+"-deferred")
    return key, root, stem, key+"-"+stem.name


def arguments(stem,nick,mode,api):
    require(nick in NAMES and mode in MODES and api in scene.APIS, "Unknown display capture")
    return ["--sample", NAMES[nick], "--backend", api, "--cooked-shader-root", str(FIXTURES/history.BACKENDS[api]),
            "--pipeline", "deferred", "--render-path", "direct", "--quality", "high", "--view", "hero",
            "--smoke", "--frames", "120", "--capture-tick", "120", "--fixed-delta", "0.0166666666666667",
            "--wait-ready", "--ready-timeout-ms", "1200000" if nick == "bistro" else "120000",
            "--ready-max-frames", "2400", "--width", str(WIDTH), "--height", str(HEIGHT),
            "--screenshot", str(stem)+".ppm", "--report", str(stem)+".json", "--diagnostics", "--validation",
            "--showcase-profile", "realtime", "--scene-gi", "diffuse", "--scene-gi-samples", "1",
            "--display-study", mode, "--borderless-window"]


def launch(prefix,nick,mode,api,frozen):
    source = paths(prefix,nick,mode,api)
    launch_files(source, api, frozen, arguments(source[2],nick,mode,api))


def launch_files(source, api, frozen, args):
    """Run a registered request in a new local evidence directory."""
    import joint_run as joint
    key, root, stem, run = source
    require(re.fullmatch("[A-Za-z0-9-]+",key) and root==scene.CAPTURES/key and stem.parent==root and
            run==key+"-"+stem.name and not root.exists() and scene.CAPTURES.resolve(strict=True)==scene.CAPTURES,
            "Capture folder occupied or redirected")
    settings, env = joint.make_environment(run, api, frozen["commit"], stem)
    root.mkdir()
    start = datetime.now(timezone.utc).isoformat()
    clock = time.perf_counter_ns()
    with stem.with_suffix(".log").open("xb") as log:
        proc = subprocess.run([str(scene.EXE), *args], cwd=scene.BIN, env=env, stdout=log, stderr=subprocess.STDOUT,
                              timeout=1500, creationflags=subprocess.CREATE_NO_WINDOW)
    receipt = dict(runId=run, executable=str(scene.EXE), executableSha256=frozen["host"], arguments=args,
                   environment=settings, start=start, end=datetime.now(timezone.utc).isoformat(),
                   elapsedNs=time.perf_counter_ns()-clock, exitCode=proc.returncode)
    matrix.write_output(root/"launch.json", receipt)
    require(proc.returncode == 0, "Host failure. See "+key+"/"+stem.name+".log")


def presented_jitter(post, diagnostics):
    from gi_post_repeat import jitter
    # Hero tick 120 advances a fixed eight-phase cycle. SampleReport
    # serializes decimal vectors with six significant digits.
    samples = {}
    for field, phase in (("currentJitterPixels", 119), ("previousJitterPixels", 118)):
        values = post.get(field)
        require(type(values) is list and len(values) == 2 and
                all(number(value) == float(format(float(target), ".6g"))
                    for value, target in zip(values, jitter(phase), strict=True)) and
                diagnostics["postProcessActualExecution"].get(field) == values,
                "Unexpected temporal phase or inconsistent " + field)
        samples[field] = list(values)
    return samples


def check_post(exe, diagnostics, passes, exposure, meta, nick, mode):
    post = exe["postProcess"]
    auto = mode == "auto"
    bloom = nick == "gorge"
    expect(post, antiAliasingMode="taa", exposureMode=meta["exposureMode"], exposureRequested=True,
           exposurePipelineReady=True, exposureInputsReady=True, exposureHistogramPassCount=2 if auto else 0,
           exposureAdaptationPassCount=1, exposureProbeRequested=False, exposureProbeReady=False,
           bloomPassCount=int(bloom), bloomExposureStateHash=exposure if bloom else 0,
           taaPassCount=1, toneMappingPassCount=1, colorGradingPassCount=1, fxaaPassCount=0,
           inputColorDomain="scene-linear-hdr", storedOutputColorDomain="display-encoded-ldr",
           hdrInputReady=True, encodedOutputReady=True)
    require(post["finalOutputFormat"] in ("bgra8-unorm", "rgba8-unorm"), "Unexpected final format")
    expect(diagnostics["postProcessActualExecution"], **post)
    names = ["ExposureHistogramClear", "ExposureHistogramBuild"] if auto else []
    names += ["ExposureAdaptation", "TAAResolve"]
    if bloom:
        names += ["BloomExtract", "BloomDownsample1", "BloomDownsample2", "BloomCompositePyramid"]
    names += ["ToneMapping", "DisplayResponseReadback", "ColorGrading"]
    require(passes[2] == names and sum(v.count("DisplayResponseReadback") for v in passes.values()) == 1,
            "Wrong display readback owner or post-processing order")


def verify_report(report, meta, nick, mode, api, frozen, run, stem):
    import joint_run as joint
    name = NAMES[nick]
    asset, _, _, (visible, opaque, transparent) = scene.SCENES[name]
    frame = uint(report, "presentedFrameSequence", minimum=120)
    expect(report, schemaId="RVX.SampleReport", validationRunId=run, sampleName=name, quality="high",
           requestedBackend=api, backend=api, renderPath="direct", requestedRenderPath="direct",
           actualRenderPath="direct", showcaseProfile="realtime", assetId=asset, screenshotPath=str(stem)+".ppm",
           assetLoaded=True, diagnostics=True, fallbackReasons=[], width=WIDTH, height=HEIGHT,
           submittedFrameSequence=frame, **{"pass":True})
    require(report.get("showcaseTour", False) is False, "Non-Hero trajectory")
    expect(report["readiness"], waitRequested=True, ready=True, timeoutMs=1200000 if nick == "bistro" else 120000,
           minimumFrames=120, maximumFrames=2400)
    package = scene.BIN/"Assets"/matrix.PACKAGES[name]
    catalog, manifest = package/"catalog.json", package/"renderverse-samples.json"
    expect(report["runtimeComposition"], runtimeOnlyComposition=True, cookedShaderProvider=True,
           cookedResourcePolicy=True, qualifiedCookedShaderProvider=True, sourceShaderFallbackEnabled=False,
           cookedResourceRoot=str(package), cookedShaderRoot=str(FIXTURES/history.BACKENDS[api]))
    matrix.asset_location(report, str(catalog), declared_root=str(package), manifest=str(manifest))
    assets = history.check_assets(report, package)
    def content(path):
        return checked_bytes(path, frozen["packages"][path.relative_to(scene.BUILD).as_posix()])
    require(set(assets) == {a["id"] for a in parse(content(catalog))["assets"]}, "Incomplete asset set")
    raw = content(manifest)
    doc = parse(raw)
    config, = (s for s in doc["samples"] if s["id"] == name)
    camera, = (c for c in config["cameraBookmarks"] if c["id"] == "hero")
    fixed = matrix.read_fixed_time(doc, name)
    view = report["visualContractReceipt"]
    expect(view, satisfied=True, captureTick=120, captureCarryingFrameSequence=frame, cameraBookmarkId="hero",
           requestedPipeline="deferred", observedPipeline="deferred", quality="high", fixedTimeNumerator=1,
           fixedTimeDenominator=60, manifestContentSha256=digest(raw), deterministicSeed=fixed["deterministicSeed"])
    exe, d = view["renderExecutionReceipt"], report["renderDiagnostics"]
    expect(exe, backend=api)
    expect(exe["build"], sourceCommit=frozen["commit"], preset=matrix.PRESET)
    expect(exe["frameIdentity"], frameSequence=frame, sceneRevision=uint(view,"captureSceneRevision",minimum=1),
           configurationRevision=uint(view,"captureConfigurationRevision",minimum=1),
           surfaceGeneration=uint(view,"captureSurfaceGeneration",minimum=1))
    expect(exe["viewIdentity"], role="main", subViewIndex=0, sceneRuntimeId=uint(view,"captureSceneRuntimeId",minimum=1),
           cameraEntityPacked=uint(view,"captureCameraEntityPacked",minimum=1))
    expect(exe["deferredOpaque"], available=True, status="completed")
    require(0 < uint(exe["deferredOpaque"], "executedPacketCount") <= opaque and
            exe["deferredOpaque"]["executedPacketCount"] <= uint(exe["deferredOpaque"], "plannedPacketCount"),
            "Missing actual Deferred work")
    expect(d, completedPresentedFrameSequence=frame, renderSceneFrameSequence=frame,
           engineRequiredSceneRevision=view["captureSceneRevision"], renderSceneRequiredRevision=view["captureSceneRevision"],
           engineRequiredSceneFrameSequence=frame,
           activeCameraIdentity=view["captureCameraEntityPacked"], renderPolicyRequestFrameSequence=frame,
           renderPolicyPlanFrameSequence=frame, renderPolicyReportFrameSequence=frame, nativeValidationEnabled=True,
           nativeValidationAvailable=True, nativeValidationReadComplete=True, nativeValidationWarningCount=0,
           nativeValidationErrorCount=0, nativeValidationCorruptionCount=0, textureIBLEnabled=True,
           opaqueMaterialBindingsAvailable=True, opaqueMaterialBindingCount=opaque,
           visibleObjectCount=visible, sceneGIRequest="diffuse", sceneGISamples=1, litReflectionRays=0,
           **dict.fromkeys(history.NO_LOSS, 0), **dict.fromkeys((*history.STAGED, *history.EXECUTED), transparent))
    require(not any(k in d for k in ("workBudget", "shutdownWorkBudget", "gpuSceneBudget", "geometrySurfaces",
                                     "sceneGISamplingFlags", "sceneGIAdaptiveMode", "sceneGIRadianceMode",
                                     "sceneGISurfaceMode", "pointBounce")), "Unexpected diagnostic variant")
    joint.opaque_lane(d, opaque, False)
    materials = bindings.materials(report)
    passes = scene.owners(exe, d, frame, nick != "gorge")
    require(("TransparentSortedAndAdditive" in passes[11]) == bool(transparent), "Wrong transparent work")
    if nick == "gorge":
        require("ObjectVelocityPass" in passes[4] and "RiverSurface" in passes[6] and
                uint(d,"vegetationVelocityDraws",minimum=1), "Missing live Gorge passes")
    # A native single capture has one counter source. Do not claim a second independent readback.
    gi_owner, = (f for f in exe["features"] if f["featureId"] == 13)
    observation = {k:d[k] for k in ("sceneGIRequest","sceneGISamples","sceneGI")}
    observation.update(diffuseGIFeatureId=gi_owner["featureId"], presentedFrameSequence=frame)
    work = scene.counters(d, observation, name, "diffuse", 1, frame, exe["lighting"])
    identity = scene.check_history(exe, d, frame)
    exposure = validate_metadata(meta, nick, mode, frame, identity)
    check_post(exe, d, passes, identity, meta, nick, mode)
    jitter = presented_jitter(exe["postProcess"], d)
    return dict(frame=frame, metadata=meta, exposure=exposure, materials=materials, work=work, assets=assets,
                jitter=jitter,
                graph={str(k):v for k,v in passes.items()}, draws=history.draw_identity(report),
                view=exe["viewIdentity"], frameIdentity=exe["frameIdentity"], lighting=exe["lighting"],
                profileHash=uint(exe,"profileHash",minimum=1), camera=camera, fixedTime=fixed,
                finalOutputFormat=exe["postProcess"]["finalOutputFormat"])


def distribution(rgb):
    require(rgb.dtype == np.uint8 and rgb.ndim == 3 and rgb.shape[2] == 3, "Invalid RGB8")
    pixels = rgb.reshape(-1, 3)
    peak, low = pixels.max(axis=1), pixels.min(axis=1)
    require(np.any(pixels.min(axis=0) != pixels.max(axis=0)), "Uniform display capture")
    return dict(pixels=len(pixels), meanRGB=pixels.mean(axis=0).tolist(), any255=int((peak==255).sum()),
                all255=int((low==255).sum()), anyZero=int((low==0).sum()), black=int((peak==0).sum()),
                meanChromaRange=float((peak-low).mean()))


def inspect(prefix,nick,mode,api,frozen):
    source = paths(prefix,nick,mode,api)
    return inspect_files(source, nick, mode, api, frozen, arguments(source[2],nick,mode,api))


def inspect_files(source,nick,mode,api,frozen,requested):
    import joint_run as joint
    key, root, stem, run = source
    require(re.fullmatch("[A-Za-z0-9-]+",key) and root==scene.CAPTURES/key and
            stem==root/(NAMES[nick]+"-deferred") and run==key+"-"+stem.name, "Wrong capture path")
    require(root.resolve(strict=True) == root, "Redirected capture directory")
    suffixes = (".json", "-native.json", ".log", ".ppm", "-display.json", "-display.hdr16", "-display.tone8")
    require({p.name for p in root.iterdir()} == {"launch.json", *(stem.name+k for k in suffixes)},
            "Missing or unexpected capture artifacts")
    raw = {k:checked_bytes(root/(stem.name+k)) for k in suffixes[:5]}
    logged = checked_bytes(root/"launch.json")
    receipt = parse(logged)
    settings, _ = joint.make_environment(run, api, frozen["commit"], stem)
    expect(receipt, runId=run, executable=str(scene.EXE), executableSha256=frozen["host"], environment=settings,
           arguments=requested, exitCode=0)
    require(set(receipt) == {"runId","executable","executableSha256","environment","arguments","exitCode",
                             "start","end","elapsedNs"}, "Unknown launch receipt fields")
    start, end = (datetime.fromisoformat(receipt[k]) for k in ("start", "end"))
    require(start.utcoffset() == end.utcoffset() == timedelta(0) and start < end and
            abs((end-start).total_seconds()-uint(receipt,"elapsedNs",minimum=1)/1e9) < 1, "Wrong launch interval")
    text = raw[".log"].decode("utf-8-sig","replace")
    scene.check_log(text,api)
    require(matrix.check_log(stem.with_suffix(".log")) == digest(raw[".log"]) and
            not any(k in text for k in ("RVX_SCENE_GI_GRAPHICS_ONLY", "RVX_Q56_", "RVX_LINEAR_", "RVX_CAM_FRAME")),
            "Mixed launch mode or log drift")
    scene.check_native(parse(raw["-native.json"]),api)
    metadata = parse(raw["-display.json"])
    detail = verify_report(parse(raw[".json"]), metadata, nick, mode, api, frozen, run, stem)
    diagnostics = transport_cost.path_messages(text, detail["frame"], detail["frame"])
    require(not diagnostics["reportedTruncations"], "GI path truncation")
    hashes = {stem.name+k:digest(v) for k,v in raw.items()}
    hashes["launch.json"] = digest(logged)
    hashes[stem.name+"-display.hdr16"] = metadata["hdrSha256"]
    hashes[stem.name+"-display.tone8"] = metadata["toneSha256"]
    hdr, tone = raw_buffers(root, stem.name, metadata)
    final = scene.image_bytes(stem.with_suffix(".ppm"), hashes[stem.name+".ppm"]).reshape(HEIGHT,WIDTH,3)
    sampled = audit_points(hdr, tone, metadata, detail["exposure"])
    return dict(runId=key, backend=api, scene=NAMES[nick], mode=mode, start=receipt["start"], end=receipt["end"],
                files=hashes, tone=distribution(tone), final=distribution(final), sampled=sampled,
                pathDiagnostics=diagnostics, **detail)


def replay(ledger,prefix,nick,mode,api,frozen):
    key, path = checked_task(ledger,prefix,nick,mode,api)
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    entry, = (t for t in feature["verification"] if t["id"] == key)
    proof, = (t for t in feature["evidence"] if t["verificationId"] == key)
    expect(proof, command=entry["command"], artifact=entry["expectedArtifact"])
    saved = parse(checked_bytes(path, proof["artifactSha256"]))
    expect(saved, schema="RVX.DisplayLaunch.v1", prefix=prefix, product=frozen, evidenceComplete=True,
           diagnosticOnly=True, visualApproval=False, performanceQualification=False, errors=[])
    state = inspect(prefix,nick,mode,api,frozen)
    require(bindings.fingerprint(state) == bindings.fingerprint(saved["observation"]), "Display evidence drift: "+key)
    passed = state["sampled"]["passed"]
    expect(saved, passed=passed)
    expect(proof, exitCode=0 if passed else 1, result="passed" if passed else "failed")
    return state


def delta(a,b):
    require(a.shape == b.shape and a.ndim == 3 and a.shape[2] == 3 and a.dtype == b.dtype == np.uint8,
            "Incompatible RGB8 comparison")
    change = b.astype(np.int16)-a
    worst = np.abs(change).max(axis=2)
    h,w = worst.shape
    require(h % 4 == w % 4 == 0, "Expected complete image quadrants")
    tiles = worst.reshape(4,h//4,4,w//4).mean(axis=(1,3))
    return dict(differentPixels=int(np.count_nonzero(worst)), maxChannel=int(worst.max()),
                meanAbsRGB=float(np.abs(change).mean()), signedRGB=change.mean(axis=(0,1)).tolist(),
                p99MaxChannel=int(np.percentile(worst, 99, method="higher")),
                meanMaxChannelByRegion4x4=tiles.tolist())


def inputs(a,b):
    require(a["backend"] == b["backend"] and a["scene"] == b["scene"] and a["mode"] == "reference",
            "Wrong reference pairing")
    work = {k:[v,b["work"][k]] for k,v in a["work"].items() if v != b["work"][k]}
    ea, eb = a["metadata"]["exposureWords"], b["metadata"]["exposureWords"]
    general = {k:a[k] == b[k] for k in ("camera", "fixedTime", "view", "profileHash", "assets", "finalOutputFormat", "jitter")}
    stable_draws = ("activeCameraIdentity", "renderSceneObjectCount", "visibleObjectCount", "opaqueExecutedDrawCount",
                    "directionalShadowDrawCount", "localShadowCasterDrawCount", "transparentOrderHash",
                    *history.STAGED, *history.EXECUTED)
    checks = dict(**general, materialContent=a["materials"]["orderedContentSha256"] == b["materials"]["orderedContentSha256"],
                  submittedWork=all(a["draws"][k] == b["draws"][k] for k in stable_draws),
                  physicalWork=not work, hdr=a["metadata"]["hdrSha256"] == b["metadata"]["hdrSha256"],
                  scaleAndProducer=ea[:2] == eb[:2], exposureValues=ea[:5] == eb[:5],
                  exposureConfiguration=ea[7:] == eb[7:], graph=a["graph"] == b["graph"],
                  outputLayout=a["metadata"]["outputFormat"] == b["metadata"]["outputFormat"],
                  gamma=a["metadata"]["gamma"] == b["metadata"]["gamma"])
    return dict(checks=checks, matched=all(checks.values()), workDifferences=work,
                exposureIdentityExact=ea[5:7] == eb[5:7], allExposureWordsExact=ea == eb,
                materialRevisionsExact=a["materials"]["contentRevisions"] == b["materials"]["contentRevisions"],
                frameSequenceExact=a["frame"] == b["frame"])


def images(state):
    root = scene.CAPTURES/state["runId"]
    stem = state["scene"]+"-deferred"
    meta = state["metadata"]
    tone = checked_bytes(root/(stem+"-display.tone8"), meta["toneSha256"])
    rgb = np.frombuffer(tone, np.uint8).reshape(HEIGHT, WIDTH, 4)[..., :3]
    if meta["outputFormat"] == "bgra8-unorm":
        rgb = rgb[..., ::-1]
    final = scene.image_bytes(root/(stem+".ppm"), state["files"][stem+".ppm"])
    return rgb, final.reshape(HEIGHT,WIDTH,3)


def pair(before, after):
    control = inputs(before,after)
    first, second = images(before), images(after)
    tone, final = (delta(x,y) for x,y in zip(first,second,strict=True))
    reference = after["mode"] == "reference"
    exact = tone["differentPixels"] == final["differentPixels"] == 0
    checked = before["sampled"]["passed"] and after["sampled"]["passed"]
    return dict(reference=before["runId"], trial=after["runId"], mode=after["mode"], inputs=control,
                immediateRGB8=tone, presentedRGB8=final, bothImagesExact=exact, referenceGate=reference,
                exposureScaleRatio=after["exposure"]["scale"]/before["exposure"]["scale"],
                toneSaturatedPixelDelta=after["tone"]["any255"]-before["tone"]["any255"],
                finalSaturatedPixelDelta=after["final"]["any255"]-before["final"]["any255"],
                sameInputCredit=control["matched"] and checked and (not reference or exact),
                passed=checked and (not reference or (control["matched"] and exact)))


def compare(result, ledger, products):
    require(products[A]["host"] == products[B]["host"] and products[A]["packages"] == products[B]["packages"]
            and products[A]["commit"] == products[B]["commit"] and
            all(products[A]["verifiedFixtures"][api] != products[B]["verifiedFixtures"][api] for api in scene.APIS),
            "Expected the same execution host and scenes with distinct shader publications")
    observations = {}
    intervals = []
    for choice in TRIALS:
        state = observations[choice] = replay(ledger, *choice, products[choice[0]])
        intervals.append(tuple(datetime.fromisoformat(state[k]) for k in ("start","end")))
        key = state["runId"]
        label, path = checked_task(ledger,*choice)
        require(label == key, "Changed run identity")
        result["studies"].append(dict(runId=key, sha256=digest(checked_bytes(path)),
            **{k:state[k] for k in ("scene","mode","backend","frame","files","sampled","tone","final","exposure","work")}))
    matrix.validate_intervals(intervals)
    require(len(observations) == len({v["files"]["launch.json"] for v in observations.values()}) == 56,
            "Reused display process")
    for api in scene.APIS:
        for nick in NAMES:
            ref = observations[B,nick,"reference",api]
            result["comparisons"].append(pair(observations[A,nick,"reference",api], ref))
            for mode in MODES[1:]:
                result["comparisons"].append(pair(ref, observations[B,nick,mode,api]))
    pairs = result["comparisons"]
    require(len(pairs) == 48 and sum(p["referenceGate"] for p in pairs) == 8, "Incomplete display comparison")
    result.update(referencePassed=all(p["passed"] for p in pairs if p["referenceGate"]),
                  responsePassed=all(v["sampled"]["passed"] for v in observations.values()),
                  failedPairs=[p["trial"] for p in pairs if not p["passed"]])
    return result["referencePassed"] and result["responsePassed"]


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--prefix", required=True, choices=(A,B))
    cli.add_argument("--scene", choices=NAMES)
    cli.add_argument("--mode", choices=MODES)
    cli.add_argument("--backend", choices=scene.APIS)
    cli.add_argument("--compare", choices=[A])
    cli.add_argument("--output", required=True, type=Path)
    args = cli.parse_args()
    require(Path.cwd() == scene.ROOT, "Wrong repository root")
    choice = args.prefix, args.scene, args.mode, args.backend
    require(all((x is None) == bool(args.compare) for x in choice[1:]), "Mixed invocation")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    key, output = checked_task(ledger,*choice,new=True)
    result = dict(schema="RVX.DisplayComparison.v1" if args.compare else "RVX.DisplayLaunch.v1",
                  prefix=args.prefix, evidenceComplete=False, passed=False, errors=[], diagnosticOnly=True,
                  visualApproval=False, performanceQualification=False, studies=[], comparisons=[],
                  scope="One fixed presentation per process. Sampled immediate tone agreement uses one UNORM code "
                        "per RGB channel. The final screenshot includes grading. Changes are in encoded RGB8. "
                        "Only A/B reference pairs with identical HDR, numeric exposure and checked work may pass "
                        "the exact image gate. Process-local exposure nonces are tracked separately. Other modes "
                        "use their own measured HDR and E/P. No linear energy, visual or speed qualification.")
    try:
        frozen = product(ledger, args.prefix, live=True)
        if args.compare:
            result["products"] = {A:product(ledger,A), B:frozen}
            passed = compare(result, ledger, result["products"])
            require(result["products"][A] == product(ledger,A), "Changed A archive")
        else:
            result["product"] = frozen
            launch(*choice, frozen)
            state = result["observation"] = inspect(*choice, frozen)
            passed = state["sampled"]["passed"]
        require(frozen == product(ledger,args.prefix,live=True), "Product changed during observation")
        result.update(passed=passed, evidenceComplete=True)
    except ERRORS as exc:
        result["errors"].append(f"{type(exc).__name__}: {exc}")
    matrix.write_output(output,result)
    print(key, result["errors"] or result.get("failedPairs") or result["passed"])
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
