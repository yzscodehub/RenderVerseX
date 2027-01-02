#pragma once

#include "Render/Submission/OpaqueRasterSubmission.h"

#include <tuple>
#include <utility>
#include <vector>

namespace RVX
{
    /** One opaque planning call, with a fixed pipeline owner and graph submission. */
    template<class Prepare, class Retain>
    class DirectOpaquePipelineBatch final
    {
    public:
        DirectOpaquePipelineBatch(Prepare prepare, Retain retain)
            : m_prepare(std::move(prepare)), m_retain(std::move(retain))
        {
        }

        [[nodiscard]] OpaqueRasterPreparedSubmission Resolve(
            const OpaqueRasterPipelineRequest& request)
        {
            OpaqueRasterPreparedSubmission result;
            static_cast<void>(ResolveInto(request, result));
            return result;
        }

        [[nodiscard]] bool ResolveInto(const OpaqueRasterPipelineRequest& request,
                                       OpaqueRasterPreparedSubmission& destination)
        {
            // A retained draw may already own space for these set layouts.
            // Copy the complete current binding into that space. Reuse neither
            // the previous graph's retain decision nor its pipeline identity.
            for (const auto& entry : m_entries)
            {
                if (Key(entry.GetRequest()) == Key(request))
                {
                    destination = entry;
                    return true;
                }
            }
            auto prepared = m_prepare(request);
            if (!prepared.IsReady() || !m_retain(prepared))
            {
                destination = {};
                return false;
            }
            m_entries.push_back(prepared);
            destination = std::move(prepared);
            return true;
        }

    private:
        static auto Key(const OpaqueRasterPipelineRequest& request) noexcept
        {
            // Adding a selection input must force a review of the batch key.
            const auto& [family, surface, route, variant, cull, format,
                         reversed, skinned, table, transport] = request;
            return std::tie(family, surface, route, variant, cull, format,
                            reversed, skinned, table, transport);
        }

        Prepare m_prepare;
        Retain m_retain;
        std::vector<OpaqueRasterPreparedSubmission> m_entries;
    };
}
