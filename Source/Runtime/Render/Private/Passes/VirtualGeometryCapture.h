#pragma once

#include "Passes/VirtualGeometryRaster.h"
#include "RHI/RHIIndirectExecution.h"
#include "Render/VirtualGeometry/VirtualGeometryEvidence.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <utility>

namespace RVX
{
    // One capture per graph definition. Draw and readback callbacks may record
    // on different workers in either order. Neither waits for GPU completion.
    class VirtualGeometryCapture final : public std::enable_shared_from_this<VirtualGeometryCapture>
    {
    public:
        [[nodiscard]] bool AddReadback(RenderGraph& graph, IRHIDevice& device,
                                       const VirtualGeometryRasterOutput& raster,
                                       const VirtualGeometryEvidence& identity)
        {
            const std::scoped_lock lock(m_mutex);
            const auto owner = weak_from_this().lock();
            if (!owner || m_registered || m_failed || !ValidIdentity(raster, identity))
                return Reject();

            const std::array<RGBufferHandle, 3> sources{raster.visibility, raster.arguments, raster.indices};
            const std::array<RHIBufferUsage, 3> roles{
                RHIBufferUsage::ShaderResource, RHIBufferUsage::IndirectArgs, RHIBufferUsage::Index};
            const std::array<uint64, 3> sizes{
                uint64{raster.leafCount} * sizeof(uint32),
                uint64{raster.blockCount} * sizeof(IndirectDrawIndexedCommand),
                uint64{raster.triangleCount} * 3u * sizeof(uint32)};
            for (size_t i = 0; i < sources.size(); ++i)
            {
                // GetBufferDesc checks graph identity and recording generation.
                const auto* desc = graph.GetBufferDesc(sources[i]);
                if (!desc || sources[i].hasRange || desc->size != sizes[i] ||
                    desc->stride != sizeof(uint32) || !HasFlag(desc->usage, roles[i]) ||
                    !HasFlag(desc->usage, RHIBufferUsage::Structured) ||
                    !HasFlag(desc->usage, RHIBufferUsage::UnorderedAccess) ||
                    !HasFlag(desc->usage, RHIBufferUsage::CopySrc))
                    return Reject();
                for (size_t j = 0; j < i; ++j)
                    if (sources[i].index == sources[j].index)
                        return Reject();
                m_offsets[i + 1] = m_offsets[i] + sizes[i];
            }
            if (m_offsets.back() > (std::numeric_limits<size_t>::max)())
                return Reject();

            RHIBufferDesc desc;
            desc.size = m_offsets.back();
            desc.usage = RHIBufferUsage::CopyDst;
            desc.memoryType = RHIMemoryType::Readback;
            desc.debugName = "VirtualGeometryCaptureStaging";
            m_staging = device.CreateBuffer(desc);
            if (!m_staging || m_staging->GetSize() != desc.size ||
                m_staging->GetMemoryType() != RHIMemoryType::Readback ||
                !HasFlag(m_staging->GetUsage(), RHIBufferUsage::CopyDst) ||
                !m_staging->GetResourceInstanceId().IsValid())
                return Reject();

            const auto target = graph.ImportBuffer(m_staging, RHIResourceState::CopyDest,
                {"VirtualGeometryCaptureStaging", RGImportedResourceClass::Persistent});
            if (!target.IsValid())
                return Reject();
            graph.SetExportState(target, RHIResourceState::CopyDest);
            m_identity = identity;
            m_raster = raster;
            graph.AddPass<CopyData>("VirtualGeometryCaptureReadback", RenderGraphPassType::Copy,
                RenderGraphQueueAffinity::Graphics,
                [sources, target](RenderGraphBuilder& builder, CopyData& data)
                {
                    for (size_t i = 0; i < sources.size(); ++i)
                        data.sources[i] = builder.Read(sources[i], RHIResourceState::CopySource, RHIShaderStage::All);
                    data.target = builder.Write(target, MakeRGAccessDesc(RHIResourceState::CopyDest,
                                                                        RHIShaderStage::All));
                },
                [owner](const CopyData& data, RenderGraphPassContext& context)
                {
                    if (!owner->RecordCopy(data, context))
                        context.MarkExecutionFailed("Virtual geometry readback recording failed");
                });
            m_registered = true;
            return true;
        }

        // Called only after recording the FixedCount draw with offset zero.
        [[nodiscard]] bool MarkDrawRecorded(RHIBuffer* indices, RHIBuffer* arguments, uint32 blocks)
        {
            const std::scoped_lock lock(m_mutex);
            if (!m_registered || m_failed || m_drawn || m_resolved || !indices || !arguments ||
                blocks != m_identity.submittedCommands || indices->GetSize() != Size(2) ||
                arguments->GetSize() != Size(1) || !HasFlag(indices->GetUsage(), RHIBufferUsage::Index) ||
                !HasFlag(arguments->GetUsage(), RHIBufferUsage::IndirectArgs))
                return Reject();
            m_drawIndices = indices->GetResourceInstanceId();
            m_drawArguments = arguments->GetResourceInstanceId();
            if (!m_drawIndices.IsValid() || !m_drawArguments.IsValid() || m_drawIndices == m_drawArguments)
                return Reject();
            m_drawn = true;
            return true;
        }

        // The caller verifies successful execution, presentation and device idle.
        // Publish only a complete observation, at most once, for this exact request.
        [[nodiscard]] bool ResolveAfterIdle(uint64 frame, uint64 request, VirtualGeometryEvidence& out)
        {
            out = {};
            const std::scoped_lock lock(m_mutex);
            if (!m_registered || m_failed || !m_drawn || !m_copied || m_resolved ||
                frame != m_identity.frameSequence || request != m_identity.requestId ||
                !m_raster.ReadyForDraw() || m_drawIndices != m_copyIndices ||
                m_drawArguments != m_copyArguments || !m_staging || m_staging->GetSize() != m_offsets.back())
                return Reject();

            m_resolved = true;
            const auto* bytes = static_cast<const uint8*>(m_staging->Map());
            if (!bytes)
                return Reject();
            struct Unmap
            {
                RHIBuffer* buffer;
                ~Unmap() { buffer->Unmap(); }
            } mapping{m_staging.Get()};
            auto evidence = m_identity;
            if (!Decode(bytes, evidence))
                return Reject();
            out = std::move(evidence);
            return true;
        }

    private:
        static constexpr uint32 RVX_BLOCK_TRIANGLES = 256;
        static constexpr uint32 RVX_LEAF_TRIANGLES = 128;

        struct CopyData
        {
            std::array<RGBufferHandle, 3> sources{};
            RGBufferHandle target{};
        };

        static bool ValidIdentity(const VirtualGeometryRasterOutput& raster, const VirtualGeometryEvidence& id)
        {
            const auto faces = uint64{id.sourceTriangles};
            const auto leaves = uint64{id.leafCount};
            return id.frameSequence && id.requestId && id.objectId && id.meshAssetId && id.materialAssetId &&
                id.meshContentRevision && id.streamGeneration && id.meshIndex != RVX_INVALID_INDEX &&
                id.materialId != RVX_INVALID_INDEX && id.pageCount && id.pageCount <= leaves &&
                uint64{id.firstPage} + id.pageCount <= RVX_INVALID_INDEX && id.vertexCount &&
                leaves <= faces && faces <= leaves * RVX_LEAF_TRIANGLES && faces * 3u <= RVX_INVALID_INDEX &&
                id.sourceTriangles == raster.triangleCount && id.leafCount == raster.leafCount &&
                id.submittedCommands == raster.blockCount &&
                raster.blockCount == (faces + RVX_BLOCK_TRIANGLES - 1u) / RVX_BLOCK_TRIANGLES &&
                id.modelDigest != Hash::SHA256Digest{} && id.meshDigest != Hash::SHA256Digest{} &&
                id.directoryDigest != Hash::SHA256Digest{} &&
                !id.visibleLeaves && !id.nonEmptyCommands && !id.visibleTriangles && id.visibleLeafWords.empty() &&
                id.visibilityDigest == Hash::SHA256Digest{} && id.commandDigest == Hash::SHA256Digest{} &&
                id.indexDigest == Hash::SHA256Digest{};
        }

        uint64 Size(size_t index) const { return m_offsets[index + 1] - m_offsets[index]; }

        bool Reject()
        {
            m_failed = true;
            return false;
        }

        bool RecordCopy(const CopyData& data, RenderGraphPassContext& context)
        {
            const std::scoped_lock lock(m_mutex);
            auto* staging = context.GetBuffer(data.target);
            if (!m_registered || m_failed || m_copied || m_resolved || !staging ||
                staging != m_staging.Get() || !context.RetainSubmissionResource(Ref<RefCounted>(m_staging)))
                return Reject();
            std::array<RHIBuffer*, 3> buffers{};
            for (size_t i = 0; i < buffers.size(); ++i)
            {
                auto* buffer = context.GetBuffer(data.sources[i]);
                buffers[i] = buffer;
                if (!buffer || buffer->GetSize() != Size(i) || !HasFlag(buffer->GetUsage(), RHIBufferUsage::CopySrc))
                    return Reject();
                const auto id = buffer->GetResourceInstanceId();
                if (!id.IsValid() || id == staging->GetResourceInstanceId())
                    return Reject();
                for (size_t j = 0; j < i; ++j)
                    if (id == buffers[j]->GetResourceInstanceId())
                        return Reject();
            }
            // The producer initializes every slot, including the unused tails.
            // Only the GPU copy covers these tails. Decode never consumes them.
            for (size_t i = 0; i < buffers.size(); ++i)
                context.Commands().CopyBuffer(buffers[i], staging, 0, m_offsets[i], Size(i));
            m_copyArguments = buffers[1]->GetResourceInstanceId();
            m_copyIndices = buffers[2]->GetResourceInstanceId();
            m_copied = true;
            return true;
        }

        static uint32 ReadWord(const uint8* bytes)
        {
            uint32 word = 0;
            std::memcpy(&word, bytes, sizeof(word));
            return word;
        }

        bool Decode(const uint8* bytes, VirtualGeometryEvidence& evidence) const
        {
            evidence.visibleLeafWords.assign((evidence.leafCount + 31u) / 32u, 0u);
            for (uint32 i = 0; i < evidence.leafCount; ++i)
            {
                const uint32 bit = ReadWord(bytes + size_t{i} * sizeof(uint32));
                if (bit > 1)
                    return false;
                evidence.visibleLeaves += bit;
                evidence.visibleLeafWords[i / 32u] |= bit << (i % 32u);
            }
            const auto* commands = bytes + m_offsets[1];
            const auto* indices = bytes + m_offsets[2];
            Hash::SHA256Hasher validIndices;
            for (uint32 block = 0; block < evidence.submittedCommands; ++block)
            {
                IndirectDrawIndexedCommand cmd{};
                std::memcpy(&cmd, commands + size_t{block} * sizeof(cmd), sizeof(cmd));
                const uint32 base = block * RVX_BLOCK_TRIANGLES;
                const uint32 count = (std::min)(RVX_BLOCK_TRIANGLES, evidence.sourceTriangles - base);
                if (cmd.instanceCount != 1 || cmd.vertexOffset || cmd.firstInstance || cmd.firstIndex != base * 3u ||
                    cmd.indexCount % 3u || cmd.indexCount > count * 3u)
                    return false;
                if (!cmd.indexCount)
                    continue;
                const auto* prefix = indices + size_t{cmd.firstIndex} * sizeof(uint32);
                for (uint32 i = 0; i < cmd.indexCount; ++i)
                    if (ReadWord(prefix + size_t{i} * sizeof(uint32)) >= evidence.vertexCount)
                        return false;
                validIndices.Update(prefix, size_t{cmd.indexCount} * sizeof(uint32));
                ++evidence.nonEmptyCommands;
                evidence.visibleTriangles += cmd.indexCount / 3u;
            }
            // Each source leaf owns between one and 128 triangles. The offline
            // source audit checks their exact ownership and stable corner order.
            const auto possible = [](uint32 leaves, uint32 triangles)
            {
                return leaves <= triangles && triangles <= uint64{leaves} * RVX_LEAF_TRIANGLES;
            };
            if (!possible(evidence.visibleLeaves, evidence.visibleTriangles) ||
                !possible(evidence.leafCount - evidence.visibleLeaves,
                          evidence.sourceTriangles - evidence.visibleTriangles))
                return false;
            evidence.visibilityDigest = Hash::ComputeSHA256(bytes, static_cast<size_t>(Size(0)));
            evidence.commandDigest = Hash::ComputeSHA256(commands, static_cast<size_t>(Size(1)));
            evidence.indexDigest = validIndices.FinalizeDigest();
            return true;
        }

        std::mutex m_mutex;
        VirtualGeometryRasterOutput m_raster{};
        VirtualGeometryEvidence m_identity{};
        RHIBufferRef m_staging{};
        std::array<uint64, 4> m_offsets{};
        RHIResourceInstanceId m_drawIndices{};
        RHIResourceInstanceId m_drawArguments{};
        RHIResourceInstanceId m_copyIndices{};
        RHIResourceInstanceId m_copyArguments{};
        bool m_registered = false;
        bool m_failed = false;
        bool m_drawn = false;
        bool m_copied = false;
        bool m_resolved = false;
    };
}
