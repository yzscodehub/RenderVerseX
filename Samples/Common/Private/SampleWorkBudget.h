#pragma once

#include "Render/RenderDiagnostics.h"

#include <array>
#include <ostream>

namespace RVX
{
    inline void WriteWorkBytes(std::ostream& stream, const RenderWorkBytes& bytes)
    {
        stream << "{\"io\":" << bytes.io
               << ",\"decoded\":" << bytes.decoded
               << ",\"queued\":" << bytes.queued
               << ",\"staging\":" << bytes.staging
               << ",\"resident\":" << bytes.resident
               << ",\"retiring\":" << bytes.retiring << '}';
    }

    /** Optional fields. Keep the existing unbudgeted report byte layout. */
    inline void WriteWorkBudget(std::ostream& stream, const char* name,
                                const RenderWorkBudgetDiagnostics& diagnostics)
    {
        if (!diagnostics.enabled)
            return;
        const auto& snapshot = diagnostics.accounting;
        const auto& limits = snapshot.limits;
        stream << "    \"" << name << "\": {\"schemaVersion\":1,\"enabled\":true"
               << ",\"limits\":{\"io\":" << limits.io
               << ",\"decoded\":" << limits.decoded
               << ",\"queued\":" << limits.queued
               << ",\"staging\":" << limits.staging
               << ",\"device\":" << limits.device << '}'
               << ",\"epoch\":" << snapshot.epoch
               << ",\"activeLeases\":" << snapshot.activeLeases
               << ",\"peakDevice\":" << snapshot.peakDevice << ",\"used\":";
        WriteWorkBytes(stream, snapshot.used);
        stream << ",\"peak\":";
        WriteWorkBytes(stream, snapshot.peak);
        stream << ",\"byClass\":{";
        constexpr std::array names{"geometry", "lighting", "shadow", "texture"};
        static_assert(names.size() == static_cast<size_t>(RenderWorkClass::Count));
        for (size_t i = 0; i < names.size(); ++i)
        {
            if (i)
                stream << ',';
            stream << '"' << names[i] << "\":";
            WriteWorkBytes(stream, snapshot.byClass[i]);
        }
        stream << "},\"estimatedDeviceUploads\":" << diagnostics.estimatedDeviceUploads
               << ",\"queriedDeviceUploads\":" << diagnostics.queriedDeviceUploads
               << ",\"deniedUploads\":" << diagnostics.deniedUploads
               << ",\"deferredUploads\":" << diagnostics.deferredUploads
               << ",\"poolRequirementBytes\":" << diagnostics.poolRequirementBytes
               << ",\"poolEstimatedBytes\":" << diagnostics.poolEstimatedBytes
               << ",\"poolRejections\":" << diagnostics.poolRejections
               << ",\"poolReserveSkips\":" << diagnostics.poolReserveSkips << "},\n";
    }
}
