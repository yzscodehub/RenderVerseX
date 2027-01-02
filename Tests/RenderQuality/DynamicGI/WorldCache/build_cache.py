"""Build the private completed-frame continuation cache, leaving shipping sources untouched."""

import argparse
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
SHARED = ROOT/"Tests/ProbeVisibilityValidation/RoomCamera"
sys.path.insert(0, str(SHARED))
from build import build_host, require

HOME = ROOT/"build/G5"
SCHEMA = "RVX.G5.GridHost.v1"
RENDER = "Source/Runtime/Render"
RUNNER = "Samples/Common/Private/SampleRunner.cpp"
UNITS = (
    (RENDER+"/Private/Features/DiffuseGIHistory.cpp", RENDER, "RVX_RenderComposition", "?Commit@DiffuseGIHistory@RVX@@"),
    (RENDER+"/Private/Features/DiffuseGIFrameRecorder.cpp", RENDER, "RVX_RenderComposition", "?Record@DiffuseGIFrameRecorder@RVX@@"),
    (RENDER+"/Private/RayTracing/DiffuseGI.cpp", RENDER, "RVX_RenderRayTracing", "?Record@DiffuseGI@RVX@@"),
    (RUNNER, "Samples/Common", "RVX_SampleCommon", "?Run@SampleRunner@"),
)
BODY = HERE/"CacheProof.cpp.in"


def once(text, old, new):
    require(text.count(old) == 1, ("Changed world-cache integration point", old))
    return text.replace(old, new)


def transform(path, text):
    if path == ROOT/RUNNER:
        anchor = """                    if (options.deterministicContractActive && sampleReady &&
                        !deterministicEpochActive)"""
        # All arms keep the stock readiness reset. Avoid loading-time variation
        # in the cadence of framebuffer and raytracing allocation.
        return once(text, anchor, anchor[:-1]+" && executedFrames >= 64u)")
    if path.stem == "DiffuseGIFrameRecorder":
        text = once(text, "namespace RVX\n{", """namespace RVX
{
    bool PreparePrivateGrid(DiffuseGIHistory&, const RenderPassRecordContext&, uint64, std::string&);""")
        anchor = "        if (!m_transport->Record(builder, context, lighting,"
        return once(text, anchor, """        if (!PreparePrivateGrid(*m_history, context, m_transport->GetResourceContentRevision(), failure))
            return false;
""" + anchor)
    text = '#include "CacheFrame.h"\n' + text
    if path.stem == "DiffuseGIHistory":
        start = text.index("    PostProcessFrameInputs inputs = m_inputs;")
        end = text.index("    if (context.pointBounceProbe)", start)
        candidate = text[start:end]
        require("HasFixedReceivers(context)" in candidate and "m_candidate.splitPointLight = true" in candidate,
                "Prepared scene proof changed")
        proof = once(BODY.read_text(encoding="utf-8"), "/*CONSTRUCT_CURRENT*/", candidate)
        anchor = "DiffuseGIHistory::DiffuseGIHistory()"
        text = once(text, anchor, proof+"\n"+anchor)
        anchor = "    if(m_transport) m_transport->NotifyPresented"
        return once(text, anchor, """    WorldCache::Presented(this, identity.previousFrame.frameSequence,
                          m_presentedEnvironmentStats.historySampled);
""" + anchor)

    require(path.stem == "DiffuseGI", path)
    anchor = "        RHIBufferRef counters;"
    text = once(text, anchor, "        WorldCache::Frame grid;\n"+anchor)
    text = once(text, """        constexpr PointBounce::Counters zero{};
        frame->zero = Upload(*m_device, zero.data(), frame->CounterBytes(), 0,""",
                """        WorldCache::Header zero{};
        if (!split || !frame->pointLights.enabled || frame->CounterBytes() != 72u ||
            !frame->grid.Begin(*m_device, frame->sequence, zero))
            return fail("Incompatible G5 grid initialization");
        frame->zero = Upload(*m_device, zero.data(), WorldCache::HeaderBytes, 0,""")
    text = once(text, "        counters.size = frame->CounterBytes();",
                "        counters.size = frame->grid.Bytes();")
    anchor = '        counters.debugName="GICounterReadback";'
    text = once(text, anchor, "        counters.size = WorldCache::HeaderBytes;\n"+anchor)
    anchor = "        raw.SetExportState(frame->readbackHandle,RHIResourceState::CopyDest);"
    text = once(text, anchor, anchor+"""
        if (!frame->grid.Import(raw, frame->counterHandle))
            return fail("G5 imports unavailable");""")
    anchor = "            { d.frame=frame; b.Read(frame->zeroHandle,RHIResourceState::CopySource); b.Write(frame->counterHandle,RHIResourceState::CopyDest); },"
    text = once(text, anchor, """            {
                d.frame=frame;
                b.Read(frame->zeroHandle,RHIResourceState::CopySource);
                frame->grid.Declare(b);
                b.Write(frame->counterHandle,RHIResourceState::CopyDest);
            },""")
    text = once(text, """                c.Commands().CopyBuffer(d.frame->zero.Get(), d.frame->counters.Get(),
                                        0, 0, d.frame->CounterBytes());""",
                """                c.Commands().CopyBuffer(d.frame->zero.Get(), d.frame->counters.Get(),
                                        0, 0, WorldCache::HeaderBytes);
                d.frame->grid.Initialize(c, d.frame->counters.Get());""")
    text = once(text, "                                        0, 0, d.frame->CounterBytes());",
                "                                        0, 0, WorldCache::HeaderBytes);")
    anchor = "                frame->readback->Unmap();"
    text = once(text, anchor, """                if (!PointLightGI::Matches(counts, frame->sequence, frame->pointLights.count) ||
                    !frame->grid.Complete(bytes, frame->counters))
                {
                    counts[1] = 1;
                    counts[4] |= 0x100000u;
                }
""" + anchor)
    anchor = "    void DiffuseGI::Shutdown()\n    {"
    return once(text, anchor, anchor+"\n        WorldCache::Shutdown(m_device);")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    options = parser.parse_args()
    require(Path.cwd().resolve() == ROOT and HOME.resolve() == HOME, "Expected local G5 checkout")
    HOME.mkdir(exist_ok=True)
    build_host(options.tag, base=HOME, image_stem="RenderVerseSamplesCooked",
               schema=SCHEMA, unit_suffix="worldgrid", replacements=UNITS, source_transform=transform,
               include_dir=HERE, source_files=[Path(__file__).resolve(), BODY, HERE/"CacheFrame.h", SHARED/"build.py"],
               extra_includes={spec[0]: [ROOT/RENDER/"Private"] for spec in UNITS if spec[1] == RENDER})


if __name__ == "__main__":
    main()
