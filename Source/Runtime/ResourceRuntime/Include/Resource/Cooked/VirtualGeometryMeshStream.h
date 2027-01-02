#pragma once

#include "RenderContracts/ResourceUploadRequest.h"
#include "RenderContracts/RenderWorkBudget.h"
#include "Resource/Cooked/VirtualGeometryPageStream.h"
#include "Resource/Types/MeshResource.h"

#include <array>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace RVX::Resource
{
    struct VirtualGeometryStreamDesc
    {
        std::filesystem::path path;
        CookedMeshSourceIdentity source{};
        Hash::SHA256Digest directoryDigest{};
        uint32 maxResidentPages = 12;
        uint32 maxInFlight = 4;
        // Update ticks available to retry transient queue pressure after copying V6.
        uint32 maxEnqueueRetries = 0;
    };

    enum class VirtualGeometryMeshState : uint8
    {
        Closed,
        Streaming,
        Ready,
        Fallback
    };

    struct VirtualGeometryPreparedMesh
    {
        VirtualGeometryUpload metadata{};
        std::vector<VirtualGeometryUploadLeaf> leaves;
        // Indexed by original LOD0 triangle ordinal, not by companion order.
        std::vector<VirtualGeometryUploadTriangle> triangles;
    };

    /**
     * Single owner outside the worker pool. Open reads only a trusted V2 directory.
     * The caller supplies the cooked model identity and admits only static, single-section
     * meshes. V2 cannot prove model ownership, deformation policy or the current LOD0 bytes.
     * Keep the original mesh until downstream validation and GPU publication succeed.
     *
     * Pump never waits for jobs. Stop before replacing a session or shutting down JobSystem.
     * The returned pointer is borrowed until Stop, fallback or budget invalidation.
     * Directory/cache bookkeeping follows VirtualGeometryPageStream's accounting policy.
     */
    class VirtualGeometryMeshStream final
    {
    public:
        VirtualGeometryMeshStream() = default;
        ~VirtualGeometryMeshStream();
        VirtualGeometryMeshStream(const VirtualGeometryMeshStream&) = delete;
        VirtualGeometryMeshStream& operator=(const VirtualGeometryMeshStream&) = delete;

        [[nodiscard]] bool Open(std::shared_ptr<RenderWorkBudget> budget,
                                const VirtualGeometryStreamDesc& desc, std::string& outError);
        [[nodiscard]] VirtualGeometryMeshState Pump();
        [[nodiscard]] VirtualGeometryMeshState GetState() const noexcept;
        [[nodiscard]] const VirtualGeometryPreparedMesh* GetReady(
            const CookedMeshSourceIdentity& source) const noexcept;
        [[nodiscard]] VirtualGeometryPageStatus GetLastStatus() const noexcept;
        [[nodiscard]] VirtualGeometryPageStreamStats GetPageStats() const noexcept;
        /** Nonblocking. Invalidate the output and cancel queued reads. Subsequent
         * Pump calls only drain completions until Stop closes this session. */
        void Cancel() noexcept;
        void Stop() noexcept;

    private:
        static constexpr uint32 RVX_MAX_IN_FLIGHT = 16;
        static constexpr uint32 RVX_BUSY_RETRIES = 8;

        [[nodiscard]] bool CurrentEpoch() const noexcept;
        [[nodiscard]] bool Scatter(const VirtualGeometryPageResult& result);
        [[nodiscard]] VirtualGeometryMeshState Fail(VirtualGeometryPageStatus status) noexcept;
        [[nodiscard]] VirtualGeometryMeshState Busy() noexcept;

        std::shared_ptr<RenderWorkBudget> m_budget;
        std::unique_ptr<VirtualGeometryPageStream> m_pages;
        RenderWorkLease m_lease;
        VirtualGeometryPreparedMesh m_output;
        std::array<VirtualGeometryPageTicket, RVX_MAX_IN_FLIGHT> m_tickets{};
        uint64 m_epoch = 0;
        uint64 m_outputBytes = 0;
        uint32 m_firstCluster = 0;
        uint32 m_leafCount = 0;
        uint32 m_triangleCount = 0;
        uint32 m_limit = 0;
        uint32 m_inFlight = 0;
        uint32 m_submitted = 0;
        uint32 m_received = 0;
        uint32 m_busy = 0;
        VirtualGeometryMeshState m_state = VirtualGeometryMeshState::Closed;
        VirtualGeometryPageStatus m_status = VirtualGeometryPageStatus::Closed;
    };
}
