"""Stock benchmark runner with optional Graphics-only coat dispatch timing.

Use the matched Perf/Shaders package. Leave RVX_COAT_TIMING unset for native
queue scheduling. Set it to 1 for a separate diagnostic series. Match each
measured sourceFrameSequence and gpu.completionValue to coat-timing.json.
"""
import argparse
from pathlib import Path

import host

HERE = Path(__file__).resolve().parent
ROOT, HOME, EXE = host.ROOT, host.HOME, host.EXE
SCHEMA = "RVX.Specular.TimingHost.v1"
TIMESTAMPS = "RVX.Specular.Timestamps.v1"
OWNER = (host.RENDER+"/Private/RenderSubsystem.cpp", host.RENDER, "RVX_Render",
         "?Initialize@RenderSubsystem@")
UNITS = (host.COMPOSITION, OWNER)
SOURCES = [*host.COMMON, Path(host.events.__file__).resolve(), Path(__file__).resolve(), HERE / "CoatTiming.h",
           host.RUNTIME / "Renderer/SceneRenderer.cpp", host.RUNTIME / "Context/RenderContext.cpp",
           host.RUNTIME / "Graph/RenderGraphExecution.cpp", host.RUNTIME / "Resources/RenderSubmissionTracker.cpp",
           ROOT / "Samples/Common/Private/SampleRunner.cpp", ROOT / host.events.SAMPLE]


def transform(path, text):
    if "CoatTiming" in text:
        raise ValueError("Expected stock timing inputs")
    if path == ROOT / host.COMPOSITION[0]:
        text = host.composition(text, "CoatTiming.h", "coatTiming")
        anchor = "    if (!CoatStudy::Install(m_coat, *GetDiffuseGI(), dependencies.pipelineCache,"
        return host.once(text, anchor, """    const auto coatTiming = CoatTiming::Lookup(dependencies.device);
    if ((CoatTiming::Mode() == 1) != static_cast<bool>(coatTiming))
    {
        Shutdown();
        return false;
    }
""" + anchor)
    if path != ROOT / OWNER[0]:
        raise ValueError("Unexpected timing translation unit")
    anchor = "        std::unique_ptr<SceneRenderer> m_sceneRenderer;"
    text = host.once(text, anchor, anchor + "\n        std::shared_ptr<CoatTiming::Session> m_coatTiming;")
    anchor = "            if (!shaderProgramProvider)\n            {"
    text = host.once(text, anchor, """            if (!shaderProgramProvider ||
                !CoatTiming::Configure(*m_context->GetDevice(), m_coatTiming))
            {""")
    text = host.once(text, '"Render shader program provider is unavailable"',
                     '"Render shader program provider or private timing selector is invalid"')
    budget = "\n                                        m_workBudget);"
    text = host.once(text, "config.graphicsOnlyForPassDiagnostics," + budget,
                     "config.graphicsOnlyForPassDiagnostics || static_cast<bool>(m_coatTiming)," + budget)
    anchor = "            if (!m_sceneRenderer->IsInitialized())\n            {"
    text = host.once(text, anchor, anchor + "\n                m_coatTiming.reset();")
    anchor = "                    if (bypassCompletion && submissionTracker != nullptr)"
    text = host.once(text, anchor, """                    if (m_coatTiming)
                    {
                        const bool published = m_coatTiming->Finish(submissionTracker, !bypassCompletion);
                        m_coatTiming.reset();
                        if (!published && !bypassCompletion)
                            reportDrainFailure("Coat timestamps lack a complete, presented Graphics submission");
                    }
""" + anchor)
    return '#include "CoatTiming.h"\n' + text


def main(tag):
    host.build_host(tag, base=HOME, image_stem=Path(EXE).stem, schema=SCHEMA,
                    unit_suffix="coat-timing", replacements=UNITS, source_transform=transform,
                    include_dir=HERE, source_files=SOURCES,
                    extra_includes={u[0]: [host.RUNTIME] for u in UNITS})


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    main(**vars(cli.parse_args()))
