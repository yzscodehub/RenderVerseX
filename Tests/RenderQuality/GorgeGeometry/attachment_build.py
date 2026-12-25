"""Link the isolated Gorge stats host with raw Deferred attachments."""
import argparse
from pathlib import Path

import build_gorge


DEFERRED = build_gorge.RENDER + "/Private/Features/DeferredRecipeFeatureAdapter.cpp"
UNITS = (*build_gorge.UNITS, (
    DEFERRED, build_gorge.RENDER, "RVX_RenderComposition", "?AddPasses@DeferredGeometryFeatureAdapter@",
))


def deferred(source):
    replace = build_gorge.replace
    source = replace(source, "        RHIClearColor clearValue)\n",
                     "        RHIClearColor clearValue, bool captureAttachments)\n")
    source = replace(source, "        desc.SetOptimizedClearColor(clearValue);", """        if (captureAttachments)
            desc.usage = desc.usage | RHITextureUsage::CopySrc;
        desc.SetOptimizedClearColor(clearValue);""")
    source = replace(source, "    SceneTextures textures;\n", """    GorgeLab::AttachmentFrame* const attachments = GorgeLab::currentAttachments.load();
    SceneTextures textures;
""")
    for i in range(4):
        source = replace(source, f"SceneTextures::GBufferClearValues[{i}]));",
                         f"SceneTextures::GBufferClearValues[{i}], attachments != nullptr));")
    source = replace(source, '    m_lastPassChainStats.graphPassNames.push_back("DeferredGBuffer");',
                     '''    m_lastPassChainStats.graphPassNames.push_back("DeferredGBuffer");

    if (attachments && !builder.AddGraphCallback(
            "GorgeAttachmentReadback", opaqueContext,
            [attachments, identity = opaqueContext.identity,
             sources = std::array{textures.gBuffer0, textures.gBuffer1,
                                  textures.gBuffer2, textures.gBuffer3, textures.deviceDepth}]
            (RenderGraph& graph)
            {
                attachments->Record(graph, identity, sources);
            }))
    {
        SetCompositionFailure("Gorge attachment graph registration failed");
        return;
    }''')
    return '#include "GorgeAttachments.h"\n' + source


def transform(path, source):
    if path.name == Path(DEFERRED).name:
        return deferred(source)
    source = build_gorge.transform(path, source)
    if path.name != "RenderSubsystem.cpp":
        return source
    source = build_gorge.replace(source, "            const auto frameBeginAcquireStart = std::chrono::steady_clock::now();",
                                 """            std::unique_ptr<GorgeLab::AttachmentFrame> gorgeAttachments;
            if (gorge && GorgeLab::GetMode() == GorgeLab::Mode::Stats)
                gorgeAttachments = std::make_unique<GorgeLab::AttachmentFrame>(
                    *m_context->GetDevice(), frameSequence, captureRequest.requestId);
            const auto frameBeginAcquireStart = std::chrono::steady_clock::now();""")
    source = build_gorge.replace(source, "                    gorge->Complete(submittedPoint.value, phases);",
                                 """                    gorge->Complete(submittedPoint.value, phases);
                    if (gorgeAttachments)
                    {
                        gorge->accepted = false;
                        gorgeAttachments->Complete();
                        gorge->accepted = true;
                    }""")
    return '#include "GorgeAttachments.h"\n' + source


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--whole-depth", action="store_true", help="Diagnostic single-mip control only")
    options = parser.parse_args()

    def selected(path, source):
        definition = "#define RVX_GORGE_WHOLE_DEPTH 1\n" if options.whole_depth else ""
        return definition + transform(path, source)

    here, root = build_gorge.HERE, build_gorge.ROOT
    build_gorge.build_host(
        options.tag, base=root / "build/N0", image_stem="GorgeQueries",
        schema="RVX.GorgeGeometry.Host.v1", unit_suffix="attachments", replacements=UNITS,
        source_transform=selected, include_dir=here,
        source_files=[Path(__file__).resolve(), build_gorge.SHARED / "build.py",
                      *(here / name for name in (
                          "build_gorge.py", "GorgeQueries.h", "GorgeRocks.h", "GorgeAttachments.h",
                      ))],
        extra_includes={build_gorge.GORGE: (root / "Source/Runtime/RenderExtraction/Include",)},
    )


if __name__ == "__main__":
    main()
