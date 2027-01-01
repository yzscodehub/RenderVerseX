"""Link an isolated capture host for the actual ObjectVelocity render target."""
import argparse
from pathlib import Path
import sys


HERE = Path(__file__).resolve().parent
SHARED = HERE.parents[1] / "ProbeVisibilityValidation/RoomCamera"
sys.path.insert(0, str(SHARED))
from build import ROOT, build_host, require


RENDER = "Source/Runtime/Render"
UNITS = (
    (RENDER + "/Private/Renderer/SceneRenderer.cpp", RENDER, "RVX_RenderComposition",
     "?BuildRenderGraph@SceneRenderer@"),
    (RENDER + "/Private/Passes/ObjectVelocityPass.cpp", RENDER, "RVX_RenderAnimationDeform",
     "?AddToGraph@ObjectVelocityPass@RVX@@UEAAXAEAVRenderGraph@2@AEBURenderPassRecordContext@2@"),
    (RENDER + "/Private/RenderSubsystem.cpp", RENDER, "RVX_Render",
     "?Initialize@RenderSubsystem@RVX@@"),
)


def replace(source, anchor, replacement):
    require(source.count(anchor) == 1, ("C7 velocity instrumentation source drift", anchor))
    return source.replace(anchor, replacement)


def scene(source):
    anchor = '        velocityDesc.debugName = "SceneCameraVelocity";'
    return replace(source, anchor, """        if (VelocityLab::active.load())
            velocityDesc.usage = velocityDesc.usage | RHITextureUsage::CopySrc;
""" + anchor)


def velocity(source):
    anchor = """                ExecuteRecording(data, context);
            });
    }"""
    return replace(source, anchor, """                ExecuteRecording(data, context);
            });
        if (auto* readback = VelocityLab::active.load(); readback && contextValid && resultOwnershipValid)
            readback->Record(graph, execution.identity, execution.view.velocityTarget, results);
    }""")


def owner(source):
    begin = "            const auto frameBeginAcquireStart = std::chrono::steady_clock::now();"
    source = replace(source, begin, """            std::unique_ptr<VelocityLab::Readback> velocityReadback;
            if (captureRequest.requestId && captureRequest.kind == RenderFrameCaptureKind::Color)
            {
                auto path = VelocityLab::Readback::OutputPath();
                if (!path.empty())
                    velocityReadback = std::make_unique<VelocityLab::Readback>(
                        *m_context->GetDevice(), frameSequence, captureRequest.requestId, std::move(path));
            }
""" + begin)
    finish = "            RecordFirstPresent(frameSequence);"
    return replace(source, finish, """            if (velocityReadback)
            {
                try
                {
                    auto* tracker = RenderContextInternalAccess::GetSubmissionTracker(*m_context);
                    VelocityLab::Check(frameQualificationAccepted && tracker &&
                                           submittedPoint.domain == GPUQueueDomain::Graphics &&
                                           tracker->Query(submittedPoint) == GPUCompletionStatus::Completed &&
                                           m_lastCaptureResult.IsComplete() &&
                                           m_lastCaptureResult.requestId == captureRequest.requestId &&
                                           m_lastCaptureResult.frameSequence == frameSequence,
                                       "C7 requires a completed Graphics token and matching presented capture");
                    velocityReadback->Complete(submittedPoint);
                }
                catch (const std::exception& error)
                {
                    result.code = RenderRuntimeCode::RenderGraphValidationFailed;
                    result.message = error.what();
                }
            }
""" + finish)


def transform(path, source):
    convert = {
        "SceneRenderer.cpp": scene,
        "ObjectVelocityPass.cpp": velocity,
        "RenderSubsystem.cpp": owner,
    }
    return '#include "VelocityReadback.h"\n' + convert[path.name](source)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    options = parser.parse_args()
    suite = ROOT / "build/C7"
    require(Path.cwd().resolve() == ROOT and suite.resolve() == suite, "Expected a local build/C7 directory")
    suite.mkdir(exist_ok=True)
    build_host(
        options.tag, base=suite, image_stem="VelocityReadback", schema="RVX.Velocity.Host.v1",
        unit_suffix="velocity", replacements=UNITS, source_transform=transform, include_dir=HERE,
        source_files=[Path(__file__).resolve(), HERE / "VelocityReadback.h", SHARED / "build.py"],
    )


if __name__ == "__main__":
    main()
