"""Find the first divergence through the four real GPU irradiance stages of a 120-tick tour."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import re
import struct

import numpy as np

import history_host as common
import schedule

HERE = Path(__file__).resolve().parent
ROOT,HOME,EXE,RENDER = common.ROOT, common.HOME, common.EXE, common.RENDER
parent,once,check = common.parent, common.once, common.check
TRANSPORT = (RENDER+"/Private/RayTracing/DiffuseGI.cpp", RENDER,"RVX_RenderRayTracing","?Record@DiffuseGI@RVX@@")
SCHEMA = "RVX.Specular.DriftHost.v1"
REPORT = "RVX.Irradiance.Drift.v1"
PASS = "IrradianceDriftReadback"
UNITS = (*common.UNITS,TRANSPORT)
SOURCES = list(dict.fromkeys([*common.SOURCES,Path(__file__).resolve(),HERE/"DriftCapture.h",ROOT/TRANSPORT[0]]))


def recorder(text):
    anchor = "        RenderPassRecordContext historyContext = context;"
    text = once(text,anchor,"""        if (m_history->IrradianceRecoveryEnabled()!=DriftStudy::enabled ||
            !DriftStudy::Arm(context,irradiance,spatial))
        {
            failure = "Unbound GI drift capture";
            return false;
        }
"""+anchor)
    anchor = "        RGTextureHandle compositeInput = filtered;"
    text = once(text,anchor,"""        if (!DriftStudy::Record(builder,context,m_history->CandidateAge()))
        {
            failure = "Missing GI drift inputs";
            return false;
        }
"""+anchor)
    anchor = "            m_history->FinalizeGraphExecution(m_recording.MatchesExecution(evidence));"
    return once(text,anchor,anchor+"""
            if (auto shot = DriftStudy::pending.load())
                shot->Finalize(m_recording.MatchesExecution(evidence));""")


def transform(path,text):
    if "DriftStudy::" in text:
        raise ValueError("Repeated measurement overlay")
    if path == ROOT/schedule.RUNNER:
        result = common.transform(path,text)
        anchor = "                        deterministicEpochActive = true;"
        return '#define RVX_DRIFT_EPOCH_ONLY 1\n#include "DriftCapture.h"\n'+once(
            result,anchor,anchor+"\n                        DriftStudy::epoch.store(true);")
    if path == ROOT/schedule.SAMPLE:
        return common.transform(path,text)
    if path == ROOT/parent.COMPOSITION[0]:
        result = once(common.composition(text),"recoveryMode > 1u)","recoveryMode > 1u || !DriftStudy::Configure())")
    elif path == ROOT/TRANSPORT[0]:
        anchor = '        desc.debugName="DiffuseGIPreExposedIrradiance";'
        result = once(text, anchor, '        desc.usage = desc.usage | RHITextureUsage::CopySrc;\n'+anchor)
        result = once(result,"if (pass.copyable) desc.usage","if (pass.copyable || step == 2) desc.usage")
    elif path == ROOT/common.RECORDER[0]:
        result = recorder(text)
    elif path == ROOT/common.HISTORY[0]:
        result = common.history(text)
        anchor = "    RGTextureHandle resolved;"
        result = once(result,anchor,"""    if (auto shot = DriftStudy::pending.load(); shot && DriftStudy::reset119 && shot->tick==119u)
    {
        shot->forced = true;
        inputs.historyAvailable = false;
        inputs.historyResetReasons |= RenderHistoryResetReason::HistoryUnavailable;
    }
"""+anchor)
    elif path == ROOT/common.TAA[0]:
        anchor = "            constants.previousDepthProjection = data.reprojection.previousDepthProjection;"
        result = once(common.taa(text),anchor,anchor+"""
            if (auto shot = DriftStudy::pending.load(); shot && m_purpose==TemporalResolvePurpose::DiffuseGI &&
                !shot->Upload(this,data.historyIdentity,data.currentColor,constants))
            {
                context.MarkExecutionFailed("Unmatched GI constants");
                return;
            }""")
    else:
        raise ValueError("Unexpected drift compilation unit")
    return '#include "DriftCapture.h"\n'+result.replace("RecoveryStudy::","DriftStudy::")


def validate_rows(rows,last,reset):
    check(len(rows)==120, "Incomplete time domain")
    prev = 0
    for tick,row in enumerate(rows,1):
        forces = reset and tick==119
        sampled = tick!=1 and not forces
        age = min(17,tick-118 if reset and tick>=119 else tick)
        check((row["tick"],row["frame"])==(tick,last-120+tick) and row["completion"]>prev and
              row["age"]==age and row["forced"] is forces and row["historySampled"] is sampled and
              bool(row["resetReasons"])!=sampled and bool(row["request"])==(tick==120),
              "Wrong frame or reset at "+str(tick))
        prev = row["completion"]
        check(row["presented"] and row["retired"] and row["committedIndex"] in (0,1) and
              all(row[k]>0 for k in ("graph","recordingGeneration","sceneRevision","configurationRevision",
                                      "surfaceGeneration","cameraCutRevision","temporalEpoch",
                                      "producerExposureHash","presentationExposureHash")) and
              len(row["serial"])==5 and sorted(set(row["serial"]))==row["serial"],
              "Failed submission identity or graph ordering")
        hashes=row["hashes"]
        check(set(hashes)=={"raw","spatial2","depth","candidate","constants"} and
              all(re.fullmatch("[0-9a-f]{64}",h) for h in hashes.values()), "Bad stage hashes")
        constants=bytes.fromhex(row["constantBytes"])
        check(len(constants)==176 and sha256(constants).hexdigest()==hashes["constants"],"Changed constants")
        f=np.frombuffer(constants,dtype="<f4")
        check(np.isfinite(f).all() and list(f[:2])==[2560.,1440.] and f[11]==int(sampled) and
              f[18]==1.0 and (f[19]==2. if sampled else f[19]==0.), "Wrong GI policy")


def read(folder,frame):
    folder=Path(folder)
    doc=json.loads((folder/"drift.json").read_bytes())
    settings=json.loads((folder/"command.json").read_bytes())["settings"]
    sample=json.loads((folder/"sample.json").read_bytes())
    log=(folder/"host.log").read_text("utf-8",errors="replace").splitlines()
    receipt=sample["visualContractReceipt"]
    execution=receipt["renderExecutionReceipt"]
    markers=[s for s in log if "RVX_DRIFT " in s]
    passes=[n for g in execution["features"] for n in g["graphPassNames"]]
    check(doc["schema"]==REPORT and doc["backend"]==sample["backend"] and doc["domain"]=="graphics" and
          doc["enabled"]==bool(int(settings["RVX_IRRADIANCE_RECOVERY"])) and
          doc["isolate"]==settings["RVX_ROOM_ISOLATE"] in ("normal","reset119") and
          sample["pass"] and execution["executionSucceeded"] and execution["presented"] and receipt["satisfied"] and
          frame==sample["presentedFrameSequence"]==receipt["captureCarryingFrameSequence"] and
          passes.count(PASS)==1 and passes.index("DiffuseGITemporalResolve")<passes.index(PASS)<
          passes.index("DiffuseGIReplacement"), "Invalid sweep or stage")
    rows=doc["rows"]
    validate_rows(rows,frame,doc["isolate"]=="reset119")
    last=rows[-1]
    with (folder/"retrace.bin").open("rb") as f:
        check(struct.unpack("<3Q",f.read(24))==(frame,last["request"],last["completion"]) and
              markers==[f'RVX_DRIFT 120 {frame} {last["completion"]}'], "Mismatched presentation")
    return doc


def main(tag):
    includes={u[0]:[HERE.parent,common.RUNTIME] for u in UNITS}
    includes[parent.COMPOSITION[0]].append(parent.parent.PROOF)
    includes[schedule.RUNNER]=[ROOT/"Samples/Common/Private"]
    includes[schedule.SAMPLE]=[ROOT/"Samples/RenderVerseSamples"]
    parent.build_host(tag,base=HOME,image_stem=Path(EXE).stem,schema=SCHEMA,unit_suffix="drift",
                      replacements=UNITS,source_transform=transform,include_dir=HERE,
                      source_files=SOURCES,extra_includes=includes)


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    main(**vars(cli.parse_args()))
