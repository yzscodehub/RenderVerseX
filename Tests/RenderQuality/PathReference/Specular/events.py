"""Private event overlays. Apply to the Hybrid runner and untouched authored sample."""
import importlib.util
import json
from pathlib import Path
import re
import struct

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
_station = importlib.util.spec_from_file_location("room_sensor", HERE/"station.py")
station = importlib.util.module_from_spec(_station)
_station.loader.exec_module(station)
RUNNER = "Samples/Common/Private/SampleRunner.cpp"
SAMPLE = "Samples/RenderVerseSamples/Scenes/AuthoredLivingRoomSample.cpp"
UNITS = ((SAMPLE, "Samples/RenderVerseSamples", "RVX_Gfx25SampleScenarios",
          "?Setup@AuthoredLivingRoomSample@RVX@@"),)
TOUR = ROOT / "Samples/RenderVerseSamples/Showcases/LivingRoom/Scene.json"
SOURCES = [Path(__file__).resolve(), HERE / "station.py", HERE / "ObjectEvent.h", (ROOT / SAMPLE).with_suffix(".h"),
           ROOT / "Samples/Common/Private/SampleRenderQualityDiagnostics.cpp"]


def once(text, anchor, replacement):
    if text.count(anchor) != 1:
        raise ValueError("Unexpected private event anchor: " + anchor)
    return text.replace(anchor, replacement)


def sample(text):
    anchor = ("bool AuthoredLivingRoomSample::BeginDeterministicEpoch(SampleContext& context, std::string& error)\n"
              "{\n    m_motionTick = m_lightUpdates = 0;")
    text = once(text, anchor, anchor + """
    CoatEvent::objectTick = 0;
    CoatEvent::objectEpoch = CoatEvent::objectEnabled;""")
    anchor = "    if (!m_failure.empty()) return;"
    text = once(text, anchor, anchor + """
    if (CoatEvent::objectEpoch && ++CoatEvent::objectTick == 118u &&
        !CoatEvent::MoveTable(m_scene, context.scene))
    {
        m_failure = "Missing or stale authored table entity";
        return;
    }""")
    return once(text, "HasSampleRoomGISsrCaptureEvidence(diagnostics, gi.frameSequence)",
                "CoatEvent::CaptureEvidence(diagnostics, gi.frameSequence)")


def runner(text):
    anchor = "namespace RVX\n{"
    text = once(text, anchor, anchor + """
    // Keep the concrete diagnostics on the host side of the sample boundary.
    bool CoatEvent::CaptureEvidence(const SampleRenderDiagnostics& d, uint64 frame)
    {
        if (!resetCapture)
            return HasSampleRoomGISsrCaptureEvidence(d, frame);
        return HasSampleRoomGISsrWarmupEvidence(d) && d.presentedSSRTrace.ExecutedFor(frame) &&
            d.diffuseGIHits && d.diffuseGIHits <= d.diffuseGIRays && d.diffuseGIFrameSequence == frame &&
            d.diffuseGIHistoryFrameSequence == frame && !d.diffuseGIHistorySampled && d.diffuseGIHistoryCommitted;
    }
""")
    anchor = "        if (options.showcaseTour || !hybridRequested.empty() || !hybridHold.empty())"
    text = once(text, anchor, r'''        const auto coatEvent = ReadEnvironmentString("RVX_COAT_EVENT");
        const bool coatCamera = coatEvent == "cut" || coatEvent == "mark";
        const bool coatObject = coatEvent == "object";
        if (!coatEvent.empty() && ((!coatCamera && !coatObject) || !hybridHold.empty() ||
            options.showcaseTour != coatCamera || !options.common.smoke || !options.waitReady ||
            options.common.screenshotPath.empty() || !options.common.diagnostics ||
            options.renderPath != SampleRenderPath::Direct || options.qualityTier != SampleQualityTier::High ||
            options.pipelineRecipe != SamplePipelineRecipe::DeferredQuality ||
            (coatCamera && hybridRequested.empty()) || (coatObject && hybridDeclared != 120u)))
        {
            std::cerr << "Invalid private coat event controls\n";
            return 2;
        }
        if (coatObject || options.showcaseTour || !hybridRequested.empty() || !hybridHold.empty())''')
    text = once(text, 'if (!options.showcaseTour || options.sampleId != "authored-living-room" ||',
                'if ((!options.showcaseTour && !coatObject) || options.sampleId != "authored-living-room" ||')
    anchor = "                hybridEnd > hybridDeclared || hybridEnd + 7u < hybridDeclared ||"
    text = once(text, anchor, anchor + """
                (coatObject && hybridEnd < 117u) ||
                (coatCamera && (hybridEnd < 118u || (hybridDeclared == 360u && hybridEnd != 360u))) ||""")
    anchor = "        const SampleShowcaseDefinition* showcaseTour = nullptr;"
    text = once(text, anchor, """        CoatEvent::objectEnabled = coatObject;
        CoatEvent::resetCapture = !coatEvent.empty() && hybridEnd == 118u;
        uint64 coatPreviousScene = 0, coatPreviousCut = 0, coatPreviousFrame = 0;
""" + anchor)
    anchor = "                const uint64 hybridPose = hybridHold.empty() ? hybridTick : hybridEnd;"
    text = once(text, anchor, """                const bool coatJump = coatCamera && hybridTick == 118u;
                const uint64 hybridPose = coatCamera
                    ? ((coatEvent == "cut" && hybridTick < 118u) ? (hybridDeclared == 120u ? 360u : 120u) : hybridDeclared)
                    : (hybridHold.empty() ? hybridTick : hybridEnd);
                const auto coatPrior = coatCamera ? cameras->GetCamera(camera) : std::nullopt;
                if (coatJump) markCut = true;""")
    anchor = "                if (showcaseTour && (hybridTick == 1u || hybridTick == hybridEnd))"
    text = once(text, anchor, """                if (showcaseTour && (hybridTick == 1u || hybridTick == hybridEnd ||
                    (coatCamera && hybridTick >= 117u && hybridTick <= 119u)))""")
    anchor = "                    const nlohmann::json hybridStamp{"
    text = once(text, anchor, r'''                    if (coatCamera)
                    {
                        const auto after = cameras->GetCamera(camera);
                        if (!coatPrior || !after || after->cutRevision != coatPrior->cutRevision + uint64(coatJump))
                        {
                            outError = "Unverified camera cut revision";
                            return false;
                        }
                        const nlohmann::json eventStamp{
                            {"mode",coatEvent},{"declaredTick",hybridDeclared},{"tick",hybridTick},
                            {"evaluatedTick",hybridPose},{"position",{position.x,position.y,position.z}},
                            {"target",{target.x,target.y,target.z}},{"cutBefore",coatPrior->cutRevision},
                            {"cutAfter",after->cutRevision}};
                        std::cout << ("RVX_COAT_CAMERA " + eventStamp.dump() + "\n") << std::flush;
                    }
                    else
                    {
''' + anchor)
    anchor = '                    std::cout << ("RVX_HYBRID_CAMERA " + hybridStamp.dump() + "\\n") << std::flush;'
    text = once(text, anchor, anchor + "\n                    }")
    anchor = "                    const bool roomGISsrCapture = options.roomGISsr && captureQueued &&"
    text = once(text, anchor, r'''                    if (!coatEvent.empty() && deterministicEpochActive && deterministicTick > 0)
                    {
                        const auto accepted = engine.GetRenderRuntimeDiagnostics();
                        const auto& executed = diagnostics.frameFeatures.executionReceipt;
                        const auto& id = executed.frameIdentity;
                        const bool change = deterministicTick == 118u;
                        if (!accepted.available || !executed.presented || !executed.executionSucceeded ||
                            !id.IsValid() || id.frameSequence != diagnostics.lastPresentedFrameSequence ||
                            id.frameSequence != accepted.requiredSceneFrameSequence ||
                            id.sceneRevision != accepted.requiredSceneRevision ||
                            (coatPreviousFrame && (id.frameSequence != coatPreviousFrame + 1 ||
                                accepted.cameraCutRevision != coatPreviousCut + uint64(change && coatCamera) ||
                                (change && coatObject ? id.sceneRevision <= coatPreviousScene :
                                 coatObject && deterministicTick == 119u ? id.sceneRevision < coatPreviousScene :
                                                                          id.sceneRevision != coatPreviousScene))))
                        {
                            error = "Coat event lost its presented frame, scene revision or camera cut";
                            engine.RequestShutdown();
                            break;
                        }
                        // The primitive snapshot compares previousWorldTransform as well as
                        // worldTransform. Settling that value can publish a second scene delta.
                        if (coatObject && deterministicTick == 119u && hybridEnd == 119u)
                            CoatEvent::resetCapture = id.sceneRevision != coatPreviousScene;
                        coatPreviousScene = id.sceneRevision;
                        coatPreviousCut = accepted.cameraCutRevision;
                        coatPreviousFrame = id.frameSequence;
                        if (deterministicTick == 1u || (deterministicTick >= 117u && deterministicTick <= 119u) ||
                            deterministicTick == hybridEnd)
                        {
                            const nlohmann::json stamp{{"mode",coatEvent},{"tick",deterministicTick},
                                {"frame",id.frameSequence},{"sceneRevision",id.sceneRevision},
                                {"cameraCutRevision",accepted.cameraCutRevision}};
                            std::cout << ("RVX_COAT_FRAME " + stamp.dump() + "\n") << std::flush;
                        }
                    }
''' + anchor)
    return once(text, "HasSampleRoomGISsrCaptureEvidence(frameReadinessDiagnostics, target)",
                "CoatEvent::CaptureEvidence(frameReadinessDiagnostics, target)")


def transform(path, text):
    if path not in (ROOT / RUNNER, ROOT / SAMPLE) or "CoatEvent::" in text:
        raise ValueError("Expected a single uninstrumented event input")
    return '#include "ObjectEvent.h"\n' + (runner(text) if path == ROOT / RUNNER else sample(text))


def check(valid, message):
    if not valid:
        raise ValueError(message)


def pose(camera, tour, key):
    import numpy as np
    eye, target = (np.array(camera[k], dtype=np.float64) for k in ("position", "target"))
    if key:
        a,b = next((a,b) for a,b in zip(tour,tour[1:]) if a["tick"] <= key < b["tick"])
        phase = (key-a["tick"])/(b["tick"]-a["tick"])
        w = phase*phase*(3-2*phase)
        for value,field in ((eye,"cameraOffset"), (target,"targetOffset")):
            value += (1-w)*np.array(a[field]) + w*np.array(b[field])
    forward = target-eye
    forward /= np.linalg.norm(forward)
    right = np.cross(forward, [0,1,0])
    right /= np.linalg.norm(right)
    focal = 1/np.tan(np.deg2rad(camera["verticalFieldOfViewDegrees"])/2)
    near,far = camera["nearPlane"],camera["farPlane"]
    rows = np.array([right*focal*1440/2560, np.cross(right,forward)*focal, forward*far/(far-near), forward])
    matrix = np.column_stack((rows,-rows@eye))
    matrix[2,3] -= near*far/(far-near)
    return eye,target,matrix


JITTER = ((0,-1/6),(-1/4,1/6),(1/4,-7/18),(-3/8,-1/18),
          (1/8,5/18),(-1/8,-5/18),(3/8,1/18),(-7/16,7/18))
RECORD = struct.Struct("<QQ16f16f4f4I")


def verify(folder, frame, tick, seed, event):
    """Bind the applied pose and presented revision to every deterministic journal sample."""
    import numpy as np
    folder = Path(folder)
    check((event in ("mark","cut") and tick in (118,119,120,360)) or
          (event == "object" and tick in (117,118,119,120)), "Unexpected event endpoint")
    doc = json.loads((folder / "sample.json").read_bytes())
    v,d = doc["visualContractReceipt"],doc["renderDiagnostics"]
    package = station.archived_room(folder, doc["assetRoot"])
    manifest = json.loads((package / "renderverse-samples.json").read_bytes())
    room, = [s for s in manifest["samples"] if s["id"] == "authored-living-room"]
    camera, = [b for b in room["cameraBookmarks"] if b["id"] == "hero"]
    tour = json.loads(TOUR.read_bytes())["tour"]
    log = (folder / "host.log").read_text("utf8",errors="replace")
    def stamps(kind):
        return [json.loads(s) for s in re.findall(r"RVX_COAT_"+kind+r" (\{[^\r\n]*\})",log)]
    frames, cameras, objects = (stamps(k) for k in ("FRAME","CAMERA","OBJECT"))
    ticks = sorted({n for n in (1,117,118,119,tick) if n <= tick})
    moving = event != "object"
    check([s["tick"] for s in frames] == ticks and [s["tick"] for s in cameras] == (ticks if moving else [])
          and len(objects) == int(not moving and tick >= 118), "Missing or duplicate event stamps")
    check(v["captureTick"] == tick and v["deterministicSeed"] == seed and
          doc["presentedFrameSequence"] == v["captureCarryingFrameSequence"] == frame and
          frames[-1]["sceneRevision"] == v["captureSceneRevision"] == d["renderSceneAppliedRevision"] ==
          d["renderSceneRequiredRevision"] and frames[-1]["cameraCutRevision"] == d["activeCameraCutRevision"],
          "Stale presented event")
    for i,s in enumerate(frames):
        n = s["tick"]
        check(s["mode"] == event and s["frame"] == frame-tick+n and s["sceneRevision"] > 0 and
              s["cameraCutRevision"] == frames[0]["cameraCutRevision"]+int(moving and n >= 118),
              "Unbound cut or frame sequence")
        if i:
            delta = s["sceneRevision"]-frames[i-1]["sceneRevision"]
            check((delta > 0 if n == 118 else delta >= 0) if not moving and n in (118,119)
                  else delta == 0, "Unexpected event scene revision")
    if objects:
        obj, = objects
        entities = obj["entities"]
        check(obj["tick"] == 118 and obj["delta"] == [0,0,.8] and
              [s["mesh"] for s in entities] == list(range(58,65)) and len({s["entity"] for s in entities}) == 7 and
              all(s["revisionAfter"] == s["revisionBefore"]+1 and
                  np.allclose(np.subtract(s["after"],s["before"]),obj["delta"],rtol=0,atol=1e-6)
                  for s in entities), "Invalid table movement")
    records = list(RECORD.iter_unpack((folder / "camera.bin").read_bytes()))
    end, = [i+1 for i,r in enumerate(records) if r[0] == frame]
    check(end >= tick, "Incomplete deterministic interval")
    track = records[end-tick:end]
    declared = 360 if tick == 360 else 120
    poses = {k:pose(camera, tour, k) for k in (0,120,360)}
    for n,row in enumerate(track, 1):
        key = 0 if not moving else (480-declared if event == "cut" and n < 118 else declared)
        eye,target,base = poses[key]
        phase = (n-118 if moving and n >= 118 else n-1) % 8
        expected = base.copy()
        expected[:2] -= (np.array(JITTER[phase])/[1280,720])[:,None]*base[3]
        vp,inv = (np.array(row[i:i+16]).reshape(4,4).T for i in (2,18))
        check(row[:2] == (frame-tick+n,n-1) and row[37:] == (1000,2560,1440,4,((n-1)^(seed*0x9e3779b9))&0xffffffff)
              and np.max(np.abs(vp@inv-np.eye(4))) < .0005 and np.max(np.abs(vp-expected)) < .000012 and
              np.max(np.abs(row[34:37]-eye)) < .000002, f"Invalid event camera matrix at tick {n}")
        if moving and n in ticks:
            index = ticks.index(n)
            stamp = cameras[index]
            check(stamp["declaredTick"] == declared and stamp["mode"] == event and stamp["evaluatedTick"] == key
                  and stamp["cutBefore"]+int(n == 118) == stamp["cutAfter"] == frames[index]["cameraCutRevision"]
                  and np.max(np.abs(stamp["position"]-eye)) < .000002 and np.max(np.abs(stamp["target"]-target)) < .000002,
                  "Unexpected event camera control")
    return dict(eye=list(track[-1][34:37]), travel=float(np.linalg.norm(np.subtract(track[-1][34:37],track[0][34:37]))),
                vp=list(track[-1][2:18]),inverse=list(track[-1][18:34]), stamps=cameras, frames=frames, objects=objects)
