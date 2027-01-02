#pragma once

#include <vector>

// Private to RVXShippingConsumer. The original eight-frame smoke remains separate.
namespace
{
    namespace DrawProof
    {
        using namespace RVX;
        using namespace RVX::ResourceSceneAdapters;

        struct ShaderCounts
        {
            std::atomic<uint64> loads{0}, vertex{0}, pixel{0};
            std::atomic<bool> mismatch{false};
        };

        class ObservedProvider final : public IShaderProgramProvider
        {
        public:
            ObservedProvider(std::unique_ptr<IShaderProgramProvider> cooked,
                             std::shared_ptr<ShaderCounts> counts, RHIBackendType backend)
                : m_cooked(std::move(cooked)), m_counts(std::move(counts)), m_backend(backend) {}

            ShaderProgramResult Load(IRHIDevice& device, const ShaderProgramRequest& request) override
            {
                auto result = m_cooked->Load(device, request);
                if (result.Succeeded())
                {
                    if (request.backend != m_backend || !result.contentHash)
                        m_counts->mismatch = true;
                    ++m_counts->loads;
                    if (request.stage == RHIShaderStage::Vertex)
                        ++m_counts->vertex;
                    if (request.stage == RHIShaderStage::Pixel)
                        ++m_counts->pixel;
                }
                return result;
            }

        private:
            std::unique_ptr<IShaderProgramProvider> m_cooked;
            std::shared_ptr<ShaderCounts> m_counts;
            RHIBackendType m_backend;
        };

        void ObserveShaders(EngineRuntimeDependencies& dependencies,
                            std::shared_ptr<ShaderCounts> counts, RHIBackendType backend)
        {
            // Delegate only to the factory from CreateShippingEngineRuntimeDependencies.
            auto factory = std::move(dependencies.shaderPrograms);
            dependencies.shaderPrograms =
                [factory = std::move(factory), counts = std::move(counts), backend]()
                -> std::unique_ptr<IShaderProgramProvider>
            {
                auto provider = factory();
                if (!provider)
                    return {};
                return std::make_unique<ObservedProvider>(std::move(provider), counts, backend);
            };
        }

        struct Frame
        {
            RenderFrameIdentity identity{};
            RenderViewIdentity view{};
            uint64 submitted = 0, presented = 0, captureId = 0;
            uint32 objects = 0, direct = 0, executed = 0;
            RenderResourceHandle material{};
            uint64 materialRevision = 0;
        };

        struct Adoption
        {
            uint64 requestHandle = 0, resourceRequestId = 0, rootEntity = 0, renderableEntity = 0;
            uint64 modelAssetId = 0, meshAssetId = 0, memberCount = 0, structuralRevision = 0;
            uint64 frozenRevision = 0, renderSceneRevision = 0, firstPresented = 0, visibilityVersion = 0;

            bool operator==(const Adoption&) const = default;
        };

        struct Evidence
        {
            Frame warmup, empty;
            std::array<Frame, RequiredFrames> draws{};
            Adoption adoption;
            RHIBackendType backend = RHIBackendType::None;
            std::string adapter, modelDigest, emptyPixels, modelPixels;
            uint32 changed = 0, center = 0, maximum = 0;
            uint32 interior = 0, interiorChanged = 0, background = 0, backgroundChanged = 0;
            uint32 missingDraws = 0;
        };

        bool Fail(std::string& error, std::string message)
        {
            error = std::move(message);
            return false;
        }

        bool ReadBinary(const std::filesystem::path& path, std::string& digest, std::string& error)
        {
            std::ifstream input(path, std::ios::binary);
            if (!input)
                return Fail(error, "Shipping world executable could not be opened");
            std::array<char, 16384> buffer{};
            Hash::SHA256Hasher hash;
            uint64 total = 0;
            while (input)
            {
                input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
                const auto bytes = static_cast<size_t>(input.gcount());
                if (bytes > 0)
                {
                    hash.Update(buffer.data(), bytes);
                    total += bytes;
                }
            }
            if (input.bad() || !input.eof() || total == 0 || total != std::filesystem::file_size(path))
                return Fail(error, "Shipping world executable read was incomplete");
            digest = hash.FinalizeHex();
            return true;
        }

        std::filesystem::path ImagePath(const Options& options, std::string_view suffix)
        {
            auto path = options.report;
            path.replace_extension();
            path += std::string(suffix);
            return path;
        }

        // Reconstruct the same ordered artifact payload as run_shipping_fixture.cmake.
        // This also checks the negative control before a missing dependency can be mistaken for it.
        bool CheckPayload(const Options& options, std::string_view expected, std::string& error)
        {
            namespace fs = std::filesystem;
            const auto root = options.fixtureReceipt.parent_path();
            std::vector<std::string> names;
            for (const auto& entry : fs::recursive_directory_iterator(root / "Cooked"))
            {
                if (entry.is_symlink() || (!entry.is_directory() && !entry.is_regular_file()))
                    return Fail(error, "Shipping world fixture contains an unsupported entry");
                if (entry.is_regular_file())
                    names.push_back(entry.path().lexically_relative(root).generic_string());
            }
            std::sort(names.begin(), names.end());
            Hash::SHA256Hasher payload;
            for (const auto& name : names)
            {
                std::string bytes;
                if (!ReadFile(root / name, bytes, error) || bytes.empty())
                    return Fail(error, "Shipping world fixture file missing or empty: " + name);
                payload.Update(name + "|" + std::to_string(bytes.size()) + "|" +
                               Hash::FormatSHA256Digest(Hash::ComputeSHA256(bytes)) + "\n");
            }
            return (names.size() >= 3 && payload.FinalizeHex() == expected) ||
                   Fail(error, "Shipping world artifact payload differs from fixture receipt");
        }

        bool Preflight(const Options& options, std::string_view receipt, std::string& error)
        {
            namespace fs = std::filesystem;
            if (options.model != "cooked://R7Triangle.rva" ||
                !fs::is_regular_file(options.cookedRoot / "R7Triangle.rva") ||
                !fs::is_directory(options.shaderRoot) ||
                fs::canonical(options.fixtureReceipt.parent_path() / "Cooked/Resources") != options.cookedRoot ||
                fs::canonical(options.fixtureReceipt.parent_path() / "Cooked/Shaders") != options.shaderRoot ||
                ExtractJsonString(receipt, "schema") != "RVX_SHIPPING_FIXTURE_RECEIPT" ||
                ExtractJsonString(receipt, "commit") != options.commit ||
                ExtractJsonString(receipt, "preset") != options.preset ||
                ExtractJsonString(receipt, "backend") != options.backendName)
                return Fail(error, "Shipping world fixture identity mismatch");
            for (const auto& path : {options.report, ImagePath(options, "-empty.ppm"),
                                     ImagePath(options, "-model.ppm")})
                if (fs::exists(path))
                    return Fail(error, "Shipping world evidence requires fresh output paths");
            const auto payload = ExtractJsonString(receipt, "artifactPayloadHash");
            return payload && CheckPayload(options, *payload, error);
        }

        bool CopyColor(const RenderFrameCaptureResult& capture, const Frame& frame, std::string& rgb)
        {
            const bool rgba = capture.format == RHIFormat::RGBA8_UNORM ||
                              capture.format == RHIFormat::RGBA8_UNORM_SRGB;
            const bool bgra = capture.format == RHIFormat::BGRA8_UNORM ||
                              capture.format == RHIFormat::BGRA8_UNORM_SRGB;
            if (!capture.IsComplete() || capture.kind != RenderFrameCaptureKind::Color ||
                capture.requestId != frame.captureId || capture.frameSequence != frame.presented ||
                capture.width != RequiredWidth || capture.height != RequiredHeight ||
                capture.bytesPerPixel != 4 || capture.rowPitch < RequiredWidth * 4 ||
                capture.bytes.size() < uint64{capture.rowPitch} * RequiredHeight || (!rgba && !bgra))
                return false;

            rgb.clear();
            rgb.reserve(RequiredWidth * RequiredHeight * 3);
            for (uint32 y = 0; y < RequiredHeight; ++y)
            {
                const auto row = capture.originBottomLeft ? RequiredHeight - 1 - y : y;
                const auto* pixel = capture.bytes.data() + uint64{row} * capture.rowPitch;
                for (uint32 x = 0; x < RequiredWidth; ++x, pixel += 4)
                {
                    const uint8 color[] = {pixel[bgra ? 2 : 0], pixel[1], pixel[bgra ? 0 : 2]};
                    rgb.append(reinterpret_cast<const char*>(color), sizeof(color));
                }
            }
            return true;
        }

        bool ReadDraws(const RenderFrameFeatureDiagnostics& features, Frame& frame)
        {
            frame.direct = features.gpuDrivenCulling.opaqueDirectDrawCount;
            const auto& policy = features.policy;
            if (!policy.reportAvailable || policy.executionReport.frameSequence != frame.presented ||
                policy.executionReport.executedTier != GPUDrivenTier::Direct ||
                policy.executionReport.tierFallbackReason != RenderPolicyReason::None)
                return false;
            bool seen = false;
            for (const auto& pass : policy.executionReport.passes)
            {
                if (pass.pass != RenderPassKind::Opaque)
                    continue;
                if (seen || pass.skippedPacketCount || pass.gpuDrivenLane.executedDrawCount)
                    return false;
                seen = true;
                const auto count = pass.GetCompleteDrawCount();
                if (!count && (frame.direct || pass.directLane.packetRange.count ||
                               pass.gpuDrivenLane.packetRange.count || pass.directLane.executedDrawCount))
                    return false;
                frame.executed = count.value_or(0);
                if (pass.materialFallbackBindingCount || pass.materialFallbackTextureFlags ||
                    pass.materialBindingCount != frame.executed)
                    return false;
                if (frame.executed &&
                    (pass.directLane.status != RenderExecutionStatus::Completed ||
                     !pass.directLane.executedCountsAvailable || !pass.materialBindingsAvailable ||
                     pass.directLane.executedDrawCount != frame.executed))
                    return false;
            }
            const auto& materials = features.material;
            if (frame.executed != frame.direct || !materials.presentedBindingsAvailable ||
                materials.presentedBindingsOverflow)
                return false;
            if (!frame.executed)
                return materials.presentedBindings.empty();

            // The per-pass counter is prepared before Submit. Require the independently
            // frozen successful binding for this one-material, one-submesh fixture.
            if (!seen || frame.executed != 1 || materials.presentedBindings.size() != 1)
                return false;
            const auto& binding = materials.presentedBindings.front();
            if (!binding.IsValid() || binding.fallbackUsed || binding.frameSequence != frame.submitted ||
                binding.presentationSequence != frame.presented || binding.blendMode != MaterialBlendMode::Opaque ||
                std::any_of(binding.textureEntries.begin(), binding.textureEntries.end(),
                            [](const auto& texture) { return texture.fallbackUsed; }))
                return false;
            frame.material = binding.material;
            frame.materialRevision = binding.contentRevision;
            return true;
        }

        bool Tick(Engine& engine, RenderSubsystem& render, uint64 captureId, std::string& error)
        {
            const auto prior = engine.GetRenderRuntimeDiagnostics();
            if (!prior.available)
                return Fail(error, "Shipping world missing pre-frame runtime diagnostics");
            if (captureId)
            {
                RenderFrameCaptureRequest request;
                request.requestId = captureId;
                request.kind = RenderFrameCaptureKind::Color;
                request.width = RequiredWidth;
                request.height = RequiredHeight;
                request.includeAlpha = false;
                if (!engine.RequestRenderFrameCapture(request))
                    return Fail(error, "Shipping world color capture was rejected");
            }
            engine.Tick(FixedDeltaSeconds);
            const auto now = engine.GetRenderRuntimeDiagnostics();
            const auto sequence = now.requiredSceneFrameSequence;
            if (!now.available || sequence <= prior.requiredSceneFrameSequence ||
                now.acceptedExtractionDiagnostics.acceptedPublicationCount !=
                    prior.acceptedExtractionDiagnostics.acceptedPublicationCount + 1 ||
                !WaitForPresentation(render, sequence))
                return Fail(error, "Shipping world frame not accepted and presented");
            if (captureId)
            {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
                for (;;)
                {
                    const auto snapshot = render.GetDiagnosticsSnapshot();
                    if (snapshot.lastCapture.requestId == captureId && snapshot.lastCapture.IsComplete() &&
                        snapshot.lastCapture.frameSequence == sequence)
                        break;
                    if (snapshot.lastPresentedFrameSequence != sequence ||
                        std::chrono::steady_clock::now() >= deadline)
                        return Fail(error, "Shipping world capture did not complete for its presented frame");
                    static_cast<void>(render.RequestCompletionPoll());
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
            }
            return true;
        }

        bool Measure(const Options& options, Engine& engine, RenderSubsystem& render,
                     WorldECS::WorldEcsCameraRef camera, Frame& frame,
                     uint64 captureId, std::string* pixels, Evidence& output, std::string& error)
        {
            if (!Tick(engine, render, captureId, error))
                return false;
            const auto sequence = engine.GetRenderRuntimeDiagnostics().requiredSceneFrameSequence;
            const auto snapshot = render.GetDiagnosticsSnapshot();
            const auto& receipt = snapshot.frameFeatures.executionReceipt;
            frame.identity = receipt.frameIdentity;
            frame.view = receipt.viewIdentity;
            frame.captureId = captureId;
            frame.submitted = snapshot.lastSubmittedFrameSequence;
            frame.presented = snapshot.lastPresentedFrameSequence;
            frame.objects = snapshot.sceneValues.objectCount;
            if (!HasShippingFrameProof(snapshot, sequence) || frame.submitted != sequence ||
                snapshot.lastAppliedFrameSequence != sequence || snapshot.backend != options.backend ||
                snapshot.adapterName.empty() || snapshot.surfaceWidth != RequiredWidth ||
                snapshot.surfaceHeight != RequiredHeight || !snapshot.sceneValues.available ||
                snapshot.sceneValues.frameSequence != sequence ||
                snapshot.sceneValues.requiredSceneRevision != frame.identity.sceneRevision ||
                snapshot.sceneValues.appliedSceneRevision != frame.identity.sceneRevision ||
                frame.view.sceneRuntimeId != camera.sceneRuntimeId.GetValue() ||
                frame.view.cameraEntityPacked != camera.entity.GetPackedValue() ||
                !ReadDraws(snapshot.frameFeatures, frame))
                return Fail(error, "Shipping world failed presented view or Direct draw proof at frame " +
                                   std::to_string(sequence));
            if ((&frame == &output.warmup || &frame == &output.empty) &&
                (frame.objects || frame.direct || frame.executed))
                return Fail(error, "Shipping world control unexpectedly contains geometry");
            if (&frame == &output.warmup)
            {
                output.adapter = snapshot.adapterName;
                output.backend = snapshot.backend;
            }
            if (output.adapter != snapshot.adapterName || frame.view != output.warmup.view ||
                frame.identity.configurationRevision != output.warmup.identity.configurationRevision ||
                frame.identity.surfaceGeneration != output.warmup.identity.surfaceGeneration)
                return Fail(error, "Shipping world view, adapter or surface changed");
            if (captureId && (!pixels || !CopyColor(snapshot.lastCapture, frame, *pixels)))
                return Fail(error, "Shipping world capture format, data or identity mismatch");
            return true;
        }

        bool VerifyModel(World& world, Resource::ResourceSubsystem& resources,
                         const EcsModelAssetLoadRef& request, const EcsSceneAssetLoadStatus& status,
                         const Resource::ResourceContentIdentity& expected, Adoption& out,
                         const Frame* draw = nullptr)
        {
            const auto& scene = world.GetSceneEcsRuntime();
            const auto& registry = scene.GetRegistry();
            const auto& metadata = status.modelMetadata;
            const auto& verification = metadata.contentVerificationReceipt;
            const auto& authorization = status.textureStreamingStartReceipt;
            if (!request.IsValid() || request.sceneRuntimeId != scene.GetSceneRuntimeId() ||
                status.sceneRuntimeId != request.sceneRuntimeId ||
                status.state != EcsSceneAssetLoadState::FullyResident ||
                !status.request.requestId.IsValid() || status.request.state != Resource::ResourceLoadState::Ready ||
                status.request.cancellationRequested || !status.assetKey.IsValid() ||
                status.assetKey != status.request.assetKey || status.assetKey.expectedContentIdentity != expected ||
                status.assetKey.resourceType != Resource::ResourceType::Model ||
                !verification.IsVerified() || verification.expected != expected || verification.observed != expected ||
                !metadata.HasPublishedSource() || metadata.meshAssetIds.size() != 1 ||
                !metadata.meshAssetIds.front().IsValid() || !metadata.sourceNodeCount ||
                !status.adoptedStructuralRevision || !status.rootEntity.IsValid() || status.members.empty() ||
                std::find(status.members.begin(), status.members.end(), status.rootEntity) == status.members.end() ||
                status.renderableVisibilityVersions.size() != 1 ||
                !authorization || !authorization->IsAuthorized() ||
                authorization->authorizedFrozenSourceSnapshotRevision != status.minimumResidentFrozenSourceSnapshotRevision ||
                authorization->authorizedRenderSceneRevision != status.minimumResidentRenderSceneRevision ||
                authorization->authorizedPresentedFrameSequence != status.minimumResidentPresentedFrameSequence ||
                !status.fullyResidentTextureReceipt ||
                status.fullyResidentTextureReceipt->sourceModelAssetId != metadata.sourceModelAssetId)
                return false;
            const auto registered = resources.GetManager().FindPublishedAssetKey(metadata.sourceModelAssetId.value);
            if (!registered || *registered != status.assetKey)
                return false;

            const auto& visibility = status.renderableVisibilityVersions.front();
            uint32 meshes = 0;
            for (const auto member : status.members)
            {
                if (!member.IsValid() || !registry.IsAlive(member) || !scene.GetEntityRef(member).IsValid())
                    return false;
                const auto* mesh = registry.TryGet<SceneECS::Mesh>(member);
                if (!mesh)
                    continue;
                const auto* visible = registry.TryGet<SceneECS::Visibility>(member);
                const auto* active = registry.TryGet<SceneECS::Active>(member);
                const auto* materials = registry.TryGet<SceneECS::MaterialSlots>(member);
                if (visibility.entity != member || !visibility.entityVisibilityWriteVersion ||
                    registry.GetFragmentWriteVersion<SceneECS::Visibility>(member) !=
                        visibility.entityVisibilityWriteVersion ||
                    !registry.IsEnabled(member) || !registry.IsFragmentEnabled<SceneECS::Mesh>(member) ||
                    !registry.IsFragmentEnabled<SceneECS::Visibility>(member) || !visible || !visible->visible ||
                    !active || !active->value || mesh->meshAssetId != metadata.meshAssetIds.front() ||
                    mesh->submeshCount != 1 || !materials || materials->count != 1 ||
                    !materials->values[0].materialAssetId.IsValid() ||
                    std::find(metadata.materialAssetIds.begin(), metadata.materialAssetIds.end(),
                              materials->values[0].materialAssetId) == metadata.materialAssetIds.end())
                    return false;
                const auto resolved = resources.ResolveRenderResource(
                    materials->values[0].materialAssetId, RenderResourceKind::Material);
                if (resolved.code != Resource::RenderResourceResolveCode::Resolved ||
                    resolved.status.code != RenderResourceStatusCode::Current ||
                    resolved.status.state != RenderResourcePublicState::GPUReady ||
                    !resolved.handle.IsValid() || !resolved.status.committedContentRevision ||
                    (draw && (draw->material != resolved.handle ||
                              draw->materialRevision != resolved.status.committedContentRevision)))
                    return false;
                ++meshes;
            }
            if (meshes != 1)
                return false;
            out = {request.handle.GetPackedValue(), status.request.requestId.GetValue(),
                   status.rootEntity.GetPackedValue(), visibility.entity.GetPackedValue(),
                   metadata.sourceModelAssetId.value, metadata.meshAssetIds.front().value, status.members.size(),
                   status.adoptedStructuralRevision, status.minimumResidentFrozenSourceSnapshotRevision,
                   status.minimumResidentRenderSceneRevision, status.minimumResidentPresentedFrameSequence,
                   visibility.entityVisibilityWriteVersion};
            return true;
        }

        bool Compare(Evidence& output)
        {
            for (uint32 y = 0; y < RequiredHeight; ++y)
                for (uint32 x = 0; x < RequiredWidth; ++x)
                {
                    const auto i = (y * RequiredWidth + x) * 3;
                    uint32 delta = 0;
                    for (uint32 c = 0; c < 3; ++c)
                    {
                        const int a = static_cast<unsigned char>(output.emptyPixels[i + c]);
                        const int b = static_cast<unsigned char>(output.modelPixels[i + c]);
                        delta = (std::max)(delta, static_cast<uint32>(std::abs(a - b)));
                    }
                    // Projected R7 vertices are near (108,111), (212,111), (160,59).
                    // Ignore the silhouette band when scoring interior coverage and background drift.
                    const bool interior = y >= 70 && y <= 103 &&
                                          std::abs(static_cast<int>(x) - 160) <= static_cast<int>(y) - 65;
                    const bool background = x < 96 || x >= 224 || y < 46 || y >= 124;
                    output.interior += interior ? 1u : 0u;
                    output.background += background ? 1u : 0u;
                    output.maximum = (std::max)(output.maximum, delta);
                    if (delta >= 8)
                    {
                        ++output.changed;
                        output.interiorChanged += interior ? 1u : 0u;
                        output.backgroundChanged += background ? 1u : 0u;
                        if (x >= 148 && x < 172 && y >= 78 && y < 102)
                            ++output.center;
                    }
                }
            return output.changed >= 64 && output.center >= 32 &&
                   output.interior > 0 && output.interiorChanged * 10 >= output.interior * 9 &&
                   output.background > 0 && output.backgroundChanged * 100 <= output.background;
        }

        enum class DrawAdmission : uint8 { Invalid, NoResidentDraw, ResidentDraw };

        DrawAdmission AdmitDraw(World& world, Resource::ResourceSubsystem& resources,
                                IWorldEcsRuntimeServices& services, EcsModelAssetLoadRef request,
                                const Resource::ResourceContentIdentity& expected,
                                const Adoption& adopted, const Frame& frame)
        {
            // Classify measured results without access to the requested command-line mode.
            const auto status = services.GetModelStatus(request);
            if (!status && !request.IsValid() && frame.objects == 0 && frame.direct == 0 &&
                frame.executed == 0 && !frame.material.IsValid() && !frame.materialRevision)
                return DrawAdmission::NoResidentDraw;
            Adoption current;
            if (!status || frame.objects != 1 || frame.direct != 1 || frame.executed != 1 ||
                !VerifyModel(world, resources, request, *status, expected, current, &frame) ||
                current != adopted || frame.identity.sceneRevision < current.renderSceneRevision)
                return DrawAdmission::Invalid;
            return DrawAdmission::ResidentDraw;
        }

        bool AttachModel(const Options& options, Engine& engine, World& world,
                         WorldECS::WorldEcsCameraRef camera, Resource::ResourceSubsystem& resources,
                         IWorldEcsRuntimeServices& services, RenderSubsystem& render, Evidence& output,
                         Resource::ResourceContentIdentity& expected, EcsModelAssetLoadRef& request,
                         std::string& error)
        {
            {
                std::string bytes;
                if (!ReadFile(options.cookedRoot / "R7Triangle.rva", bytes, error))
                    return false;
                output.modelDigest = Hash::FormatSHA256Digest(Hash::ComputeSHA256(bytes));
                expected = {Resource::RVX_RESOURCE_CONTENT_IDENTITY_SCHEMA_VERSION,
                            Resource::ResourceContentIdentityDomain::CookedArtifact,
                            Resource::ResourceContentIdentityScope::SelfContainedArtifact,
                            Resource::ResourceContentHashAlgorithm::SHA256, output.modelDigest, bytes.size(), 1};
            }
            EcsModelAssetLoadDesc desc;
            desc.path = options.model;
            desc.expectedSceneRuntimeId = camera.sceneRuntimeId;
            desc.resourceOptions.expectedContentIdentity = expected;
            request = services.RequestModel(std::move(desc), error);
            if (!request.IsValid() || request.sceneRuntimeId != camera.sceneRuntimeId)
                return Fail(error, "Shipping world model request rejected: " + error);

            // Coordinator owns the exact residency lease. Only value snapshots escape each poll.
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
            for (;;)
            {
                const auto status = services.GetModelStatus(request);
                if (!status || status->IsTerminal() || status->sceneRuntimeId != camera.sceneRuntimeId)
                    return Fail(error, "Shipping world model did not adopt: " +
                                       (status ? status->diagnostic : std::string("lost request")));
                if (status->state == EcsSceneAssetLoadState::FullyResident)
                {
                    if (!VerifyModel(world, resources, request, *status, expected, output.adoption) ||
                        output.adoption.firstPresented <= output.empty.presented ||
                        output.adoption.firstPresented > render.GetDiagnosticsSnapshot().lastPresentedFrameSequence)
                        return Fail(error, "Shipping world adoption or residency proof failed");
                    break;
                }
                if (std::chrono::steady_clock::now() >= deadline)
                    return Fail(error, "Shipping world model did not reach FullyResident in time");
                if (!Tick(engine, render, 0, error))
                    return false;
            }
            return true;
        }

        bool CaptureWorld(const Options& options, Engine& engine, World& world,
                          WorldECS::WorldEcsCameraRef camera, Resource::ResourceSubsystem& resources,
                          RenderSubsystem& render, Evidence& output, std::string& error)
        {
            auto& cameras = world.GetCameraService();
            // The authored R7 vertices span y=[0,1]. Aim through the triangle interior.
            if (!cameras.SetPose(camera, {{0.0f, 0.4f, 3.0f}, {1.0f, 0.0f, 0.0f, 0.0f}}) ||
                !cameras.LookAt(camera, {0.0f, 0.4f, 0.0f}) ||
                !cameras.SetClearPolicy(camera, SceneECS::CameraClearPolicy::SolidColor,
                                        {0.03f, 0.35f, 0.8f, 1.0f}))
                return Fail(error, "Shipping world fixed camera setup failed");

            auto* services = engine.GetWorldEcsRuntimeServices(&world);
            if (!services || camera.sceneRuntimeId != world.GetSceneEcsRuntime().GetSceneRuntimeId())
                return Fail(error, "Shipping world ECS services are unavailable");
            {
                auto source = resources.Load<Resource::ModelResource>("source://R7Triangle.gltf");
                const auto diagnostic = resources.GetManager().GetLastLoadDiagnostic();
                if (source || !diagnostic.attempted || diagnostic.success || !diagnostic.sourceAssetRead ||
                    diagnostic.domain != Resource::ResourceLoadDomain::SourceAsset ||
                    (diagnostic.failure != Resource::ResourceLoadFailureCode::CookedArtifactRequired &&
                     diagnostic.failure != Resource::ResourceLoadFailureCode::SourceAssetsDisabled))
                    return Fail(error, "Shipping world Source request was not rejected by runtime policy");
            }

            // Frame one has no prior presentation. Even an unchanged empty
            // view can differ from subsequent frames. Prime it once in both
            // arms, then compare two established presentations, never a crop.
            if (!Measure(options, engine, render, camera, output.warmup, 0,
                         nullptr, output, error) ||
                !Measure(options, engine, render, camera, output.empty, 1,
                         &output.emptyPixels, output, error))
                return false;
            if (output.empty.presented != output.warmup.presented + 1)
                return Fail(error, "Shipping world control skipped the next presentation");
            EcsModelAssetLoadRef request;
            Resource::ResourceContentIdentity expected;
            if (options.worldDraw == "model" &&
                !AttachModel(options, engine, world, camera, resources, *services, render, output,
                             expected, request, error))
                return false;

            uint64 previous = engine.GetRenderRuntimeDiagnostics().requiredSceneFrameSequence;
            if (previous < output.empty.presented || previous < output.adoption.firstPresented)
                return Fail(error, "Shipping world frame sequence regressed before measurement");
            for (auto& frame : output.draws)
            {
                const bool last = &frame == &output.draws.back();
                if (!Measure(options, engine, render, camera, frame, last ? 2 : 0,
                             last ? &output.modelPixels : nullptr, output, error))
                    return false;
                if (frame.presented != previous + 1)
                    return Fail(error, "Shipping world skipped a measurement frame");
                const auto admission = AdmitDraw(world, resources, *services, request,
                                                 expected, output.adoption, frame);
                if (admission == DrawAdmission::Invalid)
                    return Fail(error, "Shipping world lost the resident request or its material presentation");
                if (admission == DrawAdmission::NoResidentDraw)
                    ++output.missingDraws;
                if (frame.material != output.draws.front().material ||
                    frame.materialRevision != output.draws.front().materialRevision)
                    return Fail(error, "Shipping world material generation changed within the fixed shot");
                previous = frame.presented;
            }
            if (request.IsValid() && !services->CancelModel(request))
                return Fail(error, "Shipping world could not retire the exact model request");
            const bool visible = Compare(output);
            if (output.missingDraws)
            {
                if (output.missingDraws != RequiredFrames || visible || output.changed != 0)
                    return Fail(error, "Shipping world empty control had inconsistent geometry or color");
                return true; // Cleanly measured absence, rejected only after full shutdown.
            }
            if (!visible)
            {
                const auto rgb = [](const std::string& bytes, uint32 x, uint32 y)
                {
                    const auto i = (y * RequiredWidth + x) * 3;
                    return std::to_string(static_cast<unsigned char>(bytes[i])) + "," +
                           std::to_string(static_cast<unsigned char>(bytes[i + 1])) + "," +
                           std::to_string(static_cast<unsigned char>(bytes[i + 2]));
                };
                return Fail(error, "Shipping world triangle failed the visible color test: changed=" +
                    std::to_string(output.changed) + " center=" + std::to_string(output.center) +
                    " maximum=" + std::to_string(output.maximum) +
                    " interior=" + std::to_string(output.interiorChanged) + "/" + std::to_string(output.interior) +
                    " background=" + std::to_string(output.backgroundChanged) + "/" + std::to_string(output.background) +
                    " target=" + rgb(output.emptyPixels, 160, 90) + "->" + rgb(output.modelPixels, 160, 90) +
                    " corner=" + rgb(output.emptyPixels, 2, 2) + "->" + rgb(output.modelPixels, 2, 2));
            }
            return true;
        }

        void WriteFrame(std::ostream& out, const Frame& frame)
        {
            out << "{\"frameSequence\":" << frame.identity.frameSequence
                << ",\"submitted\":" << frame.submitted << ",\"presented\":" << frame.presented
                << ",\"sceneRuntimeId\":" << frame.view.sceneRuntimeId
                << ",\"cameraEntity\":" << frame.view.cameraEntityPacked
                << ",\"sceneRevision\":" << frame.identity.sceneRevision
                << ",\"surfaceGeneration\":" << frame.identity.surfaceGeneration
                << ",\"configurationRevision\":" << frame.identity.configurationRevision
                << ",\"objectCount\":" << frame.objects << ",\"directDraws\":" << frame.direct
                << ",\"executedDraws\":" << frame.executed << ",\"captureId\":" << frame.captureId << "}";
        }

        std::string SaveColor(const std::filesystem::path& path, const std::string& rgb)
        {
            std::string ppm = "P6\n" + std::to_string(RequiredWidth) + " " +
                              std::to_string(RequiredHeight) + "\n255\n" + rgb;
            std::ofstream image(path, std::ios::binary);
            image.write(ppm.data(), static_cast<std::streamsize>(ppm.size()));
            image.close();
            if (!image)
                return {};
            return Hash::FormatSHA256Digest(Hash::ComputeSHA256(ppm));
        }

        bool Publish(const Options& options, const Evidence& evidence, const ShaderCounts& shaders,
                     bool softwareAllowed, bool software, std::string_view receiptHash,
                     std::string_view payloadHash, std::string& error)
        {
            std::filesystem::create_directories(options.report.parent_path());
            const auto empty = SaveColor(ImagePath(options, "-empty.ppm"), evidence.emptyPixels);
            const auto model = SaveColor(ImagePath(options, "-model.ppm"), evidence.modelPixels);
            if (empty.empty() || model.empty() || empty == model)
                return Fail(error, "Shipping world image publication failed");
            const auto& a = evidence.adoption;
            std::ofstream out(options.report, std::ios::binary);
            out << std::boolalpha
                << "{\n\"schema\":\"RVX_SHIPPING_WORLD_DRAW\",\"schemaVersion\":2,\"mode\":\"model\","
                << "\n\"commit\":\"" << JsonEscape(options.commit)
                << "\",\"preset\":\"" << JsonEscape(options.preset)
                << "\",\"frames\":" << evidence.draws.size() << ",\"width\":" << options.width
                << ",\"height\":" << options.height << ",\"quality\":\"Low\",\"renderPath\":\"Direct\","
                << "\n\"requestedBackend\":\"" << JsonEscape(options.backendName)
                << "\",\"actualBackend\":\"" << BackendName(evidence.backend)
                << "\",\"adapterName\":\"" << JsonEscape(evidence.adapter)
                << "\",\"softwareAdapterAllowed\":" << softwareAllowed << ",\"softwareAdapter\":" << software
                << ",\"fallbackUsed\":false,\"cookedLoadSucceeded\":true,\"sourceLoadRejected\":true,"
                << "\"shutdownClean\":true,\n\"fixtureReceiptSha256\":\"" << receiptHash
                << "\",\"artifactPayloadHash\":\"" << JsonEscape(payloadHash)
                << "\",\"cookedRoot\":\"" << JsonEscape(options.cookedRoot.generic_string())
                << "\",\"shaderRoot\":\"" << JsonEscape(options.shaderRoot.generic_string())
                << "\",\"model\":\"" << JsonEscape(options.model)
                << "\",\"binarySha256\":\"" << options.binarySha256
                << "\",\"modelSha256\":\"" << evidence.modelDigest
                << "\",\n\"shaderProvider\":\"CookedShaderArtifactV2\",\"shaderLoads\":" << shaders.loads.load()
                << ",\"shaderVertexLoads\":" << shaders.vertex.load() << ",\"shaderPixelLoads\":" << shaders.pixel.load()
                << ",\n\"adoption\":{\"requestHandle\":" << a.requestHandle
                << ",\"resourceRequestId\":" << a.resourceRequestId << ",\"rootEntity\":" << a.rootEntity
                << ",\"renderableEntity\":" << a.renderableEntity << ",\"modelAssetId\":" << a.modelAssetId
                << ",\"meshAssetId\":" << a.meshAssetId << ",\"memberCount\":" << a.memberCount
                << ",\"structuralRevision\":" << a.structuralRevision << ",\"frozenRevision\":" << a.frozenRevision
                << ",\"renderSceneRevision\":" << a.renderSceneRevision << ",\"firstPresented\":" << a.firstPresented
                << ",\"visibilityVersion\":" << a.visibilityVersion << "},\n\"warmup\":";
            WriteFrame(out, evidence.warmup);
            out << ",\n\"empty\":";
            WriteFrame(out, evidence.empty);
            out << ",\n\"draws\":[";
            for (const auto& frame : evidence.draws)
            {
                if (&frame != &evidence.draws.front())
                    out << ',';
                WriteFrame(out, frame);
            }
            out << "],\n\"emptySha256\":\"" << empty << "\",\"modelImageSha256\":\"" << model
                << "\",\"changedPixels\":" << evidence.changed << ",\"centerChangedPixels\":" << evidence.center
                << ",\"maxChannelDelta\":" << evidence.maximum
                << ",\"interiorPixels\":" << evidence.interior
                << ",\"interiorChangedPixels\":" << evidence.interiorChanged
                << ",\"backgroundPixels\":" << evidence.background
                << ",\"backgroundChangedPixels\":" << evidence.backgroundChanged << "\n}\n";
            out.close();
            return out.good() || Fail(error, "Shipping world report publication failed");
        }

        int RunWorld(const Options& options, Engine& engine, World& world,
                     WorldECS::WorldEcsCameraRef camera, Resource::ResourceSubsystem& resources,
                     RenderSubsystem& render, const ShaderCounts& shaders, bool softwareAllowed,
                     std::string_view receiptHash, std::string_view payloadHash, std::string& error)
        {
            Evidence evidence;
            bool captured = false;
            try
            {
                captured = CaptureWorld(options, engine, world, camera, resources, render, evidence, error);
            }
            catch (const std::exception& exception)
            {
                error = std::string("Shipping world capture exception: ") + exception.what();
            }
            catch (...)
            {
                error = "Shipping world capture exception";
            }
            // Drain owns all failed request cleanup. No resource handle or view survives the world.
            if (!DrainEngine(engine, "ShippingSmoke"))
            {
                error = "Shipping world shutdown was not clean";
                return 1;
            }
            if (!captured)
                return 1;
            const bool software = IsSoftwareAdapterName(evidence.adapter);
            if ((software && !softwareAllowed) || shaders.mismatch || !shaders.loads.load() ||
                !shaders.vertex.load() || !shaders.pixel.load())
            {
                error = "Shipping world adapter or cooked shader coverage failed";
                return 1;
            }
            if (!CheckPayload(options, payloadHash, error))
                return 1;
            std::string binaryAfter;
            if (!ReadBinary(options.executable, binaryAfter, error) || binaryAfter != options.binarySha256)
            {
                error = "Shipping world executable unreadable or changed during capture";
                return 1;
            }
            if (evidence.missingDraws == RequiredFrames)
            {
                error = "Shipping world draw rejected: no resident model or executed draw";
                return 1;
            }
            return Publish(options, evidence, shaders, softwareAllowed, software,
                           receiptHash, payloadHash, error) ? 0 : 1;
        }
    }
}
