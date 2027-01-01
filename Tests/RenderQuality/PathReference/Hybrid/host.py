"""Private StageProof host. Replay one full room tour per sampled endpoint.

Keep the physical manifest and CLI at 120 or 360. RVX_HYBRID_END optionally
selects one of the last eight ticks. RVX_HYBRID_HOLD must equal the effective
end when set. It freezes only the tour pose, never the simulation or TAA clock.
"""
import argparse
import importlib.util
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
HOME = ROOT / "build/Reference"
PROOF = HERE.parents[1] / "DynamicGI/Reflections/Fallback/StageProof"
SPEC = importlib.util.spec_from_file_location("hybrid_stage_host", PROOF / "build_stages.py")
stage = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(stage)

EXE = stage.EXE
SCHEMA = "RVX.Room.HybridHost.v1"
RUNNER = "Samples/Common/Private/SampleRunner.cpp"
UNITS = (*stage.UNITS, (RUNNER, "Samples/Common", "RVX_SampleCommon", "?Run@SampleRunner@"))
SOURCES = [*stage.SOURCES, Path(__file__).resolve(), ROOT / "Samples/Common/Private/SampleShowcase.cpp",
           ROOT / "Samples/Common/Include/Samples/SampleShowcase.h",
           ROOT / "Samples/RenderVerseSamples/Showcases/LivingRoom/Scene.json"]


def transform(path, text):
    if path != ROOT / RUNNER:
        if path not in {ROOT / unit[0] for unit in stage.UNITS}:
            raise ValueError("Unknown hybrid host translation unit")
        return stage.transform(path, text)

    # Only override a resolved capture after validating the issued bookmark
    # and nominal endpoint. Its receipt and screenshot must use the real tick.
    anchor = "        const SampleShowcaseDefinition* showcaseTour = nullptr;"
    text = stage.once(text, anchor, r'''        const auto hybridRequested = ReadEnvironmentString("RVX_HYBRID_END");
        const auto hybridHold = ReadEnvironmentString("RVX_HYBRID_HOLD");
        const uint64 hybridDeclared = options.captureTick;
        uint32 hybridEnd = static_cast<uint32>(hybridDeclared);
        if (options.showcaseTour || !hybridRequested.empty() || !hybridHold.empty())
        {
            if (!options.showcaseTour || options.sampleId != "authored-living-room" ||
                !selectedBookmark || selectedBookmark->id != "hero" ||
                !options.captureTickExplicit || !options.captureTickResolved ||
                (hybridDeclared != 120u && hybridDeclared != 360u) ||
                options.common.frames != hybridDeclared || options.captureWindow != 1 ||
                options.common.width != 2560 || options.common.height != 1440 ||
                options.showcaseProfile != SampleShowcaseProfile::Cinematic ||
                !options.roomGI || !options.roomGISsr || sample->ControlsCameraPose() ||
                options.common.ambientOcclusionQualificationProbeEnabled ||
                ReadEnvironmentString("RVX_ROOM_RETRACE") != "copy" ||
                (!hybridRequested.empty() && (!ParsePositiveRunnerUInt(hybridRequested, hybridEnd) ||
                    hybridRequested != std::to_string(hybridEnd))) ||
                hybridEnd > hybridDeclared || hybridEnd + 7u < hybridDeclared ||
                (!hybridHold.empty() && hybridHold != std::to_string(hybridEnd)))
            {
                std::cerr << "Invalid private hybrid room tour endpoint or hold pose\n";
                return 2;
            }
            options.captureTick = hybridEnd;
            options.common.frames = hybridEnd;
        }
''' + anchor)
    anchor = """                if (showcaseTour != nullptr)
                {
                    const SampleShowcaseTourKey key = EvaluateSampleShowcaseTour(
                        showcaseTour->tour, deterministicEpochActive ? deterministicTick + 1u : 0u);"""
    text = stage.once(text, anchor, """                const uint64 hybridTick = deterministicEpochActive ? deterministicTick + 1u : 0u;
                const uint64 hybridPose = hybridHold.empty() ? hybridTick : hybridEnd;
                if (showcaseTour != nullptr)
                {
                    const SampleShowcaseTourKey key = EvaluateSampleShowcaseTour(showcaseTour->tour, hybridPose);
                    if (key.tick != hybridPose)
                    {
                        outError = "Hybrid tour key mismatch";
                        return false;
                    }""")
    anchor = "                fixedBookmark = readBookmarkStamp();"
    return stage.once(text, anchor, r'''                if (showcaseTour && (hybridTick == 1u || hybridTick == hybridEnd))
                {
                    const auto* applied = scene->GetRegistry().TryGet<SceneECS::LocalTransform>(camera.entity);
                    if (!applied || scene->GetTransformHierarchy().GetParent(camera.entity).IsValid() ||
                        applied->translation != position ||
                        !(glm::dot(applied->rotation * Vec3(0.0f, 0.0f, -1.0f),
                                   glm::normalize(target - position)) > 0.99999f))
                    {
                        outError = "Hybrid room camera pose mismatch";
                        return false;
                    }
                    const nlohmann::json hybridStamp{
                        {"mode",hybridHold.empty() ? "move" : "hold"},
                        {"declaredTick",hybridDeclared},{"tick",hybridTick},{"evaluatedTick",hybridPose},
                        {"position",{position.x,position.y,position.z}},{"target",{target.x,target.y,target.z}}};
                    std::cout << ("RVX_HYBRID_CAMERA " + hybridStamp.dump() + "\n") << std::flush;
                }
''' + anchor)


def main(tag):
    includes = {u[0]: [ROOT / stage.base.RENDER / "Private"] for u in stage.UNITS}
    includes[RUNNER] = [ROOT / "Samples/Common/Private"]
    stage.base.build_host(tag, base=HOME, image_stem=Path(EXE).stem, schema=SCHEMA, unit_suffix="hybrid",
                          replacements=UNITS, source_transform=transform, include_dir=PROOF,
                          source_files=SOURCES, extra_includes=includes)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
