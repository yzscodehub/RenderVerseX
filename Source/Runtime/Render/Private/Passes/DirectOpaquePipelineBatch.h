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
            // A single route has only a handful of variants. Keep each binding
            // intact, including the layout and shader generation it retained.
            for (const auto& entry : m_entries)
            {
                if (Key(entry.GetRequest()) == Key(request))
                    return entry;
            }
            auto prepared = m_prepare(request);
            if (!prepared.IsReady() || !m_retain(prepared))
                return {};
            m_entries.push_back(prepared);
            return prepared;
        }

    private:
        static auto Key(const OpaqueRasterPipelineRequest& request) noexcept
        {
            // Adding a selection input must force a review of the batch key.
            const auto& [family, surface, route, variant, cull, format,
                         reversed, skinned, table] = request;
            return std::tie(family, surface, route, variant, cull, format,
                            reversed, skinned, table);
        }

        Prepare m_prepare;
        Retain m_retain;
        std::vector<OpaqueRasterPreparedSubmission> m_entries;
    };
}
