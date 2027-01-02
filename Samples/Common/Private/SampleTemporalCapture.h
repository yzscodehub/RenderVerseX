#pragma once

#include "SampleVirtualGeometry.h"
#include "Core/Hash/SHA256.h"
#include "Engine/RenderRuntimeDiagnostics.h"
#include "Render/Features/RenderFeatureTypes.h"
#include "Render/RenderDiagnostics.h"
#include "RenderContracts/RenderPipelineProfile.h"
#include "Samples/SampleRunner.h"
#include "Samples/SampleScreenshotWriter.h"
#include "Samples/ShowcaseGpuPassReport.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace RVX
{
    namespace SampleTemporalDetail
    {
        // Repeated queries may share one slot. A hit and an underfilled
        // observation must use different slots in the same freshly cleared table.
        [[nodiscard]] constexpr bool SupportsRadianceQueries(
            uint64 written, uint64 overflow, uint32 hits, uint32 underfilled, uint32 poisoned) noexcept
        {
            const uint64 minimum = (hits ? 4u : 0u) + (underfilled ? 1u : 0u);
            return written >= minimum && (!poisoned || overflow != 0u);
        }

        static_assert(SupportsRadianceQueries(0, 0, 0, 0, 0));
        static_assert(!SupportsRadianceQueries(0, 0, 0, 1, 0));
        static_assert(SupportsRadianceQueries(1, 0, 0, 9, 0));
        static_assert(!SupportsRadianceQueries(3, 0, 1, 0, 0));
        static_assert(SupportsRadianceQueries(4, 0, 9, 0, 0));
        static_assert(!SupportsRadianceQueries(4, 1, 1, 1, 0));
        static_assert(SupportsRadianceQueries(5, 0, 1, 1, 0));
        static_assert(!SupportsRadianceQueries(5, 0, 1, 1, 1));
        static_assert(SupportsRadianceQueries(5, 1, 9, 9, 9));
        static_assert(SupportsRadianceQueries(0, 1, 0, 0, 1));
    }

    [[nodiscard]] inline nlohmann::json SerializeDeferredDirectWork(
        const DeferredDirectInstancingDiagnostics& work)
    {
        return {
            {"requested", work.requested}, {"frameSequence", work.frameSequence},
            {"preflightSucceeded", work.preflightSucceeded},
            {"plannedPackets", work.plannedPackets}, {"plannedBatches", work.plannedBatches},
            {"executedPackets", work.executedPackets}, {"draws", work.draws},
            {"instances", work.instances}, {"batches", work.batches},
            {"fallbackBatches", work.fallbackBatches}
        };
    }

    // One host run, with no retained screenshots or renderer-owned pointers.
    class SampleTemporalCapture final
    {
    public:
        [[nodiscard]] bool Prepare(const SampleRunnerCLIOptions& options, std::string& error)
        {
            if (options.captureWindow == 1)
                return true;

            m_firstTick = options.captureTick - options.captureWindow + 1;
            m_lastTick = options.captureTick;
            m_width = options.common.width;
            m_height = options.common.height;
            m_requestedBackend = options.common.backend;
            m_deferredInstancing = options.deferredDirectInstancing;
            m_virtualGeometry = !options.virtualGeometryDescriptor.empty();
            m_geometrySurfaces = options.captureGeometrySurfaces;
            m_internalMixedWorld = options.internalMixedWorld;
            m_roomGIHistory = options.roomGI && options.roomGIView == RenderDiffuseGIDiagnosticView::TemporalDiffuse;
            m_sceneGI = options.sceneGI;
            m_sceneGISamples = options.sceneGISamples;
            m_sceneGISamplingFlags = options.sceneGISampling.Flags();
            m_sceneGISurfaceMode = options.sceneGISampling.surfaceMode;
            m_sceneGIRadianceMode = options.sceneGISampling.radianceMode;
            m_sceneGIAdaptiveMode = options.sceneGISampling.adaptiveMode;
            m_finalImage = options.common.screenshotPath;
            m_manifest = Sibling("-window.json");
            std::vector<std::filesystem::path> paths{m_manifest, m_finalImage};
            for (uint64 tick = m_firstTick; tick < m_lastTick; ++tick)
                paths.push_back(ImagePath(tick));
            for (const auto& path : {options.common.reportPath, options.startupReportPath,
                                     options.assessmentReportPath})
            {
                if (!path.empty())
                    paths.push_back(path);
            }

            // Reserve the namespace for the temporary siblings too. A stale
            // partial writer must be detected before the first readback.
            const auto outputCount = paths.size();
            for (size_t i = 0; i < outputCount; ++i)
            {
                auto pending = paths[i];
                pending += ".pending";
                paths.push_back(std::move(pending));
            }
            std::vector<std::filesystem::path> normalized;
            for (const auto& path : paths)
            {
                std::error_code ec;
                const auto status = std::filesystem::symlink_status(path, ec);
                if (path.filename().empty() || status.type() != std::filesystem::file_type::not_found ||
                    (ec && ec != std::errc::no_such_file_or_directory))
                {
                    error = "Capture window output already exists or cannot be inspected: " + path.string();
                    return false;
                }
                auto name = std::filesystem::weakly_canonical(std::filesystem::absolute(path, ec), ec);
                if (ec)
                {
                    error = "Could not resolve capture window output: " + path.string();
                    return false;
                }
#ifdef _WIN32
                auto lower = name.native();
                std::transform(lower.begin(), lower.end(), lower.begin(),
                    [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
                name = lower;
#endif
                if (std::find(normalized.begin(), normalized.end(), name) != normalized.end())
                {
                    error = "Capture window output paths overlap: " + path.string();
                    return false;
                }
                normalized.push_back(std::move(name));
            }
            return true;
        }

        [[nodiscard]] bool Enabled() const noexcept { return m_firstTick != 0; }
        [[nodiscard]] bool Contains(uint64 tick) const noexcept
        {
            return Enabled() && tick >= m_firstTick && tick <= m_lastTick;
        }
        void SelectVirtualGeometry(const Resource::VirtualGeometryStreamDesc& desc)
        {
            m_geometry = desc;
        }

        [[nodiscard]] uint64 RequestId(uint64 tick) const noexcept
        {
            return Contains(tick) ? tick - m_firstTick + 1 : 1;
        }

        [[nodiscard]] bool Append(
            uint64 tick, uint64 target, const RenderDiagnosticsSnapshot& diagnostics,
            const EngineRenderRuntimeDiagnostics& engine, uint64 sceneRuntimeId,
            RenderPipelineRecipe recipe, RenderQualityTier quality,
            const RenderExecutionBuildIdentity& build, std::string& error)
        {
            const auto& capture = diagnostics.lastCapture;
            const auto& feature = diagnostics.frameFeatures;
            const auto& receipt = feature.executionReceipt;
            const auto& identity = receipt.frameIdentity;
            const auto& view = receipt.viewIdentity;
            const auto& scene = diagnostics.sceneValues;
            const auto& jitter = receipt.postProcess.currentJitterPixels;
            const auto reject = [&](const char* reason)
            {
                error = "Capture window tick " + std::to_string(tick) + ": " + reason;
                return false;
            };
            if (!Contains(tick) || tick != m_firstTick + m_frames.size() || !target ||
                (m_previousSequence && target != m_previousSequence + 1) ||
                diagnostics.lastPublishedFrameSequence != target ||
                diagnostics.lastSubmittedFrameSequence != target ||
                diagnostics.lastPresentedFrameSequence != target ||
                !capture.IsComplete() || capture.kind != RenderFrameCaptureKind::Color ||
                capture.requestId != RequestId(tick) || capture.frameSequence != target ||
                capture.width != m_width || capture.height != m_height ||
                diagnostics.surfaceWidth != m_width || diagnostics.surfaceHeight != m_height)
                return reject("capture, publication, submission and presentation must match exactly");

            if (!engine.available || engine.requiredSceneFrameSequence != target ||
                !engine.temporalEpoch || !engine.cameraIdentity || !sceneRuntimeId ||
                !scene.available || scene.frameSequence != target ||
                !scene.requiredSceneRevision || scene.requiredSceneRevision != engine.requiredSceneRevision ||
                scene.appliedSceneRevision < scene.requiredSceneRevision ||
                identity.sceneRevision != scene.requiredSceneRevision ||
                identity.surfaceGeneration != diagnostics.surfaceGeneration ||
                !identity.surfaceGeneration || !identity.configurationRevision ||
                view.sceneRuntimeId != sceneRuntimeId || view.cameraEntityPacked != engine.cameraIdentity ||
                view.role != ViewRole::Main || view.subViewIndex != 0 ||
                (m_previousSequence && (m_epoch != engine.temporalEpoch ||
                    m_surface != identity.surfaceGeneration || m_configuration != identity.configurationRevision ||
                    m_scene != sceneRuntimeId || m_camera != engine.cameraIdentity)))
                return reject("scene, epoch, camera, surface or configuration changed unexpectedly");

            if (!feature.available || !feature.renderAttempted || !feature.rendered ||
                !feature.graphBuilt || !feature.graphCompiled || feature.frameSequence != target ||
                !receipt.IsStructurallyValid() || !receipt.available || !receipt.graphComposed ||
                !receipt.executionSucceeded || !receipt.presented || !receipt.succeeded ||
                identity.frameSequence != target || receipt.backend != diagnostics.backend ||
                receipt.requestedRecipe != recipe || receipt.resolvedRecipe != recipe ||
                receipt.quality != quality || receipt.profileHash != ComputeRenderPipelineProfileHash(recipe, quality) ||
                (build.IsEmpty() ? !receipt.build.IsEmpty() : !build.IsStructurallyValid() || receipt.build != build) ||
                !std::isfinite(jitter.x) || !std::isfinite(jitter.y))
                return reject("missing or mismatched successful render execution receipt");

            const bool fallback = receipt.postProcess.fallbackUsed ||
                receipt.ambientOcclusion.fallbackUsed ||
                std::any_of(receipt.features.begin(), receipt.features.end(),
                    [](const auto& featureReceipt) { return featureReceipt.fallbackUsed; });
            if (fallback || !receipt.postProcess.taaExecuted || !receipt.lighting.iblExecutionReady ||
                !receipt.ambientOcclusion.executed || !receipt.ambientOcclusion.lightingConsumerExecuted)
                return reject("missing TAA, IBL or ambient occlusion execution or unexpected fallback");

            const auto& work = feature.instancing.deferred;
            if (work.requested != m_deferredInstancing ||
                (m_deferredInstancing && (work.frameSequence != target || !work.preflightSucceeded ||
                    !work.batches || work.fallbackBatches || work.plannedBatches != work.batches ||
                    !work.draws || work.draws >= work.instances || work.instances != work.executedPackets ||
                    work.executedPackets != work.plannedPackets)))
                return reject("missing or incomplete same-frame Deferred Direct batches");

            const auto& policy = feature.policy;
            const auto& report = policy.executionReport;
            const auto& culling = feature.gpuDrivenCulling;
            if (!policy.reportAvailable || !policy.planAvailable || report.frameSequence != target ||
                policy.selectedPlan.frameSequence != target || report.status != RenderExecutionStatus::Completed)
                return reject("missing current-frame submission plan or execution report");
            if (report.executedTier != GPUDrivenTier::Direct &&
                (!culling.enabled || !culling.graphPassRecorded || !culling.gpuExecutionRecorded ||
                 !culling.opaqueIndirectSubmitted || !culling.opaqueGpuDrivenIndirectBatchCount ||
                 !culling.opaqueGpuDrivenSubmittedSourcePacketCount))
                return reject("missing indirect work for the selected submission tier");

            if (m_internalMixedWorld)
            {
                const auto& order = feature.instancing;
                if (order.recordedOpaqueSourceOrderHash == 0 || (m_virtualGeometry
                        ? order.directOpaqueObjectSequenceHash != 0
                        : order.directOpaqueObjectSequenceHash != order.recordedOpaqueSourceOrderHash))
                    return reject("incomplete or contradictory mixed source packet order");
            }
            if (m_geometrySurfaces &&
                !SampleVirtualGeometry::MatchingSurfaces(capture, target, RequestId(tick)))
                return reject("missing same-frame GBuffer, depth or velocity evidence");
            if (m_virtualGeometry)
            {
                const auto pass = std::find_if(report.passes.begin(), report.passes.end(),
                    [](const auto& p) { return p.pass == RenderPassKind::Opaque; });
                if (pass == report.passes.end() || pass->status != RenderExecutionStatus::Completed ||
                    policy.selectedPlan.viewPolicy.selectedTier != GPUDrivenTier::Direct ||
                    report.executedTier != GPUDrivenTier::Direct ||
                    pass->directLane.executedDrawCount != culling.opaqueDirectDrawCount ||
                    !pass->directLane.executedCountsAvailable ||
                    !SampleVirtualGeometry::Matches(capture, target, RequestId(tick),
                        pass->virtualGeometryBatchCount, pass->virtualGeometryCommandCount) ||
                    !m_geometry || capture.virtualGeometry->meshIndex != m_geometry->source.meshIndex ||
                    capture.virtualGeometry->modelDigest != m_geometry->source.modelDigest ||
                    capture.virtualGeometry->meshDigest != m_geometry->source.meshDigest ||
                    capture.virtualGeometry->directoryDigest != m_geometry->directoryDigest ||
                    !capture.virtualGeometry->visibleTriangles || !capture.virtualGeometry->nonEmptyCommands)
                    return reject("empty, missing or mismatched virtual geometry draw");
            }

            nlohmann::json giEvidence;
            if (m_roomGIHistory)
            {
                const auto& gi = feature.diffuseGI;
                if (receipt.backend != m_requestedBackend ||
                    (receipt.backend != RHIBackendType::DX12 && receipt.backend != RHIBackendType::Vulkan) ||
                    policy.selectedPlan.viewPolicy.selectedTier != GPUDrivenTier::Direct ||
                    report.executedTier != GPUDrivenTier::Direct ||
                    feature.instancing.requestedMode != RenderInstancingMode::Auto ||
                    receipt.postProcess.exposureMode != RenderExposureMode::ManualEV100 ||
                    !receipt.postProcess.exposureRequested || !receipt.postProcess.exposureExecuted)
                    return reject("GI history requires the requested DX12 or Vulkan backend, Direct, "
                                  "automatic instancing and manual exposure");
                if (!feature.diffuseGIRequested || !gi.completed || gi.frameSequence != target ||
                    gi.historyFrameSequence != target || !gi.historySampled || !gi.historyCommitted ||
                    !gi.rays || !gi.hits || gi.hits > gi.rays ||
                    gi.invalidSamples || gi.failureMask || gi.reflectedRays)
                    return reject("missing or invalid same-frame diffuse GI history readback");

                constexpr std::array<std::string_view, 7> required{
                    "DiffuseGICounterClear", "RayTracedDiffuseGI", "DiffuseGISpatial1",
                    "DiffuseGISpatial2", "DiffuseGITemporalResolve",
                    "DiffuseGIReplacement", "DiffuseGIDiagnosticReadback"};
                const RenderFeatureExecutionReceipt* diffuse = nullptr;
                const RenderFeatureExecutionReceipt* reflection = nullptr;
                for (const auto& entry : receipt.features)
                {
                    const bool ownsGI = entry.featureId == BuiltinRenderFeatureIds::DiffuseGI;
                    const bool ownsReflection = entry.featureId == BuiltinRenderFeatureIds::ReflectionResolve;
                    for (const auto& name : entry.graphPassNames)
                    {
                        if (name.starts_with("SSR") || (!ownsGI &&
                            (name.starts_with("DiffuseGI") || name == "RayTracedDiffuseGI")))
                            return reject("unexpected SSR or misplaced GI work in history capture");
                    }
                    if (!ownsGI && !ownsReflection)
                        continue;
                    auto& owner = ownsGI ? diffuse : reflection;
                    if (owner || entry.phase != (ownsGI ? RenderFeaturePhase::Lighting : RenderFeaturePhase::Reflection) ||
                        entry.requirement != RenderFeatureRequirement::Required || entry.featureSchemaVersion != 1 ||
                        !entry.selected || !entry.readiness.executed || entry.fallbackUsed ||
                        entry.contractCompletedWithoutGraphWork != !ownsGI ||
                        entry.executedGraphPassCount != entry.graphPassCount ||
                        entry.graphPassNames.size() != entry.graphPassCount)
                        return reject("ambiguous or incomplete history feature execution");
                    owner = &entry;
                }
                if (!diffuse || !reflection || reflection->graphPassCount != 0 ||
                    !std::equal(required.begin(), required.end(),
                                diffuse->graphPassNames.begin(), diffuse->graphPassNames.end()))
                    return reject("expected only ordered diffuse GI execution and idle reflection");
                giEvidence = {
                    {"featureId", diffuse->featureId.value},
                    {"view", "history"}, {"requested", feature.diffuseGIRequested},
                    {"completed", gi.completed}, {"frameSequence", gi.frameSequence},
                    {"historyFrameSequence", gi.historyFrameSequence}, {"historySampled", gi.historySampled},
                    {"historyCommitted", gi.historyCommitted}, {"rays", gi.rays}, {"hits", gi.hits},
                    {"invalidSamples", gi.invalidSamples}, {"failureMask", gi.failureMask},
                    {"reflectedRays", gi.reflectedRays}, {"executedPasses", diffuse->graphPassNames}
                };
            }

            if (m_sceneGI)
            {
                const auto& gi = feature.diffuseGI;
                if (!feature.diffuseGIRequested || !gi.completed || gi.frameSequence != target ||
                    !gi.historyCommitted || gi.historyFrameSequence != target ||
                    !gi.sceneGI || gi.sceneGI->litReflections != (*m_sceneGI == "lit") ||
                    gi.sceneGI->shadowTruncated || gi.invalidSamples || gi.failureMask)
                    return reject("missing or rejected same-frame scene GI readback");
                const auto& sceneGI = *gi.sceneGI;
                if (!MatchesSampleSceneGISampling(sceneGI, m_sceneGISamplingFlags, capture.width, capture.height,
                                                  m_sceneGISurfaceMode, target, m_sceneGIRadianceMode,
                                                  m_sceneGIAdaptiveMode,
                                                  HasSampleSceneGIAdaptiveHistory(gi.historySampled, receipt.postProcess)) ||
                    (m_sceneGISamplingFlags && (*m_sceneGI != "diffuse" || m_sceneGISamples != 1 ||
                     gi.reflectedRays || !HasSampleSceneGISamplingBudget(
                         sceneGI, gi.rays, gi.hits, gi.transmissionSegments))))
                    return reject("missing or mismatched same-frame scene GI sampling evidence");
                giEvidence = {
                    {"lightContentKey", sceneGI.lightContentKey}, {"directionalCount", sceneGI.directionalCount},
                    {"pointCount", sceneGI.pointCount}, {"spotCount", sceneGI.spotCount},
                    {"receivers", sceneGI.receivers}, {"lightEvaluations", sceneGI.lightEvaluations},
                    {"shadowRays", sceneGI.shadowRays}, {"shadowVisible", sceneGI.shadowVisible},
                    {"shadowTruncated", sceneGI.shadowTruncated}, {"materials", sceneGI.materials},
                    {"textures", sceneGI.textures}, {"indexBuffers", sceneGI.indexBuffers},
                    {"normalBuffers", sceneGI.normalBuffers}, {"tangentBuffers", sceneGI.tangentBuffers},
                    {"uvBuffers", sceneGI.uvBuffers}, {"tablesReused", sceneGI.tablesReused},
                    {"litReflections", sceneGI.litReflections}
                };
                if (sceneGI.sampling)
                {
                    const auto& sampling = *sceneGI.sampling;
                    giEvidence["sampling"] = {
                        {"version", sampling.version}, {"flags", sampling.flags},
                        {"samples", sampling.samples}, {"segmentLimit", sampling.segmentLimit},
                        {"tracedReceivers", sampling.tracedReceivers}, {"sharedReceivers", sampling.sharedReceivers},
                        {"maskCandidates", sampling.maskCandidates}, {"fastMaskCandidates", sampling.fastMaskCandidates},
                        {"ignoredMaskCandidates", sampling.ignoredMaskCandidates}
                    };
                    if (sampling.screen)
                    {
                        const auto& screen = *sampling.screen;
                        giEvidence["sampling"]["screen"] = {
                            {"attempted", screen.attempted}, {"proposed", screen.proposed},
                            {"reused", screen.reused}, {"hardwareFirst", screen.hardwareFirst},
                            {"matched", screen.matched}, {"differentMaterial", screen.differentMaterial},
                            {"differentPosition", screen.differentPosition}, {"differentNormal", screen.differentNormal},
                            {"differentTransport", screen.differentTransport}, {"eligibleSlots", screen.eligibleSlots},
                            {"sceneBlocked", screen.sceneBlocked}
                        };
                    }
                    if (sampling.gather)
                    {
                        const auto& required = RVX_SAMPLE_SCENE_GI_GATHER_PASSES;
                        const auto owner = std::find_if(receipt.features.begin(), receipt.features.end(),
                            [](const auto& entry) { return entry.featureId == BuiltinRenderFeatureIds::DiffuseGI; });
                        if (owner == receipt.features.end() || owner->executedGraphPassCount != required.size() ||
                            !std::equal(required.begin(), required.end(),
                                        owner->graphPassNames.begin(), owner->graphPassNames.end()))
                            return reject("incorrect scene GI gather pass sequence");
                        auto& gather = giEvidence["sampling"]["gather"];
                        for (const auto& [name, value] : SampleSceneGIGatherFields(*sampling.gather))
                            gather[name] = value;
                    }
                    if (sampling.surfaceCache)
                    {
                        const auto& cache = *sampling.surfaceCache;
                        auto& observed = giEvidence["sampling"]["surfaceCache"];
                        observed["mode"] = GetRenderSceneGISurfaceModeName(cache.mode);
                        for (const auto& [name, value] : SampleSceneGISurfaceFields(cache))
                            observed[name] = value;
                    }
                    if (sampling.radianceCache)
                    {
                        const auto& cache = *sampling.radianceCache;
                        // An older source can predate the window. When recorded here its
                        // generation and minimum population are independently observable.
                        if (cache.sourceFrame && target - cache.sourceFrame <= m_frames.size())
                        {
                            const size_t age = static_cast<size_t>(target - cache.sourceFrame);
                            const auto& prior = m_frames.at(m_frames.size() - age);
                            const auto& source = prior.at("sceneGI").at("sampling").at("radianceCache");
                            if (prior.at("frameSequence") != cache.sourceFrame ||
                                source.at("generation") != cache.generation ||
                                !SampleTemporalDetail::SupportsRadianceQueries(
                                    source.at("written").get<uint64>(), source.at("overflow").get<uint64>(),
                                    cache.hits, cache.underfilled, cache.poisoned))
                                return reject("inconsistent scene GI radiance cache source");
                        }
                        auto& observed = giEvidence["sampling"]["radianceCache"];
                        observed["mode"] = GetRenderSceneGIRadianceModeName(cache.mode);
                        for (const auto& [name, value] : SampleSceneGIRadianceFields(cache))
                            observed[name] = value;
                    }
                    if (sampling.adaptive)
                    {
                        const auto& stats = *sampling.adaptive;
                        if (stats.sourceFrame && !m_frames.empty())
                        {
                            const auto& previous = m_frames.back();
                            if (previous.at("frameSequence") != stats.sourceFrame ||
                                previous.at("sourceSceneRevision") != identity.sceneRevision ||
                                previous.at("sceneGI").at("lightContentKey") != sceneGI.lightContentKey)
                                return reject("adaptive GI used a different presentation, scene revision or light set");
                        }
                        auto& observed = giEvidence["sampling"]["adaptive"];
                        observed["mode"] = GetRenderSceneGIAdaptiveModeName(stats.mode);
                        for (const auto& [name, value] : SampleSceneGIAdaptiveFields(stats))
                            observed[name] = value;
                    }
                }
            }

            const auto image = ImagePath(tick);
            if (!WriteNew(image, [&](const auto& temporary)
                { return WriteSampleScreenshotPPM(capture, temporary, &error); }, error))
                return false;
            std::string digest;
            if (!ReadImageDigest(image, digest))
                return reject("written PPM is incomplete or unreadable");

            nlohmann::json opaque = nullptr;
            for (const auto& pass : report.passes)
            {
                if (pass.pass != RenderPassKind::Opaque)
                    continue;
                if (const auto draws = pass.GetCompleteDrawCount())
                    opaque = *draws;
            }
            const auto leaf = image.filename().u8string();
            m_frames.push_back({{"tick", tick},
                                {"requestId", capture.requestId},
                                {"frameSequence", target},
                                {"sourceSceneRevision", identity.sceneRevision},
                                {"surfaceGeneration", identity.surfaceGeneration},
                                {"configurationRevision", identity.configurationRevision},
                                {"cameraIdentity", engine.cameraIdentity},
                                {"temporalEpoch", engine.temporalEpoch},
                                {"sceneRuntimeId", sceneRuntimeId},
                                {"image", std::string(leaf.begin(), leaf.end())},
                                {"imageSha256", digest},
                                {"visibleObjects", feature.visibleObjectCount},
                                {"opaqueDraws", opaque},
                                {"submission",
                                 {{"selectedTier", GetGPUDrivenTierName(policy.selectedPlan.viewPolicy.selectedTier)},
                                  {"executedTier", GetGPUDrivenTierName(report.executedTier)},
                                  {"tierFallbackReason", GetRenderPolicyReasonName(report.tierFallbackReason)},
                                  {"directOpaqueDraws", culling.opaqueDirectDrawCount},
                                  {"indirectOpaqueBatches", culling.opaqueGpuDrivenIndirectBatchCount},
                                  {"indirectSourcePackets", culling.opaqueGpuDrivenSubmittedSourcePacketCount}}},
                                {"transparentDraws", feature.transparent.executedDrawCount},
                                {"shadowDraws", feature.directionalShadow.drawCount},
                                {"localShadowDraws", feature.localLighting.localShadowCasterDrawCount},
                                {"jitterX", jitter.x},
                                {"jitterY", jitter.y},
                                {"taaExecuted", receipt.postProcess.taaExecuted},
                                {"historySampled", receipt.postProcess.historySampled},
                                {"stationaryRasterCoverage", feature.stationaryRasterCoverage},
                                {"windVelocityDraws", feature.windVelocityDraws},
                                {"historyCommitted", receipt.postProcess.historyCommitted},
                                {"historyResetReasons", static_cast<uint32>(receipt.postProcess.historyResetReasons)},
                                {"iblExecuted", receipt.lighting.iblExecutionReady},
                                {"aoExecuted", receipt.ambientOcclusion.executed},
                                {"aoConsumed", receipt.ambientOcclusion.lightingConsumerExecuted},
                                {"fallbackUsed", fallback},
                                {"executedObjectIdHash",
                                 feature.instancing.directOpaqueObjectSequenceHash
                                     ? nlohmann::json(feature.instancing.directOpaqueObjectSequenceHash)
                                     : nlohmann::json(nullptr)},
                                {"transparentOrderHash", feature.transparent.orderHash},
                                {"drawPlanHash", policy.measurement.drawPlanHash}});
            if (m_internalMixedWorld)
                m_frames.back()["recordedOpaqueSourceOrderHash"] = feature.instancing.recordedOpaqueSourceOrderHash;
            if (m_virtualGeometry)
            {
                m_frames.back()["virtualGeometry"] = SampleVirtualGeometry::Serialize(*capture.virtualGeometry);
                m_frames.back()["virtualGeometryBinding"] = SampleVirtualGeometry::Binding(*capture.virtualGeometry);
            }
            if (m_geometrySurfaces)
                m_frames.back()["geometrySurfaces"] = SampleVirtualGeometry::Surfaces(*capture.geometrySurfaces);
            if (m_deferredInstancing)
                m_frames.back()["deferredInstancing"] = SerializeDeferredDirectWork(work);
            if (m_roomGIHistory)
                m_frames.back()["diffuseGI"] = std::move(giEvidence);
            if (m_sceneGI)
            {
                const auto& gi = feature.diffuseGI;
                auto& row = m_frames.back();
                row["sceneGI"] = std::move(giEvidence);
                row["sceneGIRequest"] = *m_sceneGI;
                row["sceneGISamples"] = m_sceneGISamples;
                if (m_sceneGISamplingFlags)
                    row["sceneGISamplingFlags"] = m_sceneGISamplingFlags;
                if (m_sceneGISurfaceMode != RenderSceneGISurfaceMode::Disabled)
                    row["sceneGISurfaceMode"] = GetRenderSceneGISurfaceModeName(m_sceneGISurfaceMode);
                if (m_sceneGIRadianceMode != RenderSceneGIRadianceMode::Disabled)
                    row["sceneGIRadianceMode"] = GetRenderSceneGIRadianceModeName(m_sceneGIRadianceMode);
                if (m_sceneGIAdaptiveMode != RenderSceneGIAdaptiveMode::Disabled)
                    row["sceneGIAdaptiveMode"] = GetRenderSceneGIAdaptiveModeName(m_sceneGIAdaptiveMode);
                row["diffuseGI"] = {
                    {"featureId", BuiltinRenderFeatureIds::DiffuseGI.value},
                    {"requested", feature.diffuseGIRequested}, {"completed", gi.completed},
                    {"frameSequence", gi.frameSequence}, {"historyFrameSequence", gi.historyFrameSequence},
                    {"historySampled", gi.historySampled}, {"historyCommitted", gi.historyCommitted},
                    {"rays", gi.rays}, {"hits", gi.hits}, {"reflectedRays", gi.reflectedRays},
                    {"invalidSamples", gi.invalidSamples}, {"failureMask", gi.failureMask},
                    {"exposureStateContentHash", receipt.postProcess.exposureStateContentHash}
                };
                if (gi.sceneGI->sampling && (gi.sceneGI->sampling->screen || gi.sceneGI->sampling->gather))
                    row["diffuseGI"]["transmissionSegments"] = gi.transmissionSegments;
            }
            m_previousSequence = target;
            m_epoch = engine.temporalEpoch;
            m_surface = identity.surfaceGeneration;
            m_configuration = identity.configurationRevision;
            m_scene = sceneRuntimeId;
            m_camera = engine.cameraIdentity;
            return true;
        }

        [[nodiscard]] bool Publish(std::string& error) const
        {
            if (!Enabled() || m_frames.size() != m_lastTick - m_firstTick + 1)
            {
                error = "Capture window is incomplete";
                return false;
            }
            for (const auto& frame : m_frames)
            {
                std::string digest;
                if (!ReadImageDigest(ImagePath(frame.at("tick").get<uint64>()), digest) ||
                    frame.at("imageSha256") != digest)
                {
                    error = "Capture window image changed before publication";
                    return false;
                }
            }
            return WriteNew(m_manifest, [&](const auto& temporary)
            {
                const nlohmann::json manifest{
                    {"schema", "RVX.TemporalCaptureWindow"}, {"schemaVersion", 1},
                    {"width", m_width}, {"height", m_height}, {"frames", m_frames}};
                std::ofstream stream(temporary, std::ios::binary);
                stream << manifest.dump(2) << '\n';
                stream.close();
                if (!stream)
                    error = "Could not write capture window manifest";
                return static_cast<bool>(stream);
            }, error);
        }

        template<class Writer>
        [[nodiscard]] static bool WriteNew(
            const std::filesystem::path& path, Writer write, std::string& error)
        {
            std::error_code ec;
            auto staging = path;
            staging += ".pending";
            if (!path.parent_path().empty())
                std::filesystem::create_directories(path.parent_path(), ec);
            if (ec || !std::filesystem::create_directory(staging, ec))
            {
                error = "Could not reserve capture window staging directory: " + staging.string();
                return false;
            }
            const auto temporary = staging / path.filename();
            const bool written = write(temporary);
            // A same-volume hard link makes an immutable, fully written file
            // visible in one step and fails if a competing writer won the name.
            if (written)
                std::filesystem::create_hard_link(temporary, path, ec);
            const bool published = written && !ec;
            if (written && !published)
                error = "Could not publish new capture output " + path.string() + ": " + ec.message();
            std::filesystem::remove(temporary, ec);
            std::filesystem::remove(staging, ec);
            return published;
        }

    private:
        [[nodiscard]] std::filesystem::path Sibling(const std::string& suffix) const
        {
            auto path = m_finalImage.parent_path() / m_finalImage.stem();
            path += suffix;
            return path;
        }
        [[nodiscard]] std::filesystem::path ImagePath(uint64 tick) const
        {
            return tick == m_lastTick ? m_finalImage :
                Sibling("-frame-" + std::to_string(tick) + ".ppm");
        }
        [[nodiscard]] bool ReadImageDigest(const std::filesystem::path& path, std::string& digest) const
        {
            const auto header = "P6\n" + std::to_string(m_width) + " " + std::to_string(m_height) + "\n255\n";
            const uint64 expected = header.size() + static_cast<uint64>(m_width) * m_height * 3;
            std::ifstream input(path, std::ios::binary);
            Hash::SHA256Hasher hasher;
            std::array<char, 16384> block;
            uint64 size = 0;
            while (input)
            {
                input.read(block.data(), block.size());
                const auto count = static_cast<size_t>(input.gcount());
                if (!size && !std::string_view(block.data(), count).starts_with(header))
                    return false;
                hasher.Update(block.data(), count);
                size += count;
            }
            if (!input.eof() || input.bad() || size != expected)
                return false;
            digest = hasher.FinalizeHex();
            return true;
        }

        std::filesystem::path m_finalImage;
        std::filesystem::path m_manifest;
        uint64 m_firstTick = 0;
        uint64 m_lastTick = 0;
        uint64 m_previousSequence = 0;
        uint64 m_epoch = 0;
        uint64 m_surface = 0;
        uint64 m_configuration = 0;
        uint64 m_scene = 0;
        uint64 m_camera = 0;
        uint32 m_width = 0;
        uint32 m_height = 0;
        RHIBackendType m_requestedBackend = RHIBackendType::Auto;
        bool m_deferredInstancing = false;
        bool m_virtualGeometry = false;
        bool m_geometrySurfaces = false;
        bool m_internalMixedWorld = false;
        std::optional<Resource::VirtualGeometryStreamDesc> m_geometry;
        bool m_roomGIHistory = false;
        std::optional<std::string> m_sceneGI;
        uint32 m_sceneGISamples = 1;
        uint32 m_sceneGISamplingFlags = 0;
        RenderSceneGISurfaceMode m_sceneGISurfaceMode = RenderSceneGISurfaceMode::Disabled;
        RenderSceneGIRadianceMode m_sceneGIRadianceMode = RenderSceneGIRadianceMode::Disabled;
        RenderSceneGIAdaptiveMode m_sceneGIAdaptiveMode = RenderSceneGIAdaptiveMode::Disabled;
        nlohmann::json m_frames = nlohmann::json::array();
    };
} // namespace RVX
