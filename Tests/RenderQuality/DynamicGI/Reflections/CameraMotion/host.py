"""Link a private room-tour camera control, leaving the product runner intact."""
import argparse
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[4]
HOME = ROOT/"build/G3"
SHARED = ROOT/"Tests/ProbeVisibilityValidation/RoomCamera"
sys.path.insert(0,str(SHARED))
from build import build_host

RUNNER = "Samples/Common/Private/SampleRunner.cpp"
SWITCH = "RVX_ROOM_CAMERA_MOTION"
STAMP = r"(?m)^RVX_ROOM_CAMERA (\{[^\r\n]+\})\r?$"
SCHEMA = "RVX.RoomMotion.Host.v1"


def transform(path,text):
    if path != ROOT/RUNNER:
        raise ValueError("Expected the shared SampleRunner translation unit")

    def once(anchor,replacement):
        nonlocal text
        if text.count(anchor) != 1:
            raise ValueError("Room camera source changed: "+anchor)
        text = text.replace(anchor,replacement)

    # Validate the private selector once, after manifest resolution and before
    # engine startup. Keep the CLI, showcase policy and actual frame clock.
    anchor = "        const SampleShowcaseDefinition* showcaseTour = nullptr;"
    once(anchor,r"""        const auto motionMode = ReadEnvironmentString("RVX_ROOM_CAMERA_MOTION");
        const bool holdTour = motionMode == "hold120" || motionMode == "hold360";
        const uint64 motionEnd = motionMode == "hold120" || motionMode == "move120" ? 120u : 360u;
        if ((!holdTour && motionMode != "move120" && motionMode != "move360") ||
            options.sampleId != "authored-living-room" || !selectedBookmark || selectedBookmark->id != "hero" ||
            !options.showcaseTour || !options.captureTickExplicit || !options.captureTickResolved ||
            options.captureTick != motionEnd || options.common.frames != motionEnd ||
            options.common.ambientOcclusionQualificationProbeEnabled || sample->ControlsCameraPose())
        {
            std::cerr << "Invalid private room camera control\n";
            return 2;
        }
""" + anchor)
    anchor = """                if (showcaseTour != nullptr)
                {
                    const SampleShowcaseTourKey key = EvaluateSampleShowcaseTour(
                        showcaseTour->tour, deterministicEpochActive ? deterministicTick + 1u : 0u);"""
    once(anchor, """                const uint64 motionTick = deterministicEpochActive ? deterministicTick + 1u : 0u;
                const uint64 evaluatedTick = holdTour ? motionEnd : motionTick;
                if (showcaseTour != nullptr)
                {
                    const SampleShowcaseTourKey key = EvaluateSampleShowcaseTour(
                        showcaseTour->tour, evaluatedTick);
                    if (key.tick != evaluatedTick)
                    {
                        outError = "Room camera evaluation did not reach the requested key";
                        return false;
                    }""")
    # Observe successful camera writes. The root's LocalTransform is current
    # here, while the frozen snapshot still belongs to the preceding frame.
    anchor = "                fixedBookmark = readBookmarkStamp();"
    once(anchor,r"""                if (motionTick == 1u || motionTick == motionEnd)
                {
                    const auto lens = cameras->GetCamera(camera);
                    const auto* applied = scene->GetRegistry().TryGet<SceneECS::LocalTransform>(camera.entity);
                    if (!lens || !applied || scene->GetTransformHierarchy().GetParent(camera.entity).IsValid() ||
                        applied->translation != position ||
                        !(glm::dot(applied->rotation * Vec3(0.0f, 0.0f, -1.0f),
                                   glm::normalize(target - position)) > 0.99999f) ||
                        lens->verticalFieldOfViewRadians != selectedBookmark->verticalFieldOfViewDegrees * DegreesToRadians ||
                        lens->nearPlane != selectedBookmark->nearPlane || lens->farPlane != selectedBookmark->farPlane ||
                        lens->aspectRatio != aspect)
                    {
                        outError = "Room camera pose or projection readback mismatch";
                        return false;
                    }
                    const auto& eye = applied->translation;
                    const nlohmann::json motionStamp{
                        {"mode",motionMode},{"tick",motionTick},{"evaluatedTick",evaluatedTick},
                        {"position",{eye.x,eye.y,eye.z}},{"target",{target.x,target.y,target.z}},
                        {"verticalFieldOfViewRadians",lens->verticalFieldOfViewRadians},
                        {"nearPlane",lens->nearPlane},{"farPlane",lens->farPlane},{"aspectRatio",lens->aspectRatio}};
                    std::cout << ("RVX_ROOM_CAMERA " + motionStamp.dump() + "\n") << std::flush;
                }
""" + anchor)
    return text


def main(tag):
    build_host(tag,base=HOME,image_stem="RoomMotion",schema=SCHEMA,unit_suffix="motion",
               replacements=[(RUNNER,"Samples/Common","RVX_SampleCommon","?Run@SampleRunner@")],
               source_transform=transform,include_dir=HERE,
               source_files=[Path(__file__).resolve(),SHARED/"build.py",ROOT/"Samples/Common/Private/SampleShowcase.cpp",
                             ROOT/"Samples/Common/Include/Samples/SampleShowcase.h",
                             ROOT/"Source/Runtime/World/Private/ECS/WorldEcsCameraService.cpp"],
               extra_includes={RUNNER:[ROOT/"Samples/Common/Private"]})


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
