#pragma once

/**
 * @file RenderGraph.h
 * @brief Frame graph and automatic resource management
 * 
 * RenderGraph provides automatic resource state tracking, barrier insertion,
 * pass culling, and memory aliasing for transient resources.
 */

#include "RHI/RHI.h"
#include "Render/Graph/RenderGraphExecution.h"
#include "RenderContracts/RenderWorkBudget.h"
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
namespace RVX
{
    inline constexpr const char* RVX_RENDER_GRAPH_DIAGNOSTICS_SCHEMA_ID = "RVX.RenderGraph.Diagnostics";
    inline constexpr uint32 RVX_RENDER_GRAPH_DIAGNOSTICS_SCHEMA_VERSION = 9;

    class RenderGraph;
    class RenderGraphCompiler;
    class RenderGraphExecutor;
    class RenderGraphValidationAccess;
    class TransientResourcePool;

    /** @brief Boundary of one GPU timestamp pair emitted around a recorded pass. */
    enum class RenderGraphPassTimestampBoundary : uint8
    {
        Begin = 0,
        End,
    };

    /**
     * @brief Optional exact-Graphics timestamp hook owned outside RenderGraph.
     *
     * RenderGraph defines only the recording boundary. Query-pool allocation,
     * submission ownership, completion polling, and diagnostics remain with the
     * injected owner. A recorder failure rejects the graph recording rather
     * than publishing a partial timing sample.
     */
    class IRenderGraphPassTimestampRecorder
    {
    public:
        virtual ~IRenderGraphPassTimestampRecorder() = default;

        [[nodiscard]] virtual bool BeginExactGraphicsExecution(
            RHICommandContext& graphicsContext,
            uint32 expectedPassCount) noexcept = 0;

        [[nodiscard]] virtual bool RecordPassTimestamp(
            RHICommandContext& graphicsContext,
            uint32 executionIndex,
            std::string_view passName,
            RenderGraphPassTimestampBoundary boundary) noexcept = 0;

        [[nodiscard]] virtual bool FinalizeExactGraphicsExecution(
            RHICommandContext& graphicsContext) noexcept = 0;

        /** @brief Transfer exact terminal ownership to the recorded execution. */
        [[nodiscard]] virtual std::shared_ptr<
            IRenderGraphExecutionTerminalObserver>
        SealExecutionTerminalObserver() noexcept = 0;

        /** @brief Terminally invalidate recording that cannot become exact evidence. */
        virtual void AbortExactGraphicsExecution(const char* reason) noexcept = 0;
    };

    /** @brief Logical graph access without a physical queue ownership domain. */
    struct RGAccessDesc
    {
        RHIExecutionScope executionScope = RHIExecutionScope::None;
        RHIMemoryAccess memoryAccess = RHIMemoryAccess::None;
        RHIResourceLayout layout = RHIResourceLayout::Undefined;
        RHIShaderStage shaderStages = RHIShaderStage::None;
        RHIDiscardIntent discardIntent = RHIDiscardIntent::Preserve;

        bool operator==(const RGAccessDesc&) const = default;
    };

    /** @brief Create a logical access declaration from the compatibility state vocabulary. */
    RGAccessDesc MakeRGAccessDesc(
        RHIResourceState state,
        RHIShaderStage shaderStages = RHIShaderStage::All,
        RHIDiscardIntent discardIntent = RHIDiscardIntent::Preserve);

    enum class RGQueuePolicy : uint8
    {
        GraphicsOnly = 0,
        PreferMultiQueue,
    };

    /** @brief Lifetime ownership category for an imported graph resource. */
    enum class RGImportedResourceClass : uint8
    {
        /** @brief Resource is supplied by a caller for one graph execution. */
        External = 0,
        /** @brief Resource persists independently of this graph execution. */
        Persistent,
        /** @brief Resource stores temporal history across frames. */
        History,
    };

    /**
     * @brief Optional diagnostic metadata copied when importing a resource.
     *
     * The classification is graph-owned metadata. RHI debug names are only
     * diagnostic labels and must never select an imported resource class.
     */
    struct RGImportedResourceMetadata
    {
        std::string diagnosticName;
        RGImportedResourceClass resourceClass = RGImportedResourceClass::External;
    };

    /** @brief Value-only inputs consumed by the allocation-free compiler. */
    struct RenderGraphCompileOptions
    {
        RGQueuePolicy queuePolicy = RGQueuePolicy::GraphicsOnly;
        RHICapabilities capabilities;
        bool hasCapabilitySnapshot = false;
        bool enableMemoryAliasing = false;
        bool enableParallelRecording = false;
        /** @brief Return implicit pool-eligible transients as Graphics/Common. */
        bool canonicalizeTransientPoolAccess = false;
    };

    /** @brief Execution-only dependencies; never consulted by graph compilation. */
    struct RenderGraphExecutionEnvironment
    {
        IRHIDevice* device = nullptr;
        TransientResourcePool* transientResourcePool = nullptr;
        RHICommandContext* graphicsContext = nullptr;
        /** @brief Optional fail-closed timing owner; unsupported for MultiQueue plans. */
        IRenderGraphPassTimestampRecorder* passTimestampRecorder = nullptr;
    };

    // =============================================================================
    // Render Graph Handle Types
    // =============================================================================
    struct RGTextureHandle
    {
        uint32 index = RVX_INVALID_INDEX;
        bool hasSubresourceRange = false;
        RHISubresourceRange subresourceRange = RHISubresourceRange::All();
        uint64 graphIdentity = 0;
        uint64 recordingGeneration = 0;

        bool IsValid() const { return index != RVX_INVALID_INDEX; }
        
        // Subresource access
        RGTextureHandle Subresource(uint32 mipLevel, uint32 arraySlice = 0) const;
        RGTextureHandle MipRange(uint32 baseMip, uint32 mipCount) const;
    };

    struct RGBufferHandle
    {
        uint32 index = RVX_INVALID_INDEX;
        bool hasRange = false;
        uint64 rangeOffset = 0;
        uint64 rangeSize = RVX_WHOLE_SIZE;
        uint64 graphIdentity = 0;
        uint64 recordingGeneration = 0;

        bool IsValid() const { return index != RVX_INVALID_INDEX; }

        // Range access
        RGBufferHandle Range(uint64 offset, uint64 size) const;
    };

    /** @brief Generation-scoped handle for an explicitly declared texture view. */
    struct RGTextureViewHandle
    {
        uint32 index = RVX_INVALID_INDEX;
        uint64 graphIdentity = 0;
        uint64 recordingGeneration = 0;

        bool IsValid() const { return index != RVX_INVALID_INDEX; }
    };

    // =============================================================================
    // Render Graph Pass Type
    // =============================================================================
    enum class RenderGraphPassType
    {
        Graphics,
        Compute,
        RayTracing,
        Copy,
    };

    /**
     * @brief Optional physical submission-queue requirement for one pass.
     *
     * Pass type remains the command and shader-stage contract. Queue affinity
     * only controls where that valid work is submitted when a graph elects to
     * use multiple queues. Explicit non-default affinities are exact: a graph
     * fails compilation rather than silently moving a pass to another queue.
     */
    enum class RenderGraphQueueAffinity : uint8
    {
        Default = 0,
        Graphics,
        Compute,
        Copy,
    };

    /** Immutable constant range retained by this exact graph execution. */
    struct RGConstantRange
    {
        RHIBuffer* buffer = nullptr;
        uint64 offset = 0;
        uint64 size = 0;

        [[nodiscard]] explicit operator bool() const noexcept
        {
            return buffer != nullptr && size != 0;
        }
    };

    /** @brief Execution-only access to physical resources owned by one graph execution. */
    class RenderGraphPassContext
    {
    public:
        /** @brief Internal executor constructor; callers receive this in pass callbacks. */
        RenderGraphPassContext(
            RenderGraph& graph,
            RHICommandContext& commands,
            bool* semanticExecutionSucceeded = nullptr,
            std::string* semanticExecutionDiagnostic = nullptr);
        RHICommandContext& Commands() const;
        RHITexture* GetTexture(RGTextureHandle handle) const;
        RHIBuffer* GetBuffer(RGBufferHandle handle) const;
        RHITextureView* GetTextureView(RGTextureViewHandle handle) const;
        [[nodiscard]] bool RetainSubmissionResource(
            Ref<RefCounted> resource) const;
        /**
         * Upload one immutable uniform block during command recording. Bind
         * all three returned fields. The range never escapes its execution
         * or becomes writable again, including on a delayed submission.
         */
        [[nodiscard]] RGConstantRange UploadConstants(
            IRHIDevice& device, const void* data, uint64 byteCount, const char* debugName) const;

        /**
         * @brief Mark a callback that ran but failed to record its required work.
         *
         * RenderGraph still records that the callback was entered. Feature
         * receipts additionally require this semantic result so an early
         * return cannot be mistaken for a successful draw or dispatch.
         */
        void MarkExecutionFailed(const char* diagnostic = nullptr) const noexcept;

        /**
         * Require a native completion boundary after this pass, including its
         * outgoing barriers and timestamp. Recording stays transactional. The
         * external frame completion signal still belongs to the final submit.
         * Subsequent passes must bind all pipeline state again.
         */
        void RequireSubmissionSegment() noexcept { m_finishSegment = true; }
        [[nodiscard]] bool RequiresSubmissionSegment() const noexcept { return m_finishSegment; }

    private:
        RenderGraph* m_graph = nullptr;
        RHICommandContext* m_commands = nullptr;
        bool* m_semanticExecutionSucceeded = nullptr;
        std::string* m_semanticExecutionDiagnostic = nullptr;
        bool m_finishSegment = false;
    };

    // =============================================================================
    // Render Graph Builder
    // =============================================================================
    class RenderGraphBuilder
    {
    public:
        RGTextureHandle CreateTexture(const RHITextureDesc& desc,
                                      RenderWorkClass workClass = RenderWorkClass::Texture);
        RGBufferHandle CreateBuffer(const RHIBufferDesc& desc,
                                    RenderWorkClass workClass = RenderWorkClass::Texture);
        /** @brief Import a strongly-owned texture binding for this execution. */
        RGTextureHandle ImportTexture(
            RHITextureRef texture,
            RHIResourceState initialState,
            const RGImportedResourceMetadata& metadata = {});
        RGTextureHandle ImportTexture(
            RHITextureRef texture,
            const RHITextureAccessSnapshot& initialAccess,
            const RGImportedResourceMetadata& metadata = {});
        /** @brief Import a strongly-owned buffer binding for this execution. */
        RGBufferHandle ImportBuffer(
            RHIBufferRef buffer,
            RHIResourceState initialState,
            const RGImportedResourceMetadata& metadata = {});
        RGBufferHandle ImportBuffer(
            RHIBufferRef buffer,
            const RHIBufferAccessSnapshot& initialAccess,
            const RGImportedResourceMetadata& metadata = {});
        /** @brief Query an address-stable description for this recording generation. */
        const RHITextureDesc* GetTextureDesc(
            RGTextureHandle texture) const;
        /** @brief Query an address-stable description for this recording generation. */
        const RHIBufferDesc* GetBufferDesc(RGBufferHandle buffer) const;
        void SetExportState(
            RGTextureHandle texture,
            RHIResourceState finalState);
        void SetExportState(
            RGBufferHandle buffer,
            RHIResourceState finalState);
        void SetExportAccess(
            RGTextureHandle texture,
            const RHIAccessSnapshot& finalAccess);
        void SetExportAccess(
            RGBufferHandle buffer,
            const RHIAccessSnapshot& finalAccess);

        // Read resources
        RGTextureHandle Read(RGTextureHandle texture, RHIShaderStage stages = RHIShaderStage::AllGraphics);
        RGTextureHandle Read(RGTextureHandle texture,
                             RHIResourceState state,
                             RHIShaderStage stages = RHIShaderStage::AllGraphics);
        RGTextureHandle Read(RGTextureHandle texture, const RHIAccessSnapshot& access);
        RGTextureHandle Read(RGTextureHandle texture, const RGAccessDesc& access);
        RGBufferHandle Read(RGBufferHandle buffer, RHIShaderStage stages = RHIShaderStage::AllGraphics);
        RGBufferHandle Read(RGBufferHandle buffer,
                            RHIResourceState state,
                            RHIShaderStage stages = RHIShaderStage::AllGraphics);
        RGBufferHandle Read(RGBufferHandle buffer, const RHIAccessSnapshot& access);
        RGBufferHandle Read(RGBufferHandle buffer, const RGAccessDesc& access);
        RGTextureViewHandle Read(
            RGTextureViewHandle view,
            const RGAccessDesc& access);

        // Write resources
        RGTextureHandle Write(RGTextureHandle texture,
                              RHIResourceState state = RHIResourceState::RenderTarget,
                              RHIDiscardIntent discardIntent = RHIDiscardIntent::Preserve);
        RGTextureHandle Write(RGTextureHandle texture,
                              const RHIAccessSnapshot& access,
                              RHIDiscardIntent discardIntent = RHIDiscardIntent::Preserve);
        RGTextureHandle Write(RGTextureHandle texture, const RGAccessDesc& access);
        RGBufferHandle Write(RGBufferHandle buffer,
                             RHIResourceState state = RHIResourceState::UnorderedAccess,
                             RHIDiscardIntent discardIntent = RHIDiscardIntent::Preserve);
        RGBufferHandle Write(RGBufferHandle buffer,
                             const RHIAccessSnapshot& access,
                             RHIDiscardIntent discardIntent = RHIDiscardIntent::Preserve);
        RGBufferHandle Write(RGBufferHandle buffer, const RGAccessDesc& access);
        RGTextureViewHandle Write(
            RGTextureViewHandle view,
            const RGAccessDesc& access);

        // Read-write resources
        RGTextureHandle ReadWrite(RGTextureHandle texture);
        RGTextureHandle ReadWrite(RGTextureHandle texture, const RHIAccessSnapshot& access);
        RGTextureHandle ReadWrite(RGTextureHandle texture, const RGAccessDesc& access);
        RGBufferHandle ReadWrite(RGBufferHandle buffer);
        RGBufferHandle ReadWrite(RGBufferHandle buffer, const RHIAccessSnapshot& access);
        RGBufferHandle ReadWrite(RGBufferHandle buffer, const RGAccessDesc& access);
        RGTextureViewHandle ReadWrite(
            RGTextureViewHandle view,
            const RGAccessDesc& access);

        // Subresource-level access
        RGTextureHandle ReadMip(RGTextureHandle texture, uint32 mipLevel);
        RGTextureHandle WriteMip(RGTextureHandle texture, uint32 mipLevel);

        // Depth-stencil
        void SetDepthStencil(RGTextureHandle texture, bool depthWrite = true, bool stencilWrite = false);

        /** @brief Declare a texture view without realizing an RHI descriptor. */
        RGTextureViewHandle CreateTextureView(
            RGTextureHandle texture,
            const RHITextureViewDesc& desc);

        /**
         * Declare an intentionally inactive pass after checking its inputs.
         * Its slot and culling rules are unchanged. Declaring resource access
         * on the same pass is a compile error.
         */
        void DeclareNoWork();

        /** @brief Retain a setup-created resource until this graph execution completes. */
        [[nodiscard]] bool RetainSubmissionResource(
            Ref<RefCounted> resource);

    private:
        class Impl;
        Impl* m_impl = nullptr;
        friend class RenderGraph;
    };

    // =============================================================================
    // Render Graph
    // =============================================================================
    class RenderGraph
    {
    public:
        enum class QueueExecutionMode : uint8
        {
            GraphicsOnly = 0,
            /** @brief Record and submit an explicit Graphics/Compute/Copy DAG. */
            MultiQueue,
        };

        RenderGraph();
        ~RenderGraph();

        /**
         * @brief Select the physical queue contract used while recording passes.
         * @return False when passes have already been recorded and the mode cannot change.
         *
         * GraphicsOnly is the fail-closed default: Graphics, Compute, and Copy
         * passes all declare Graphics-domain resource access. MultiQueue must
         * be selected before AddPass so barriers and execution agree.
         */
        QueueExecutionMode GetQueueExecutionMode() const;

        /** @brief Report whether the compiled plan enables parallel recording. */
        [[nodiscard]] bool IsParallelRecordingEnabled() const noexcept;

        /** @brief Stable non-zero identity for this graph instance. */
        uint64 GetGraphIdentity() const;

        /** @brief Non-zero resource-recording generation for this definition. */
        uint64 GetRecordingGeneration() const;

        /** @brief Exact number of graph passes recorded in this definition. */
        [[nodiscard]] size_t GetRecordedPassCount() const noexcept;

        /** @brief Copy the recorded name without building a submission plan. Empty if out of range. */
        [[nodiscard]] std::string GetRecordedPassName(size_t index) const;

        /** Execution-only projection in definition order. Owns its strings so
         * reset or a subsequent recording cannot change a consumer's evidence. */
        struct PassOutcome
        {
            std::string name;
            bool culled = false;
            bool executedLastRun = false;
            bool semanticExecutionSucceededLastRun = false;
            std::string semanticExecutionDiagnostic;
        };
        [[nodiscard]] std::vector<PassOutcome> GetPassOutcomes() const;

        // Check one required pass without copying diagnostic strings for the full graph.
        [[nodiscard]] bool DidPassSucceed(size_t index, std::string_view name) const noexcept;

        // Observe the exact physical execution of this recording. A graph
        // dropped before execution produces no submission notification.
        [[nodiscard]] bool ObserveExecution(
            std::shared_ptr<IRenderGraphExecutionTerminalObserver> observer);

        // Create transient resources
        RGTextureHandle CreateTexture(const RHITextureDesc& desc,
                                      RenderWorkClass workClass = RenderWorkClass::Texture);
        RGBufferHandle CreateBuffer(const RHIBufferDesc& desc,
                                    RenderWorkClass workClass = RenderWorkClass::Texture);

        /** @brief Declare a graph-owned texture view. No RHI object is created here. */
        RGTextureViewHandle CreateTextureView(
            RGTextureHandle texture,
            const RHITextureViewDesc& desc);

        // Import external resources
        /** Retain an allocation owner before importing its physical resources.
         * A discarded definition releases it after the imported bindings. A
         * recorded graph transfers it to the execution alongside those bindings.
         */
        [[nodiscard]] bool RetainImportedResourceOwner(Ref<RefCounted> owner);
        RGTextureHandle ImportTexture(
            RHITextureRef texture,
            RHIResourceState initialState,
            const RGImportedResourceMetadata& metadata = {});
        RGBufferHandle ImportBuffer(
            RHIBufferRef buffer,
            RHIResourceState initialState,
            const RGImportedResourceMetadata& metadata = {});
        RGTextureHandle ImportTexture(
            RHITextureRef texture,
            const RHITextureAccessSnapshot& initialAccess,
            const RGImportedResourceMetadata& metadata = {});
        RGBufferHandle ImportBuffer(
            RHIBufferRef buffer,
            const RHIBufferAccessSnapshot& initialAccess,
            const RGImportedResourceMetadata& metadata = {});

        // Export final state for external usage
        void SetExportState(RGTextureHandle texture, RHIResourceState finalState);
        void SetExportState(RGBufferHandle buffer, RHIResourceState finalState);
        void SetExportAccess(RGTextureHandle texture, const RHIAccessSnapshot& finalAccess);
        void SetExportAccess(RGBufferHandle buffer, const RHIAccessSnapshot& finalAccess);

        /** @brief Get the realized snapshot after Execute, or the supplied initial snapshot otherwise. */
        RHITextureAccessSnapshot GetRealizedAccess(RGTextureHandle texture) const;
        RHIBufferAccessSnapshot GetRealizedAccess(RGBufferHandle buffer) const;

        /** Identity only while this recording owns the complete imported texture.
         * Borrowed, transient, partial and stale handles have no such identity. */
        [[nodiscard]] RHIResourceInstanceId GetImportedTextureInstanceId(
            RGTextureHandle handle) const noexcept;

        // Get resource descriptions
        /** @brief Pointer remains stable for the lifetime of this definition. */
        const RHITextureDesc* GetTextureDesc(RGTextureHandle handle) const;
        /** @brief Pointer remains stable for the lifetime of this definition. */
        const RHIBufferDesc* GetBufferDesc(RGBufferHandle handle) const;

        // Add passes
        template<typename Data>
        void AddPass(
            const char* name,
            RenderGraphPassType type,
            std::function<void(RenderGraphBuilder&, Data&)> setup,
            std::function<void(const Data&, RHICommandContext&)> execute);

        template<typename Data>
        void AddPass(
            const char* name,
            RenderGraphPassType type,
            RenderGraphQueueAffinity queueAffinity,
            std::function<void(RenderGraphBuilder&, Data&)> setup,
            std::function<void(const Data&, RHICommandContext&)> execute);

        template<typename Data>
        void AddPass(
            const char* name,
            RenderGraphPassType type,
            std::function<void(RenderGraphBuilder&, Data&)> setup,
            std::function<void(const Data&, RenderGraphPassContext&)> execute);

        template<typename Data>
        void AddPass(
            const char* name,
            RenderGraphPassType type,
            RenderGraphQueueAffinity queueAffinity,
            std::function<void(RenderGraphBuilder&, Data&)> setup,
            std::function<void(const Data&, RenderGraphPassContext&)> execute);

        struct RecordedQueueSubmission
        {
            RHIQueueSubmissionPlan plan;
            std::vector<RHICommandContextRef> ownedContexts;
        };

        enum class AsyncComputeFallbackReason : uint8
        {
            None,
            GraphNotCompiled,
            AsyncPlanningDisabled,
            BackendUnsupported,
            QueueFenceSignalUnsupported,
            QueueFenceWaitUnsupported,
            MissingComputeContext,
            MissingFence,
            NoEligibleComputePasses,
        };

        struct CompileStats
        {
            // Compile validity / capability honesty
            bool compileValid = true;
            /** @brief Deterministic hash of the final allocation-free plan. */
            uint64 planHash = 0;
            bool executionOrderFallbackUsed = false;
            bool asyncComputeSupported = false;
            bool asyncFallbackUsed = false;
            AsyncComputeFallbackReason asyncFallbackReason = AsyncComputeFallbackReason::None;
            uint32 asyncComputeEligiblePasses = 0;
            uint32 asyncComputeScheduledPasses = 0;
            uint32 asyncGraphicsScheduledPasses = 0;
            uint32 asyncFenceSignalCount = 0;
            uint32 asyncFenceWaitCount = 0;
            uint32 asyncCrossQueueDependencyCount = 0;
            uint32 asyncFinalQueueJoinCount = 0;
            uint32 executionQueueMismatchCount = 0;
            uint32 lastExecutedPassCount = 0;
            uint64 lastExecutionCpuDurationNanoseconds = 0;
            bool parallelRecordingEnabled = false;
            bool parallelRecordingUsed = false;
            uint32 lastParallelRecordingLevelCount = 0;
            uint32 lastParallelRecordingBatchCount = 0;
            uint32 partialRealizationRollbackCount = 0;
            uint32 physicalRealizationCount = 0;
            RGQueuePolicy requestedQueuePolicy = RGQueuePolicy::GraphicsOnly;
            RGQueuePolicy finalQueuePolicy = RGQueuePolicy::GraphicsOnly;
            std::string queueFallbackReason;
            bool memoryAliasingEnabled = false;
            bool memoryAliasingUnsupportedRequested = false;
            bool explicitAliasingBarriersSupported = false;

            // Pass statistics
            uint32 totalPasses = 0;
            uint32 culledPasses = 0;

            // Validation statistics
            uint32 validationWarningCount = 0;
            uint32 validationErrorCount = 0;
            uint32 emptyPassUsageCount = 0;
            uint32 invalidResourceUsageCount = 0;
            uint32 incompatibleStateUsageCount = 0;
            uint32 shaderStageMismatchUsageCount = 0;
            uint32 readBeforeWriteHazardCount = 0;
            uint32 uninitializedExportCount = 0;
            uint32 accessSnapshotMismatchCount = 0;
            uint32 compatibilityStateProjectionCount = 0;

            // Barrier statistics
            uint32 barrierCount = 0;
            uint32 textureBarrierCount = 0;
            uint32 bufferBarrierCount = 0;
            bool bufferRangeBarriersSupported = false;
            uint32 bufferRangeBarrierCollapseCount = 0;
            uint32 mergedBarrierCount = 0;
            uint32 mergedTextureBarrierCount = 0;
            uint32 mergedBufferBarrierCount = 0;
            uint32 crossPassMergedBarrierCount = 0;
            
            // Memory aliasing statistics
            uint32 totalTransientTextures = 0;
            uint32 totalTransientBuffers = 0;
            uint32 aliasedTextureCount = 0;
            uint32 aliasedBufferCount = 0;
            uint64 memoryWithoutAliasing = 0;  // Total memory if no aliasing
            uint64 memoryWithAliasing = 0;      // Actual memory used with aliasing
            uint32 transientHeapCount = 0;
            
            // Memory savings percentage (0-100)
            float GetMemorySavingsPercent() const {
                if (memoryWithoutAliasing == 0) return 0.0f;
                return 100.0f * (1.0f - static_cast<float>(memoryWithAliasing) / 
                    static_cast<float>(memoryWithoutAliasing));
            }
        };

        enum class DiagnosticResourceType : uint8
        {
            Texture,
            Buffer,
        };

        enum class DiagnosticExecutionQueue : uint8
        {
            Unknown,
            Graphics,
            Compute,
            Copy,
        };

        enum class DiagnosticSyncReason : uint8
        {
            CrossQueueDependency,
            FinalQueueJoin,
        };

        enum class DiagnosticAccessType : uint8
        {
            Read,
            Write,
            ReadWrite,
        };

        struct ResourceUsageDiagnostic
        {
            DiagnosticResourceType type = DiagnosticResourceType::Texture;
            DiagnosticAccessType access = DiagnosticAccessType::Read;
            uint32 resourceIndex = RVX_INVALID_INDEX;
            RHIResourceState desiredState = RHIResourceState::Common;
            RHIAccessSnapshot desiredAccess;
            RHIShaderStage stages = RHIShaderStage::None;
            bool hasSubresourceRange = false;
            RHISubresourceRange subresourceRange = RHISubresourceRange::All();
            bool hasRange = false;
            uint64 offset = 0;
            uint64 size = RVX_WHOLE_SIZE;
        };

        struct PassDiagnostic
        {
            uint32 index = RVX_INVALID_INDEX;
            std::string name;
            RenderGraphPassType type = RenderGraphPassType::Graphics;
            RenderGraphQueueAffinity queueAffinity =
                RenderGraphQueueAffinity::Default;
            bool culled = false;
            DiagnosticExecutionQueue plannedExecutionQueue =
                DiagnosticExecutionQueue::Graphics;
            bool executedLastRun = false;
            bool semanticExecutionSucceededLastRun = true;
            std::string semanticExecutionDiagnostic;
            DiagnosticExecutionQueue executionQueue = DiagnosticExecutionQueue::Unknown;
            uint32 executionSerial = RVX_INVALID_INDEX;
            uint64 cpuDurationNanoseconds = 0;
            uint32 textureBarrierCount = 0;
            uint32 bufferBarrierCount = 0;
            uint32 aliasingBarrierCount = 0;
            std::vector<uint32> dependencies;
            std::vector<uint32> dependents;
            std::vector<ResourceUsageDiagnostic> usages;
        };

        struct ResourceDiagnostic
        {
            DiagnosticResourceType type = DiagnosticResourceType::Texture;
            uint32 index = RVX_INVALID_INDEX;
            std::string name;
            bool imported = false;
            RGImportedResourceClass importedResourceClass =
                RGImportedResourceClass::External;
            bool pooled = false;
            bool used = false;
            uint32 firstUsePass = RVX_INVALID_INDEX;
            uint32 lastUsePass = RVX_INVALID_INDEX;
            uint64 estimatedMemoryBytes = 0;
            bool aliased = false;
            uint32 aliasHeapIndex = RVX_INVALID_INDEX;
            uint64 aliasHeapOffset = 0;
            RHIResourceState initialState = RHIResourceState::Undefined;
            RHIResourceState currentState = RHIResourceState::Undefined;
            RHIAccessSnapshot initialAccess;
            RHIAccessSnapshot currentAccess;
            bool hasExportState = false;
            RHIResourceState exportState = RHIResourceState::Undefined;
            bool hasExportAccess = false;
            RHIAccessSnapshot exportAccess;

            // Texture fields
            uint32 width = 0;
            uint32 height = 0;
            uint32 depth = 0;
            uint32 mipLevels = 0;
            uint32 arraySize = 0;
            RHIFormat format = RHIFormat::Unknown;

            // Buffer fields
            uint64 bufferSize = 0;
            uint32 stride = 0;
        };

        struct QueueBatchDiagnostic
        {
            uint32 batchIndex = RVX_INVALID_INDEX;
            DiagnosticExecutionQueue queue = DiagnosticExecutionQueue::Unknown;
            uint32 firstExecutionSerial = RVX_INVALID_INDEX;
            uint32 lastExecutionSerial = RVX_INVALID_INDEX;
            uint64 cpuDurationNanoseconds = 0;
            std::vector<uint32> passIndices;
        };

        struct PlannedQueueBatchDiagnostic
        {
            uint32 batchIndex = RVX_INVALID_INDEX;
            uint32 dependencyLevel = 0;
            DiagnosticExecutionQueue queue = DiagnosticExecutionQueue::Unknown;
            std::vector<uint32> passIndices;
            std::vector<uint32> prerequisiteBatchIndices;
            std::vector<uint32> prerequisiteSyncIndices;
            bool syntheticInitialRelease = false;
            bool syntheticTerminal = false;
        };

        struct PlannedQueueSyncDiagnostic
        {
            uint32 syncIndex = RVX_INVALID_INDEX;
            uint32 sourceBatchIndex = RVX_INVALID_INDEX;
            uint32 targetBatchIndex = RVX_INVALID_INDEX;
            DiagnosticExecutionQueue sourceQueue = DiagnosticExecutionQueue::Unknown;
            DiagnosticExecutionQueue targetQueue = DiagnosticExecutionQueue::Unknown;
            DiagnosticSyncReason reason = DiagnosticSyncReason::CrossQueueDependency;
            uint32 sourcePassIndex = RVX_INVALID_INDEX;
            uint32 targetPassIndex = RVX_INVALID_INDEX;
            bool coveredByActualSync = false;
            uint32 actualSyncIndex = RVX_INVALID_INDEX;
        };

        struct SubmissionPlan
        {
            std::vector<PlannedQueueBatchDiagnostic> queueBatches;
            std::vector<PlannedQueueSyncDiagnostic> queueSyncs;
            uint32 queueBatchCount = 0;
            uint32 dependencyLevelCount = 0;
            uint32 asyncOverlapCandidateLevelCount = 0;
            uint32 computeBatchCount = 0;
            uint32 copyBatchCount = 0;
            uint32 queueSyncCount = 0;
            uint32 crossQueueSyncCount = 0;
            uint32 terminalGraphicsBatchIndex = RVX_INVALID_INDEX;
        };

        struct QueueSyncDiagnostic
        {
            uint32 syncIndex = RVX_INVALID_INDEX;
            DiagnosticExecutionQueue sourceQueue = DiagnosticExecutionQueue::Unknown;
            DiagnosticExecutionQueue targetQueue = DiagnosticExecutionQueue::Unknown;
            DiagnosticSyncReason reason = DiagnosticSyncReason::CrossQueueDependency;
            uint64 fenceValue = 0;
            uint32 sourcePassIndex = RVX_INVALID_INDEX;
            uint32 targetPassIndex = RVX_INVALID_INDEX;
            bool coversPlannedSync = false;
            uint32 plannedSyncIndex = RVX_INVALID_INDEX;
        };

        /** @brief Physical execution telemetry, separate from pure compile data. */
        struct ExecutionDiagnostics
        {
            uint32 physicalRealizationCount = 0;
            uint32 partialRollbackCount = 0;
            uint32 recordingTextureLeases = 0;
            uint32 recordingBufferLeases = 0;
            uint32 inFlightTextureLeases = 0;
            uint32 inFlightBufferLeases = 0;
            uint64 leaseCommitCount = 0;
            uint64 leaseAbortCount = 0;
            uint64 leaseDeviceLostCount = 0;
            uint64 leaseValidationFailureCount = 0;
            uint32 transientViewCount = 0;
            uint64 transientViewCreationFailures = 0;
            RHIDescriptorDiagnostics descriptors;
        };

        struct Diagnostics
        {
            const char* schemaId = RVX_RENDER_GRAPH_DIAGNOSTICS_SCHEMA_ID;
            uint32 schemaVersion = RVX_RENDER_GRAPH_DIAGNOSTICS_SCHEMA_VERSION;
            CompileStats compileStats;
            ExecutionDiagnostics execution;
            std::vector<PassDiagnostic> passes;
            std::vector<ResourceDiagnostic> resources;
            std::vector<QueueBatchDiagnostic> queueBatches;
            std::vector<PlannedQueueBatchDiagnostic> plannedQueueBatches;
            std::vector<PlannedQueueSyncDiagnostic> plannedQueueSyncs;
            std::vector<QueueSyncDiagnostic> queueSyncs;
            std::vector<uint32> executionOrder;
            uint32 plannedQueueBatchCount = 0;
            uint32 plannedDependencyLevelCount = 0;
            uint32 plannedAsyncOverlapCandidateLevelCount = 0;
            uint32 plannedComputeBatchCount = 0;
            uint32 plannedCopyBatchCount = 0;
            uint32 plannedQueueSyncCount = 0;
            uint32 plannedCrossQueueSyncCount = 0;
            uint32 plannedTerminalGraphicsBatchIndex = RVX_INVALID_INDEX;
            uint32 plannedQueueSyncCoveredCount = 0;
            uint32 plannedQueueSyncUncoveredCount = 0;
            uint32 actualQueueBatchCount = 0;
            uint32 actualQueueSwitchCount = 0;
            uint32 actualQueueSyncCount = 0;
            uint32 actualCrossQueueSyncCount = 0;
            uint32 actualMatchedPlannedSyncCount = 0;
            uint32 actualUnplannedQueueSyncCount = 0;
            uint32 actualConservativeFinalJoinCount = 0;
            uint64 estimatedTransientMemoryBytes = 0;
            uint64 estimatedUsedTransientMemoryBytes = 0;
            uint64 estimatedImportedMemoryBytes = 0;
            uint64 estimatedUsedImportedMemoryBytes = 0;

            // Serialize the captured definition without revisiting the live graph.
            [[nodiscard]] std::string ExportText() const;
            [[nodiscard]] std::string ExportJson() const;
            [[nodiscard]] std::string ExportGraphviz() const;
        };

        const CompileStats& GetCompileStats() const;
        const std::vector<std::string>& GetCompileDiagnostics() const;
        SubmissionPlan GetSubmissionPlan() const;
        Diagnostics GetDiagnostics() const;
        std::string ExportDiagnosticsText() const;
        std::string ExportDiagnosticsJson() const;
        bool SaveDiagnosticsJson(const char* filename) const;

        // Compiled plan diagnostics
        bool IsMemoryAliasingEnabled() const;

        // Debug/Visualization
        std::string ExportGraphviz() const;
        bool SaveGraphviz(const char* filename) const;

    private:
        friend class RenderGraphPassContext;
        friend class RenderGraphCompiler;
        friend class RenderGraphExecutor;
        friend class RenderGraphValidationAccess;
        void ConfigureDeviceForValidation(IRHIDevice* device);
        void ConfigurePoolForValidation(TransientResourcePool* pool);
        void SetParallelRecordingEnabledForValidation(bool enabled) noexcept;
        void SetMemoryAliasingEnabledForValidation(bool enabled);
        bool SetQueueExecutionModeForValidation(QueueExecutionMode mode);
        void CompilePlanInternal();
        void CompilePlanInternal(const RenderGraphCompileOptions& options);
        void RecordGraphicsPlanInternal(RHICommandContext& context);
        bool RecordQueueSubmissionInternal(
            RecordedQueueSubmission& submission);
        [[nodiscard]] RenderGraphExecution TakeExecutionInternal();
        [[nodiscard]] RenderGraphExecution TakeExecutionInternal(
            RecordedQueueSubmission&& submission);
        RHITexture* ResolveTexture(RGTextureHandle handle) const;
        RHIBuffer* ResolveBuffer(RGBufferHandle handle) const;
        void ResetDefinitionForValidation();
        RGTextureHandle ImportTextureBorrowedForValidation(
            RHITexture* texture,
            const RHITextureAccessSnapshot& initialAccess,
            const RGImportedResourceMetadata& metadata = {});
        RGBufferHandle ImportBufferBorrowedForValidation(
            RHIBuffer* buffer,
            const RHIBufferAccessSnapshot& initialAccess,
            const RGImportedResourceMetadata& metadata = {});
        [[nodiscard]] bool FinalizeInternal(
            const RenderGraphCompileOptions& options);
        [[nodiscard]] RenderGraphExecution PrepareExecutionInternal(
            const RenderGraphExecutionEnvironment& environment);
        void AddPassInternal(
            const char* name,
            RenderGraphPassType type,
            RenderGraphQueueAffinity queueAffinity,
            std::function<void(RenderGraphBuilder&)> setup,
            std::function<void(RenderGraphPassContext&)> execute);
        RHITextureView* ResolveTextureView(RGTextureViewHandle handle) const;
        [[nodiscard]] bool RetainExecutionResource(Ref<RefCounted> resource);

        class Impl;
        std::unique_ptr<Impl> m_impl;
    };

    template<typename Data>
    void RenderGraph::AddPass(
        const char* name,
        RenderGraphPassType type,
        std::function<void(RenderGraphBuilder&, Data&)> setup,
        std::function<void(const Data&, RHICommandContext&)> execute)
    {
        AddPass<Data>(
            name,
            type,
            RenderGraphQueueAffinity::Default,
            std::move(setup),
            std::move(execute));
    }

    template<typename Data>
    void RenderGraph::AddPass(
        const char* name,
        RenderGraphPassType type,
        RenderGraphQueueAffinity queueAffinity,
        std::function<void(RenderGraphBuilder&, Data&)> setup,
        std::function<void(const Data&, RHICommandContext&)> execute)
    {
        auto data = std::make_shared<Data>();
        AddPassInternal(
            name,
            type,
            queueAffinity,
            [data, setup](RenderGraphBuilder& builder)
            {
                setup(builder, *data);
            },
            [data, execute](RenderGraphPassContext& context)
            {
                execute(*data, context.Commands());
            });
    }

    template<typename Data>
    void RenderGraph::AddPass(
        const char* name,
        RenderGraphPassType type,
        std::function<void(RenderGraphBuilder&, Data&)> setup,
        std::function<void(const Data&, RenderGraphPassContext&)> execute)
    {
        AddPass<Data>(
            name,
            type,
            RenderGraphQueueAffinity::Default,
            std::move(setup),
            std::move(execute));
    }

    template<typename Data>
    void RenderGraph::AddPass(
        const char* name,
        RenderGraphPassType type,
        RenderGraphQueueAffinity queueAffinity,
        std::function<void(RenderGraphBuilder&, Data&)> setup,
        std::function<void(const Data&, RenderGraphPassContext&)> execute)
    {
        auto data = std::make_shared<Data>();
        AddPassInternal(
            name,
            type,
            queueAffinity,
            [data, setup](RenderGraphBuilder& builder)
            {
                setup(builder, *data);
            },
            [data, execute](RenderGraphPassContext& context)
            {
                execute(*data, context);
            });
    }

} // namespace RVX
