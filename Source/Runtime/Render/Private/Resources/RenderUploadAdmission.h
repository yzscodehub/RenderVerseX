#pragma once

#include "RenderContracts/RenderWorkBudget.h"
#include "RenderContracts/ResourceUploadRequest.h"

#include <memory>

namespace RVX
{
    /** Render-thread reservation prepared for exactly one retained upload request. */
    struct RenderUploadAdmission
    {
        RenderUploadAdmission() = default;
        RenderUploadAdmission(const ResourceUploadRequest& request, RenderBudgetResult outcome) noexcept
            : result(outcome), sequence(request.GetSequence()), handle(request.GetHandle()),
              sourceRevision(request.GetSourceRevision()), requestIdentity(&request)
        {
        }

        [[nodiscard]] uint64 GetStagingBytes() const noexcept { return stagingBytes; }
        [[nodiscard]] uint64 GetDeviceBytes() const noexcept { return deviceBytes; }
        [[nodiscard]] bool IsDeviceSizeEstimated() const noexcept { return estimatedDeviceBytes; }
        [[nodiscard]] bool Matches(const ResourceUploadRequest& request) const noexcept
        {
            return requestIdentity == &request && sequence == request.GetSequence() &&
                   handle == request.GetHandle() && sourceRevision == request.GetSourceRevision();
        }

        RenderBudgetResult result = RenderBudgetResult::Accepted;

    private:
        friend class RenderUploadProcessor;
        RenderWorkLease staging;
        std::shared_ptr<RenderWorkLease> device;
        uint64 sequence = 0;
        RenderResourceHandle handle{};
        uint64 sourceRevision = 0;
        // Equality witnesses for the synchronous peek-to-consume handoff.
        // Neither pointer owns or dereferences the corresponding object.
        const ResourceUploadRequest* requestIdentity = nullptr;
        const RenderWorkBudget* budgetIdentity = nullptr;
        uint64 stagingBytes = 0;
        uint64 deviceBytes = 0;
        bool estimatedDeviceBytes = false;
    };
}
