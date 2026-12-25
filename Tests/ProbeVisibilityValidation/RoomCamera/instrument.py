"""Build-time instrumentation for a single isolated 2K camera qualification process.

No source file or stock binary is rewritten. Each hook has exactly one expected
site in the current build. Unsupported source revisions fail before compilation.
"""

def transform(path, source):
    def replace(needle, replacement):
        nonlocal source
        if source.count(needle) != 1:
            raise ValueError(f"{path.name}: expected exactly one {needle[:64]}")
        source = source.replace(needle, replacement)

    if path.name == "DiffuseGI.cpp":
        replace("namespace RVX\n{", '#include "CameraSession.h"\n\nnamespace RVX\n{')
        replace("        uint64 sequence = 0;", """        RoomCamera::Record probe;
        uint64 sequence = 0;""")
        replace("sizeof(PointBounce::Counters) : PointBounce::RVX_GI_BASE_BYTES",
                "RoomCamera::RVX_AUDIT_BYTES : PointBounce::RVX_GI_BASE_BYTES")
        replace("        constexpr PointBounce::Counters zero{};", """
        using namespace RoomCamera;
        if (!context.pointBounceProbe || !frame->pointLight.lightId)
            return fail("Expected controlled room point-bounce recipe");
        if (!trial)
        {
            trial = std::make_unique<Session>();
            if (!trial->Start(this, *m_device, *m_submissions))
                return fail("Room camera initialization failed");
        }
        if (trial->owner != this || !trial->Plan(graph, context, frame->pointLight, frame->probe))
            return fail("Room camera recording failed");
        struct CancelUnpublished
        {
            RoomCamera::Record& pending;
            bool armed = true;
            ~CancelUnpublished()
            {
                if (armed) (void)RoomCamera::trial->cache->Cancel(pending.work.ticket);
            }
        } cancel{frame->probe};
        std::array<uint32, RVX_AUDIT_BYTES / 4> zero{};
        zero[58] = 0x47323731u;
        zero[59] = trial->apply;
        zero[60] = frame->probe.work.usesHistory;
        zero[61] = frame->width;
        zero[62] = frame->height;
        zero[63] = trial->partitionMode;""")
        replace("m_pending.push_back(frame); error.clear();", "m_pending.push_back(frame); cancel.armed=false; error.clear();")
        replace('if(!graph.AddPass<PassData>("DiffuseGICounterClear",RenderGraphPassType::Copy,',
                '''if(!graph.AddGraphCallback("RoomProbeCopy", context, [&](RenderGraph& owner)
        {
            owner.AddPass<PassData>("DiffuseGICounterClear", RenderGraphPassType::Copy,
                RenderGraphQueueAffinity::Graphics,''')
        replace("d.frame=frame; b.Read(frame->zeroHandle,", """d.frame=frame;
              b.Read(frame->probe.work.output, RHIResourceState::CopySource);
              b.Read(frame->zeroHandle,""")
        replace("0, 0, d.frame->CounterBytes());\n            })) return fail",
                """0, 0, d.frame->CounterBytes());
                auto* field = c.GetBuffer(d.frame->probe.work.output);
                if (!field)
                {
                    c.MarkExecutionFailed("Missing room probe buffer");
                    return;
                }
                c.Commands().CopyBuffer(field, d.frame->counters.Get(), 0, 256, sizeof(ResidentProbeCache::Grid));
            });
        })) return fail""")
        replace("{ frame->completion=completion; return true; }", """{
                auto& r = frame->probe;
                if (!RoomCamera::trial || !r.graph || completion.count != 1 ||
                    !RoomCamera::trial->cache->Submitted(*r.graph, r.work.ticket, completion.points[0]))
                {
                    RVX_RENDER_ERROR("Room probe submission rejected at {}, points={}", sequence, completion.count);
                    return false;
                }
                r.graph = nullptr;
                frame->completion=completion;
                return true;
            }""")
        replace("{ std::erase_if(m_pending,[](const auto& frame){return frame->completion.count==0;}); }",
                """{
        for (auto& f : m_pending)
            if (!f->completion.count && RoomCamera::trial)
                (void)RoomCamera::trial->cache->Cancel(f->probe.work.ticket);
        std::erase_if(m_pending,[](const auto& frame){return frame->completion.count==0;});
    }""")
        replace("            frame->presented=true;", """        {
            // The framework issues NotifyPresented only for a qualified history commit.
            (void)RoomCamera::trial->cache->Presented(frame->probe.work.ticket, RHIPresentResult::Presented, true);
            frame->presented=true;
        }""")
        replace("            frame->abandoned=true;", """        {
            (void)RoomCamera::trial->cache->Presented(frame->probe.work.ticket, RHIPresentResult::NotPresented, false);
            frame->abandoned=true;
        }""")
        replace("std::memcpy(counts.data(), bytes, static_cast<size_t>(frame->CounterBytes()));",
                """std::memcpy(counts.data(), bytes, sizeof(counts));
                RoomCamera::trial->Write(frame->probe, bytes);
                if (!RoomCamera::trial->log) counts[1] = 1;""")
        replace("    { m_pending.clear(); m_completed={};", """    {
        if (RoomCamera::trial && RoomCamera::trial->owner == this)
            RoomCamera::trial.reset();
        m_pending.clear(); m_completed={};""")
    elif path.name == "ResidentProbeCache.cpp":
        # The sample can place unrelated passes on Compute or Copy. Reject
        # any graph that actually moved a producer or the field copy off Graphics.
        replace("""m_recording || sequence <= m_lastSequence ||
        graph.GetQueueExecutionMode() != RenderGraph::QueueExecutionMode::GraphicsOnly""",
                "m_recording || sequence <= m_lastSequence")
        replace("""!graph.GetCompileStats().compileValid || graph.GetCompileStats().finalQueuePolicy != RGQueuePolicy::GraphicsOnly)
        return false;""", """!graph.GetCompileStats().compileValid)
        return false;
    const auto diagnostics = graph.GetDiagnostics();
    size_t indexOfCopy = m_recording->passOffset;
    if (m_recording->count) indexOfCopy += 3;
    if (m_recording->classification) indexOfCopy += 2;
    if (!(m_ready && m_target.power == RVX_REFERENCE_POWER)) ++indexOfCopy;
    if (m_recording->validation) ++indexOfCopy;
    if (!graph.DidPassSucceed(indexOfCopy, "DiffuseGICounterClear")) return false;
    for (size_t i = m_recording->passOffset; i <= indexOfCopy; ++i)
    {
        if (i >= diagnostics.passes.size() || diagnostics.passes[i].index != i ||
            diagnostics.passes[i].executionQueue != RenderGraph::DiagnosticExecutionQueue::Graphics)
            return false;
    }""")
        replace('graph.AddPass<Check>("ProbeStatus", RenderGraphPassType::Copy,',
                'graph.AddPass<Check>("ProbeStatus", RenderGraphPassType::Copy, RenderGraphQueueAffinity::Graphics,')
    elif path.name == "SampleRunner.cpp":
        replace("    int SampleRunner::Run(int argc, char* argv[]) const", """    bool UpdateCameraLamp(SampleContext&, uint64);
    int SampleRunner::Run(int argc, char* argv[]) const""")
        replace("                    const uint64 nextLogicalTick =", """
                    if (deterministicEpochActive &&
                        (ahead || !UpdateCameraLamp(context, deterministicTick + 1)))
                    {
                        error = "Room camera lost its deterministic ECS light";
                        engine.RequestShutdown();
                        break;
                    }
                    const uint64 nextLogicalTick =""")
        replace("                        if (qualificationTargetFrame && waitResult.Reached())", """
                        if (deterministicEpochActive && waitResult.Reached())
                            std::printf("G27Tick %llu %llu\\n",
                                static_cast<unsigned long long>(deterministicTick),
                                static_cast<unsigned long long>(targetSequence));
                        if (qualificationTargetFrame && waitResult.Reached())""")
        source = '#include <cstdio>\n' + source
        import motion
        source = motion.transform(source)
    elif path.name == "AuthoredLivingRoomSample.cpp":
        source = '#include "Scene/ECS/Fragments.h"\n#include "Scene/ECS/RenderFragments.h"\n#include <cstdlib>\n' + source
        replace("bool AuthoredLivingRoomSample::Setup", """
namespace { SceneECS::SceneEntityRef cameraLamp{}; }

bool UpdateCameraLamp(SampleContext& context, uint64 tick)
{
    auto& scene = context.scene;
    if (!cameraLamp.IsValid() || scene.GetEntityRef(cameraLamp.entity) != cameraLamp)
        return false;
    const auto* source = scene.GetRegistry().TryGet<SceneECS::Light>(cameraLamp.entity);
    const auto* transform = scene.GetRegistry().TryGet<SceneECS::LocalTransform>(cameraLamp.entity);
    if (!source || !transform || source->type != SceneECS::LightType::Point ||
        source->intensityUnit != SceneECS::LightIntensityUnit::Candela ||
        source->castsShadows || source->range != .34f || source->color != Vec3(1.0f))
        return false;
    char value[4]{};
    size_t count = 0;
    if (getenv_s(&count, value, sizeof(value), "RVX_G27_PULSE") || count != 2)
        return false;
    if (value[0] == '0') return true;
    if (value[0] != '1') return false;
    auto light = *source;
    auto pose = *transform;
    const float power = tick >= 20 && tick < 40 ? 0.f : tick >= 60 && tick < 80 ? 40.f : 20.f;
    float x = tick >= 80 && tick < 100 ? 2.05f : 1.05f;
    if (tick >= 77 && tick < 80) x = 1.05f + .25f * static_cast<float>(tick - 76);
    if (light.intensity != power)
    {
        light.intensity = power;
        if (!scene.SetFragment<SceneECS::Light>(cameraLamp.entity, light)) return false;
    }
    if (pose.translation.x != x)
    {
        pose.translation.x = x;
        if (!scene.SetLocalTransform(cameraLamp.entity, pose)) return false;
    }
    return true;
}

bool AuthoredLivingRoomSample::Setup""")
        replace("if (!CreateSampleShowcaseLight(context, light).IsValid())",
                "cameraLamp = CreateSampleShowcaseLight(context, light);\n        if (!cameraLamp.IsValid())")
    else:
        raise ValueError(path)
    return source
