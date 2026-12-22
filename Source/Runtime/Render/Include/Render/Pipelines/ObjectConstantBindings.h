#pragma once

#include "Render/Pipelines/RasterBindingTypes.h"

#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

namespace RVX
{
    class FrameConstantUploadArena;
    class RenderRetirementQueue;
    class RenderSubmissionTracker;
    struct GPUCompletionToken;

    /** Owns object constants, immutable page descriptors, and their completion lifecycle. */
    class ObjectConstantBindings final
    {
    public:
        ObjectConstantBindings();
        ~ObjectConstantBindings();
        ObjectConstantBindings(const ObjectConstantBindings&) = delete;
        ObjectConstantBindings& operator=(const ObjectConstantBindings&) = delete;

        bool Initialize(IRHIDevice* device, RHIDescriptorSetLayout* objectLayout);
        bool InitializeDescriptorSet();
        void Shutdown() noexcept;
        void BeginFrame() noexcept;
        void SetSubmissionTracker(RenderSubmissionTracker* tracker) noexcept;
        [[nodiscard]] std::shared_ptr<const void> PinRecordedObjectPage(RHIBuffer* buffer);
        [[nodiscard]] bool IsRecordedObjectPageReusable(
            RHIBuffer* buffer, const std::shared_ptr<const void>& pin) const noexcept;
        [[nodiscard]] bool NotifySubmission(const GPUCompletionToken& completion) noexcept;
        void ReleaseUnsubmittedFrame() noexcept;
        void RetireOwnerSnapshots(const GPUCompletionToken& completion,
                                  RenderRetirementQueue& retirement);
        bool EnsureObjectInstanceFallbackBuffer();
        bool EnsureObjectSkinningPaletteFallbackBuffers();
        bool ResolveSkinningPaletteBuffers(const SkinningPaletteBufferBinding& requested,
                                           SkinningPaletteBufferBinding& outResolved) const;
        [[nodiscard]] RHIDescriptorSet* GetDescriptorSet() const noexcept { return m_objectDescriptorSet.Get(); }
        [[nodiscard]] RHIDescriptorSetLayout* GetObjectSetLayout() const noexcept { return m_objectLayout.Get(); }
        [[nodiscard]] uint64 GetStride() const noexcept { return m_objectConstantStride; }
        [[nodiscard]] uint64 GetCurrentOffset() const noexcept { return m_currentObjectConstantOffset; }
        bool UpdateObjectInstanceBuffer(RHIBuffer* instanceBuffer);
        bool BuildObjectConstants(const Mat4& worldMatrix, const Mat4& normalMatrix,
            const Mat4& previousWorldMatrix, const Mat4& previousViewProjectionMatrix,
            bool previousWorldViewProjectionValid, bool receivesShadow,
            const SkinningPaletteBufferBinding& skinningPalettes,
            const SkinningPaletteSliceBinding& skinningSlice, ObjectConstants& outConstants) const;
        bool CreateObjectConstantBinding(const Mat4& worldMatrix, const Mat4& normalMatrix,
            const Mat4& previousWorldMatrix, const Mat4& previousViewProjectionMatrix,
            bool previousWorldViewProjectionValid, bool receivesShadow,
            const SkinningPaletteBufferBinding& skinningPalettes,
            const SkinningPaletteSliceBinding& skinningSlice, RHIBuffer* instanceBuffer,
            ObjectConstantBinding& outBinding);
        [[nodiscard]] bool CreateRigidObjectConstantBindings(
            std::span<const RigidObjectConstantInput> inputs,
            const Mat4& previousViewProjectionMatrix,
            std::vector<ObjectConstantBinding>& outBindings);
        bool UpdateObjectConstants(const Mat4& worldMatrix, const Mat4& normalMatrix,
            const Mat4& previousWorldMatrix, const Mat4& previousViewProjectionMatrix,
            bool previousWorldViewProjectionValid, bool receivesShadow,
            const SkinningPaletteBufferBinding& skinningPalettes,
            const SkinningPaletteSliceBinding& skinningSlice);

    private:
        RHIDescriptorSetRef CreateObjectDescriptorSet();
        RHIDescriptorSetRef CreateObjectConstantPageDescriptor(uint64 pageIdentity,
            RHIBuffer* constantBuffer, RHIBuffer* instanceBuffer,
            RHIBuffer* currentPaletteBuffer, RHIBuffer* previousPaletteBuffer,
            bool cacheFallbackInstance);
        uint64 AllocateObjectConstantSlot();

        IRHIDevice* m_device = nullptr;
        RHIDescriptorSetLayoutRef m_objectLayout;
        RHIBufferRef m_objectConstantBuffer;
        RHIBufferRef m_objectInstanceFallbackBuffer;
        RHIBufferRef m_objectSkinningCurrentFallbackBuffer;
        RHIBufferRef m_objectSkinningPreviousFallbackBuffer;
        SkinningPaletteBufferBinding m_objectDescriptorSkinningPalettes;
        RHIDescriptorSetRef m_objectDescriptorSet;
        std::unique_ptr<FrameConstantUploadArena> m_objectConstantUploadArena;

        // Only empty CPU storage is reusable. GPU pages and bindings keep
        // their own, independent completion and lifetime rules.
        struct RigidUploadSlot;
        std::mutex m_stagingMutex;
        std::vector<RigidUploadSlot> m_rigidStaging;

        struct ObjectPageDescriptorKey
        {
            uint64 pageIdentity = 0;
            RHIBuffer* instanceBuffer = nullptr;
            RHIBuffer* currentPaletteBuffer = nullptr;
            RHIBuffer* previousPaletteBuffer = nullptr;
            bool operator==(const ObjectPageDescriptorKey& other) const noexcept
            {
                return pageIdentity == other.pageIdentity &&
                       instanceBuffer == other.instanceBuffer &&
                       currentPaletteBuffer == other.currentPaletteBuffer &&
                       previousPaletteBuffer == other.previousPaletteBuffer;
            }
        };
        struct ObjectPageDescriptorKeyHash
        {
            size_t operator()(const ObjectPageDescriptorKey& key) const noexcept
            {
                return std::hash<uint64>{}(key.pageIdentity) ^
                    (std::hash<RHIBuffer*>{}(key.instanceBuffer) << 1) ^
                    (std::hash<RHIBuffer*>{}(key.currentPaletteBuffer) << 2) ^
                    (std::hash<RHIBuffer*>{}(key.previousPaletteBuffer) << 3);
            }
        };
        std::unordered_map<ObjectPageDescriptorKey,
                           RHIDescriptorSetRef,
                           ObjectPageDescriptorKeyHash> m_objectPageDescriptorCache;
        std::vector<Ref<RefCounted>> m_pendingOwnerRetirements;
        uint64 m_objectConstantStride = 0;
        uint64 m_objectConstantCursor = 0;
        uint64 m_currentObjectConstantOffset = 0;
    };
} // namespace RVX
