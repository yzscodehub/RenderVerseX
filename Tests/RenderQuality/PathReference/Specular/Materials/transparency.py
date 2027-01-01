"""Single-shot glass measurements around the room's actual sorted mesh draws."""
from hashlib import sha256
import json
from pathlib import Path
import re
import struct

import numpy as np

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[4]
RENDER = "Source/Runtime/Render"
COAT = RENDER+"/Private/Features/CoatReflections.cpp"
TRANSPARENT = (RENDER+"/Private/Features/TranslucencyFeatureAdapter.cpp", RENDER,
               "RVX_RenderComposition", "?AddPasses@TranslucencyFeatureAdapter@RVX@@")
FILTER = (RENDER+"/Private/RayTracing/CoatFilter.cpp", RENDER, "RVX_RenderRayTracing", "?Execute@CoatFilter@RVX@@")
UNITS = (TRANSPARENT,FILTER)
SOURCES = [Path(__file__).resolve(), HERE/"GlassCapture.h", ROOT/TRANSPARENT[0], ROOT/FILTER[0],
           ROOT/COAT, ROOT/RENDER/"Private/Passes/TransparentPass.cpp"]
SWITCH = "RVX_ROOM_GLASS"
SCHEMA = "RVX.Specular.Glass.v1"
BEFORE, DRAW, AFTER = "GlassBefore","TransparentSortedAndAdditive","GlassAfter"
SIZE = 2*360*640*8


def check(ok, message):
    if not ok:
        raise ValueError(message)


def once(text, anchor, value):
    check(text.count(anchor)==1, "Unexpected glass hook: "+anchor)
    return text.replace(anchor,value)


def transform(path,text):
    check("GlassStudy::" not in text, "Repeated glass hook")
    if path == ROOT/COAT:
        check(text.count("RouteStudy::Record(")==1, "Apply the route observer before installing glass")
        anchor = "        if (!m_filter.Record(builder, in, output))"
        text = once(text,anchor,"""        if (!GlassStudy::Arm(*device,context))
            return fail("Glass capture could not bind the primary frame");
""" + anchor)
        anchor = "        resolved = output;"
        text = once(text,anchor,"""        if (auto glass = GlassStudy::pending.load())
            glass->color = output;
""" + anchor)
        anchor = "        m_accepted = published && m_recording.MatchesExecution(evidence);"
        text = once(text,anchor,anchor+"""
        if (auto glass = GlassStudy::pending.load())
            glass->Finalize(m_accepted);""")
        anchor = "            routes->Present(identity);"
        text = once(text,anchor,anchor+"""
        if (auto glass = GlassStudy::pending.exchange(nullptr))
            glass->Present(identity);""")
        anchor = "                routes->Cancel();"
        text = once(text,anchor,anchor+"""
        if (m_attempted)
            if (auto glass = GlassStudy::pending.exchange(nullptr))
                glass->Cancel();""")
    elif path == ROOT/FILTER[0]:
        anchor = '        desc.debugName = "CoatResolvedScene";'
        text = once(text,anchor,"""        if (GlassStudy::pending.load())
            desc.usage = desc.usage | RHITextureUsage::CopySrc;
""" + anchor)
    elif path == ROOT/TRANSPARENT[0]:
        anchor = "        bool meshDirectRecorded = false;"
        text = once(text,anchor,"""        if (!GlassStudy::Record(builder,context,activeSceneColor,false))
        {
            SetCompositionFailure("Glass input is not the primary coat HDR target");
            return;
        }
""" + anchor)
        anchor = '''                "TransparentPass sorted/additive recording failed");
            return;
        }'''
        text = once(text,anchor,anchor+"""
        if (!GlassStudy::Record(builder,context,activeSceneColor,true))
        {
            SetCompositionFailure("Glass output does not match the sorted mesh target");
            return;
        }""")
    else:
        raise ValueError("Unexpected glass translation unit")
    return '#include "GlassCapture.h"\n'+text


def read(folder,frame):
    """Return (stamp, planes). Counts represent changes to the stored half bits."""
    folder = Path(folder)
    stamp = json.loads((folder/"glass.json").read_bytes())
    sample = json.loads((folder/"sample.json").read_bytes())
    receipt,diag = sample["visualContractReceipt"],sample["renderDiagnostics"]
    execution = receipt["renderExecutionReceipt"]
    with (folder/"retrace.bin").open("rb") as f:
        key = struct.unpack("<3Q",f.read(24))
    markers = [s for s in (folder/"host.log").read_text("utf8",errors="replace").splitlines() if "RVX_GLASS " in s]
    check(stamp["schema"] == SCHEMA and stamp["backend"] == sample["backend"] and
          key == (stamp["frame"],stamp["request"],stamp["completion"]) and min(key)>0 and
          markers == ["RVX_GLASS "+" ".join(map(str,key))] and sample["pass"] and receipt["satisfied"] and
          execution["executionSucceeded"] and execution["presented"] and
          stamp["frame"] == frame == sample["presentedFrameSequence"] == receipt["captureCarryingFrameSequence"] ==
          execution["frameIdentity"]["frameSequence"] == diag["transparentReceiptFrameSequence"] ==
          diag["transparentLastPresentedFrameSequence"] == diag["transparentFrameFeatureSequence"] and
          stamp["tick"]+1 == receipt["captureTick"] and stamp["seed"] == receipt["deterministicSeed"],
          "Glass capture belongs to another frame or submission")
    check(all(stamp[k] == execution["frameIdentity"][k] for k in ("sceneRevision","surfaceGeneration","configurationRevision"))
          and all(stamp[k] == execution["viewIdentity"][k] for k in ("sceneRuntimeId","cameraEntityPacked"))
          and execution["viewIdentity"]["role"]=="main" and execution["viewIdentity"]["subViewIndex"]==0
          and (stamp["width"],stamp["height"],stamp["format"],stamp["domain"])==(2560,1440,"RGBA16_FLOAT","graphics")
          and all(stamp[k] is True for k in ("presented","retired","samePhysical"))
          and all(stamp[k]>0 for k in ("graph","recordingGeneration","recordEpoch","producerExposureHash"))
          and 0<=stamp["textureIndex"]<0xffffffff and
          0<=stamp["beforeSerial"]<stamp["drawSerial"]<stamp["afterSerial"]<0xffffffff, "Unbound glass surface")
    chain, = [f for f in execution["features"] if DRAW in f["graphPassNames"]]
    expected = ["TransparentMeshReactiveClear", BEFORE,DRAW,AFTER,"TransparentTemporalCandidates","TransparentTemporalResolve"]
    check(chain["graphPassNames"]==expected and chain["selected"] and not chain["fallbackUsed"] and
          chain["graphPassCount"]==chain["executedGraphPassCount"]==len(expected) and
          diag["transparentAvailable"] and diag["transparentPresentedFrameAligned"] and diag["transparentOrderValid"] and
          diag["transparentThinTransmissionDrawCount"]==diag["transparentExecutedDrawCount"]==3 and
          diag["transparentOpaqueSceneColorPyramidBuilt"] and diag["transparentOpaqueSceneColorPyramidReady"] and
          not any(diag["transparent"+key] for key in ("ExecutionFailed","FallbackCount","AlphaBlendDrawCount",
                  "PremultipliedDrawCount","AdditiveDrawCount","SkippedExecutionDrawCount","SkippedMaterialBindingCount",
                  "SkippedResourceCount")), "Not the three issued room glass draws")
    hashes = stamp["fullHashes"]
    check(set(hashes)=={"before","after"} and all(re.fullmatch("[0-9a-f]{64}",v) for v in hashes.values()) and
          hashes["before"]!=hashes["after"], "Missing full sensor glass difference")
    data = (folder/"glass.bin").read_bytes()
    check(len(data)==stamp["bytes"]==SIZE and sha256(data).hexdigest()==stamp["sha256"], "Changed glass grid")
    rgb = np.frombuffer(data,"<f2").reshape(2,360,640,4)
    check(np.isfinite(rgb).all(), "Nonfinite glass grid")
    different = rgb[0].view("<u2") != rgb[1].view("<u2")
    sampled = int(np.any(different[...,:3],axis=-1).sum())
    check(0<sampled==stamp["sampledRgbChanged"]<=stamp["rgbChanged"]<=stamp["changed"]<=2560*1440 and
          int(different[...,3].sum())<=stamp["alphaChanged"]<=stamp["changed"]<=stamp["rgbChanged"]+stamp["alphaChanged"]
          and int(np.any(different,axis=-1).sum())<=stamp["changed"], "Inconsistent glass pixel counts")
    return stamp,dict(before=rgb[0],after=rgb[1])
