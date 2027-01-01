"""Build a fixed/adaptive replay with one set of executable and shader paths."""
import argparse
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
SHARED = ROOT/"Tests/ProbeVisibilityValidation/RoomCamera"
sys.path.insert(0, str(SHARED))
from build import build_host, require

HOME = ROOT/"build/G3"
SCHEMA = "RVX.G3.AdaptiveHost.v1"
RENDER = "Source/Runtime/Render"
SAMPLE = "Samples/RenderVerseSamples"
UNITS = (
    (RENDER+"/Private/Features/DiffuseGIHistory.cpp", RENDER,
     "RVX_RenderComposition", "?Commit@DiffuseGIHistory@RVX@@"),
    (RENDER+"/Private/Features/DiffuseGIFrameRecorder.cpp", RENDER,
     "RVX_RenderComposition", "?Record@DiffuseGIFrameRecorder@RVX@@"),
    (RENDER+"/Private/PostProcess/TAA.cpp", RENDER, "RVX_RenderPostProcess", "?RecordResolve@TAA@RVX@@"),
    (SAMPLE+"/Scenes/AuthoredLivingRoomSample.cpp", SAMPLE,
     "RVX_Gfx25SampleScenarios", "?BeginDeterministicEpoch@AuthoredLivingRoomSample@RVX@@"),
)
BODY = HERE/"Budget.cpp.in"


def once(text, old, new):
    require(text.count(old) == 1, ("Adaptive source changed", old))
    return text.replace(old, new)


def transform(path, text):
    if path.stem == "DiffuseGIHistory":
        start = text.index("    PostProcessFrameInputs inputs = m_inputs;")
        end = text.index("    if (context.pointBounceProbe)", start)
        body = once(BODY.read_text(encoding="utf-8"), "/*CONSTRUCT_CANDIDATE*/", text[start:end])
        text = "#include <chrono>\n#include <cstdio>\n#include <cstdlib>\n#include <cstring>\n#include <mutex>\n"+text
        anchor = "DiffuseGIHistory::DiffuseGIHistory()"
        text = once(text, anchor, body+"\n"+anchor)
        anchor = "    if(m_transport) m_transport->NotifyPresented"
        text = once(text, anchor, """    CommitBudget(this, identity, m_presentedEnvironmentStats.historySampled,
                 m_presentedStats.historySampled);
"""+anchor)
        for method, flag in (("Abandon() noexcept", "false"), ("Shutdown()", "true")):
            anchor = "void DiffuseGIHistory::"+method+"\n{"
            text = once(text, anchor, anchor+"\n    DiscardBudget(this, "+flag+");")
        return text
    if path.stem == "DiffuseGIFrameRecorder":
        text = once(text, "namespace RVX\n{", """namespace RVX
{
    bool PreparePrivateBudget(DiffuseGIHistory&, const RenderPassRecordContext&,
                              uint64, uint32&, std::string&);""")
        return once(text, "        if (!m_transport->Record(builder, context, lighting,", """        auto trace = context;
        if (!PreparePrivateBudget(*m_history, context, m_transport->GetResourceContentRevision(),
                                  trace.diffuseGISamplesPerPixel, failure))
            return false;
        if (!m_transport->Record(builder, trace, lighting,""")
    if path.stem == "TAA":
        text = once(text, "namespace RVX\n{", """namespace RVX
{
uint32 PrivateGISamples(const TAA*, const RenderViewHistoryIdentity&);""")
        text = once(text, "    struct ResolveData\n    {", """    const uint32 giSamples = m_purpose == TemporalResolvePurpose::DiffuseGI
        ? PrivateGISamples(this, frameInputs.historyIdentity) : 0u;
    struct ResolveData
    {
        uint32 giSamples = 0;""")
        text = once(text, "useHistory, reprojection](", "useHistory, reprojection, giSamples](")
        text = once(text, "            data.currentColor = builder.Read(",
                    "            data.giSamples = giSamples;\n            data.currentColor = builder.Read(")
        return once(text, "constants.resolvePolicy[2] = m_purpose == TemporalResolvePurpose::DiffuseGI ? 1.0f : 0.0f;",
                    "constants.resolvePolicy[2] = static_cast<float>(data.giSamples);")
    require(path.stem == "AuthoredLivingRoomSample", path)
    # The private workload is independent of policy. Both arms drive the
    # same blue-light path. Keep the stock capture modes and the CLI intact.
    text = "#include <cstdlib>\n#include <cstring>\n"+text
    text = once(text, "namespace RVX\n{", """namespace RVX
{
static const bool s_privateSweep = []{
    const char* mode = std::getenv("RENDERVERSE_BUDGET_SWEEP");
    return mode && std::strcmp(mode, "1") == 0;
}();""")
    text = once(text, 'm_motionActive = context.options.roomGILights == "jump"',
                'm_motionActive = s_privateSweep || context.options.roomGILights == "jump"')
    return once(text, 'const uint32 start = context.options.roomGILights == "settle"',
                'const uint32 start = s_privateSweep ? 100u : context.options.roomGILights == "settle"')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    args = parser.parse_args()
    build_host(args.tag, base=HOME, image_stem="RenderVerseSamplesCooked", schema=SCHEMA,
               unit_suffix="adaptive", replacements=UNITS, source_transform=transform,
               include_dir=HERE, source_files=[Path(__file__).resolve(), BODY, SHARED/"build.py"],
               extra_includes={row[0]: [ROOT/RENDER/"Private"] if row[1] == RENDER else [ROOT/SAMPLE]
                               for row in UNITS})


if __name__ == "__main__":
    main()
