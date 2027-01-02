#pragma once

// Only included in the isolated RoomCamera qualification translation unit.
#include "RoomKernels.h"
#include "RayTracing/ResidentProbeCache.h"
#include "Render/Renderer/RenderScene.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string_view>

namespace RVX::RoomCamera
{
    constexpr uint32 RVX_AUDIT_BYTES = 4880 + 80 * 48 * 32;
    static_assert(sizeof(PointBounce::Counters) == 232);
    static_assert(256 + sizeof(ResidentProbeCache::Grid) == 4880);

    struct Record
    {
        ResidentProbeCache::Recording work{};
        RenderGraph* graph = nullptr; // Only used through NotifySubmission on the render owner.
        uint64 tick = 0;
        Mat4 viewProjection{};
    };

    inline std::wstring Setting(const wchar_t* key)
    {
        wchar_t value[2048]{};
        size_t count = 0;
        return _wgetenv_s(&count, value, std::size(value), key) == 0 && count ? value : L"";
    }

    // A single renderer and one fixed authored room per validation process.
    // The fixture AS is immutable. Its lifetime and revision are independent
    // of the main camera TLAS, which still supplies the G1 reference.
    struct Session
    {
        RoomKernels pipelines;
        std::unique_ptr<ResidentProbeCache> cache;
        std::ofstream log;
        const void* owner = nullptr;
        bool apply = false;
        uint32 partitionMode = 0;
        uint64 lastCut = 0;

        bool Start(const void* renderer, IRHIDevice& device, RenderSubmissionTracker& tracker)
        {
            namespace fs = std::filesystem;
            const fs::path root = fs::path(__FILE__).parent_path().parent_path().parent_path().parent_path();
            const fs::path home = fs::canonical(root / "build/G27");
            const fs::path output = Setting(L"RVX_G27_OUTPUT");
            const auto partition = Setting(L"RVX_G27_PARTITION");
            if (partition != L"0" && partition != L"1" && partition != L"2")
                return false;
            partitionMode = partition.front() - L'0';
            const auto mode = Setting(L"RVX_G27_APPLY");
            if ((mode != L"1" && mode != L"0") || !output.is_absolute() ||
                fs::canonical(output).parent_path() != home || fs::exists(output / "frames.bin"))
                return false;
            log.open(output / "frames.bin", std::ios::binary);
            apply = mode == L"1";
            owner = renderer;
            if (!log || !pipelines.Initialize(device, Setting(L"RVX_G27_DXIL"),
                root / "build/win_x64_gfx24_hardware_rt_release/Tests/Fixtures/ProbeVisibility/room.bin", partitionMode != 0))
                return false;
            ResidentProbeCache::Grid receivers{};
            size_t i = 0;
            for (int x = -8; x <= 8; ++x)
                for (int z = -8; z <= 8; ++z)
                    receivers[i++] = {1.05f + x * .0075f, 2.8790009f - .0001f, -3.03f + z * .0075f, 0};
            cache = std::make_unique<ResidentProbeCache>(device, tracker, pipelines.kernels, receivers,
                                                         ResidentProbeCache::Schedule::Overlap);
            return true;
        }

        bool Plan(RenderFeatureGraphBuilder& builder, const RenderPassRecordContext& context,
                  const PointBounce::Light& light, Record& record)
        {
            const auto& id = context.featureFrameIdentity;
            const auto& view = context.featureViewIdentity;
            if (!cache || !context.renderScene || !view.IsValid() || !id.IsValid() ||
                context.view.viewportWidth != 2560 || context.view.viewportHeight != 1440 ||
                !light.sampleLightCone || light.positionRange.w != .34f ||
                light.positionRange.y != 2.32f || light.positionRange.z != -3.45f ||
                Vec3(light.colorCandela) != Vec3(1.0f))
                return false;
            const uint64 cut = context.renderScene->GetView().cameraCutRevision;
            if (lastCut != cut)
            {
                cache->Invalidate();
                lastCut = cut;
            }
            ResidentProbeTarget target;
            target.world = view.sceneRuntimeId;
            target.geometry = 1;
            target.lighting = light.lightId;
            target.viewEpoch = view.cameraEntityPacked;
            target.surface = id.surfaceGeneration;
            target.lightPosition = {light.positionRange.x, light.positionRange.y, light.positionRange.z};
            target.power = light.colorCandela.w;
            record.tick = context.effectTime.simulationTick;
            record.viewProjection = context.view.jitteredViewProjectionMatrix;
            return builder.AddGraphCallback("RoomResidentProbe", context, [&](RenderGraph& graph)
            {
                ResidentProbeScene scene{pipelines.tlas, {pipelines.blas}, {}};
                const auto access = MakeRHIBufferAccessSnapshot(
                    RHIResourceState::AccelerationStructureRead, RHIShaderStage::AllRayTracing);
                scene.storage = graph.ImportBuffer(RHIBufferRef(scene.tlas->GetStorageBuffer()), access);
                graph.SetExportAccess(scene.storage, access.uniformAccess);
                if (auto work = cache->Record(graph, id.frameSequence, target, scene, 0.0f))
                {
                    record.work = *work;
                    record.graph = &graph;
                }
            }) && record.graph;
        }

        void Write(const Record& r, const void* bytes)
        {
            const auto& work = r.work;
            const std::array<uint64, 4> header{
                work.ticket.sequence, r.tick, work.count, static_cast<uint64>(work.usesHistory)};
            log.write(reinterpret_cast<const char*>(header.data()), sizeof(header));
            log.write(reinterpret_cast<const char*>(&r.viewProjection), 64);
            log.write(static_cast<const char*>(bytes), RVX_AUDIT_BYTES);
        }
    };

    // Never linked into the runtime target. Release on owner shutdown.
    static std::unique_ptr<Session> trial;
}
