"""Private recovery study. Copy the two committed GI candidates and the composite's exact input."""
import argparse
from hashlib import sha256
import importlib.util
import json
from pathlib import Path
import re
import struct
import sys

import numpy as np
import schedule

HERE = Path(__file__).resolve().parent
SPEC = importlib.util.spec_from_file_location("recovery_parent", HERE.parent / "host.py")
parent = importlib.util.module_from_spec(SPEC)
saved = sys.modules.get("events")
try:
    sys.modules["events"] = schedule.events
    SPEC.loader.exec_module(parent)
finally:
    if saved is None:
        sys.modules.pop("events")
    else:
        sys.modules["events"] = saved

ROOT, HOME, EXE = parent.ROOT, parent.HOME, parent.EXE
RUNTIME, RENDER, once = parent.RUNTIME, parent.RENDER, parent.once
SCHEMA = "RVX.Specular.RecoveryHost.v1"
LEGACY_SCHEMA = "RVX.Irradiance.Recovery.v1"
CAPTURE_SCHEMA = "RVX.Irradiance.Recovery.v2"
BEFORE = "IrradianceRecoveryBefore"
PASS = "IrradianceRecoveryReadback"
SWITCH = "RVX_IRRADIANCE_RECOVERY"
HISTORY = (RENDER+"/Private/Features/DiffuseGIHistory.cpp", RENDER, "RVX_RenderComposition",
           "?Commit@DiffuseGIHistory@RVX@@")
RECORDER = (RENDER+"/Private/Features/DiffuseGIFrameRecorder.cpp", RENDER, "RVX_RenderComposition",
            "?Record@DiffuseGIFrameRecorder@RVX@@")
TAA = (RENDER+"/Private/PostProcess/TAA.cpp", RENDER, "RVX_RenderPostProcess", "?RecordResolve@TAA@RVX@@")
UNITS = (*parent.UNITS, HISTORY, RECORDER, TAA)
SOURCES = list(dict.fromkeys([*parent.SOURCES, *schedule.SOURCES, HERE / "HistoryCapture.h",
           Path(__file__).resolve(), ROOT/HISTORY[0], ROOT/RECORDER[0], ROOT/TAA[0],
           RUNTIME/"Features/DiffuseGIHistory.h", RUNTIME/"Features/DiffuseGIFrameRecorder.h",
           ROOT/RENDER/"Include/Render/PostProcess/TAA.h", ROOT/RENDER/"Shaders/PostProcess/TAA.hlsl"]))
LAYOUT = (("candidate","<f2",(360,640,4)), ("depth","<f4",(360,640)),
          ("input","<f2",(360,640,4)), ("output","<f2",(360,640,4)))
SIZE = 360*640*28
check = schedule.check


def composition(text):
    text = parent.composition(text,"Capture.h","std::make_shared<CoatStudy::Capture>(*dependencies.device)")
    anchor = "    if (!EnsureDefaultFeatures(dependencies.pipelineCache))"
    text = once(text, anchor, """    uint32 recoveryMode = 0;
    if (!GetDiffuseGIHistory() || !CoatStudy::ReadSetting("RVX_IRRADIANCE_RECOVERY", recoveryMode) ||
        recoveryMode > 1u)
    {
        Shutdown();
        return false;
    }
    RecoveryStudy::enabled = recoveryMode != 0;
    GetDiffuseGIHistory()->EnableIrradianceRecovery(RecoveryStudy::enabled);
""" + anchor)
    return '#include "Features/DiffuseGIHistory.h"\n' + text


def taa(text):
    anchor = "    m_historyColor[0] = m_device->CreateTexture(colorDesc);"
    text = once(text, anchor, """    // Both ping-pong allocations must be copyable before the requested frame.
    if (m_purpose == TemporalResolvePurpose::DiffuseGI)
        colorDesc.usage = colorDesc.usage | RHITextureUsage::CopySrc;
""" + anchor)
    anchor = "    m_lastResolveStats.inputsReady = true;"
    text = once(text, anchor, """    if (auto shot = RecoveryStudy::pending.load(); shot && m_purpose == TemporalResolvePurpose::DiffuseGI &&
        (environmentHistory || !shot->Bind(*m_device, graph, this, frameInputs.historyIdentity,
            historyColorWrite, historyDepthWrite, output, writeHistoryIndex, m_historyColor[writeHistoryIndex],
            m_historyDepth[writeHistoryIndex], useHistory)))
    {
        RecordUnsupported("Recovery capture cannot bind the GI candidate", &frameInputs);
        return;
    }
""" + anchor)
    anchor = "    m_lastResolveStats.historyCommitted = true;"
    return once(text, anchor, anchor + """
    if (auto shot = RecoveryStudy::pending.load(); shot && m_purpose != TemporalResolvePurpose::OpaqueRefraction)
        shot->Commit(this, m_purpose, identity, m_committedHistoryIndex,
                     m_historyColor[m_committedHistoryIndex], m_historyDepth[m_committedHistoryIndex],
                     m_lastResolveStats);""")


def history(text):
    anchor = "        desc.usage = desc.usage | RHITextureUsage::ShaderResource;"
    text = once(text, anchor, anchor + """
        if (RecoveryStudy::pending.load())
            desc.usage = desc.usage | RHITextureUsage::CopySrc;""")
    anchor = "    m_committedRecording = true;"
    text = once(text, anchor, anchor + """
    if (auto shot = RecoveryStudy::pending.exchange(nullptr)) shot->Present(identity);""")
    for signature in ("Abandon() noexcept", "ReleaseResources()"):
        anchor = "void DiffuseGIHistory::"+signature+"\n{"
        text = once(text, anchor, anchor + """
    if (auto shot = RecoveryStudy::pending.exchange(nullptr)) shot->Cancel();""")
    return text


def recorder(text):
    anchor = "        RenderPassRecordContext historyContext = context;"
    text = once(text, anchor, """        if (m_history->IrradianceRecoveryEnabled() != RecoveryStudy::enabled || !RecoveryStudy::Arm(context))
        {
            failure = "Missing or overlapping recovery capture identity";
            return false;
        }
""" + anchor)
    anchor = "        RGTextureHandle compositeInput = filtered;"
    text = once(text, anchor, """        if (!RecoveryStudy::Record(builder, context, filtered, filtered, m_history->CandidateAge(), true))
        {
            failure = "Recovery capture could not snapshot the unfiltered GI candidate";
            return false;
        }
""" + anchor)
    anchor = "        if (!m_transport->Composite("
    text = once(text, anchor, """        if (!RecoveryStudy::Record(builder, context, filtered, compositeInput, m_history->CandidateAge()))
        {
            failure = "Recovery capture requires exact GI history and composite handles";
            return false;
        }
""" + anchor)
    anchor = "            m_history->FinalizeGraphExecution(m_recording.MatchesExecution(evidence));"
    return once(text, anchor, anchor + """
            if (auto shot = RecoveryStudy::pending.load())
                shot->Finalize(m_recording.MatchesExecution(evidence));""")


def transform(path,text):
    if path == ROOT / schedule.RUNNER:
        return schedule.transform(path,parent.parent.transform(path,text))
    if path == ROOT / schedule.SAMPLE:
        return schedule.transform(path,text)
    hooks = {ROOT / u[0]:fn for u,fn in ((parent.COMPOSITION,composition),(TAA,taa),(HISTORY,history),(RECORDER,recorder))}
    if path not in hooks or "RecoveryStudy::" in text:
        raise ValueError("Expected an original recovery translation unit")
    return '#include "HistoryCapture.h"\n'+hooks[path](text)


def read(folder,frame):
    """Return (stamp, planes) after matching graph, commitment, readback and screenshot evidence."""
    folder = Path(folder)
    stamp = json.loads((folder/"recovery.json").read_bytes())
    doc = json.loads((folder/"sample.json").read_bytes())
    receipt, diag = doc["visualContractReceipt"], doc["renderDiagnostics"]
    execution = receipt["renderExecutionReceipt"]
    pp = diag["postProcessActualExecution"]
    with (folder/"retrace.bin").open("rb") as f:
        key = struct.unpack("<3Q",f.read(24))
    markers = [s for s in (folder/"host.log").read_text("utf8",errors="replace").splitlines() if "RVX_RECOVERY " in s]
    check(stamp["schema"] in (LEGACY_SCHEMA,CAPTURE_SCHEMA) and stamp["backend"] == doc["backend"] and
          key == (stamp["frame"],stamp["request"],stamp["completion"]) and min(key)>0 and
          markers == ["RVX_RECOVERY "+" ".join(map(str,key))] and doc["pass"] and receipt["satisfied"] and
          execution["executionSucceeded"] and execution["presented"] and
          frame == stamp["frame"] == receipt["captureCarryingFrameSequence"] == doc["presentedFrameSequence"] ==
          execution["frameIdentity"]["frameSequence"] == diag["diffuseGIHistoryFrameSequence"] ==
          diag["diffuseGIFrameSequence"] == pp["receiptFrameSequence"] and
          stamp["tick"]+1 == receipt["captureTick"] and stamp["seed"] == receipt["deterministicSeed"],
          "Unbound capture or queue completion")
    check(all(stamp[k] == execution["frameIdentity"][k] for k in ("sceneRevision","configurationRevision","surfaceGeneration"))
          and all(stamp[k] == execution["viewIdentity"][k] for k in ("cameraEntityPacked","sceneRuntimeId"))
          and stamp["cameraCutRevision"] == diag["activeCameraCutRevision"] and stamp["domain"] == "graphics"
          and stamp["historySampled"] == diag["diffuseGIHistorySampled"] and diag["diffuseGIHistoryCommitted"]
          and all(stamp[k] is True for k in ("historyCommitted","retired","presented"))
          and all(stamp[k]>0 for k in ("graph","recordingGeneration","recordEpoch","temporalEpoch","producerExposureHash"))
          and stamp["presentationExposureHash"] == pp["exposureStateContentHash"] != 0
          and stamp["committedIndex"] in (0,1) and 1 <= stamp["age"] <= 17
          and (not stamp["applied"] or stamp["enabled"]), "Inconsistent GI or view identity")
    for k in ("currentJitterPixels","previousJitterPixels"):
        check(np.allclose(stamp[k],pp[k],atol=1.e-6,rtol=0), "Mismatched "+k)
    passes = [p for f in execution["features"] for p in f["graphPassNames"]]
    check(all(passes.count(k)==1 for k in (PASS,"DiffuseGITemporalResolve","DiffuseGIReplacement")) and
          passes.index("DiffuseGITemporalResolve") < passes.index(PASS) < passes.index("DiffuseGIReplacement"),
          "Missing or unordered GI readback")
    if stamp["schema"] == CAPTURE_SCHEMA:
        before = stamp.get("beforeHashes")
        check(isinstance(before,dict) and set(before)=={"candidate","depth","input"} and
              all(before[k]==stamp["fullHashes"][k] for k in before),
              "Recovery modified a full-resolution history or input plane")
        check(passes.count(BEFORE)==1 and passes.index(BEFORE)==passes.index("DiffuseGITemporalResolve")+1 and
              passes.index(BEFORE)<passes.index(PASS) and
              type(stamp.get("beforeSerial")) is int and type(stamp.get("afterSerial")) is int and
              0 <= stamp["beforeSerial"] < stamp["afterSerial"] < 0xffffffff,
              "Missing or unordered pre-filter snapshot")
        middle = passes[passes.index(BEFORE)+1:passes.index(PASS)]
        expected = [f"IrradianceRecovery{step}" for step,duration in ((4,16),(8,8),(16,4))
                    if stamp["enabled"] and stamp["age"]<=duration]
        check(middle == expected and stamp["applied"] == bool(middle) and
              stamp["afterSerial"]-stamp["beforeSerial"] >= len(middle)+1, "Unbracketed recovery dispatch")
    else:
        check(BEFORE not in passes and not {"beforeHashes","beforeSerial","afterSerial"}.intersection(stamp),
              "Mixed legacy and dual-snapshot evidence")
    data = (folder/"recovery.bin").read_bytes()
    check(len(data) == stamp["bytes"] == SIZE and sha256(data).hexdigest() == stamp["sha256"], "Corrupt recovery planes")
    planes, offset = {}, 0
    for name,fmt,shape in LAYOUT:
        values = np.frombuffer(data,fmt,count=int(np.prod(shape)),offset=offset).reshape(shape)
        check(np.isfinite(values).all() and re.fullmatch("[0-9a-f]{64}",stamp["fullHashes"][name]), "Bad "+name)
        planes[name] = values
        offset += values.nbytes
    check(offset == len(data) and (stamp["applied"] or
          (stamp["fullHashes"]["input"] == stamp["fullHashes"]["output"] and
           planes["input"].tobytes() == planes["output"].tobytes())), "Unfiltered input/output mismatch")
    return stamp,planes


def main(tag):
    includes = {u[0]:[HERE.parent,RUNTIME] for u in UNITS}
    includes[parent.COMPOSITION[0]].append(parent.parent.PROOF)
    includes[schedule.RUNNER] = [ROOT/"Samples/Common/Private"]
    includes[schedule.SAMPLE] = [ROOT/"Samples/RenderVerseSamples"]
    parent.build_host(tag,base=HOME,image_stem=Path(EXE).stem,schema=SCHEMA,unit_suffix="recovery",
                      replacements=UNITS,source_transform=transform,include_dir=HERE,
                      source_files=SOURCES,extra_includes=includes)


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    main(**vars(cli.parse_args()))
