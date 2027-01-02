#pragma once

#include "Admission.h"
#include "LivePlan.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <cstring>
#include <exception>
#include <utility>

namespace RVX::GorgeLab::Live
{
    // Owned by a single producer. No reference to an RHI resource or frame
    // survives the request. The source owns all persistent page state.
    class Worker
    {
        static constexpr uint32 FirstPage = 245;
        static constexpr uint32 PageCount = 38;
        static constexpr uint32 TriangleBytes = 3 * sizeof(uint32);
        static_assert(LeafCount == 1199 && LeafCount * Walk::LeafTriangles == IndexDetail::TriangleCount);
        static_assert(SourceVertices == IndexDetail::VertexCount && SourceLeafSize == Walk::LeafTriangles);
        static_assert(sizeof(Triangle) == 16);

        using Mask = std::bitset<LeafCount>;
        struct Candidate
        {
            Visible actor;
            Mask omitted;
            uint32 saved = 0;
        };

        // Build directly into the bounded output IB in leaf order. These maps
        // support the final in-place source-order permutation without pinning
        // every demanded page or retaining a second copy of the source mesh.
        struct Assembly
        {
            std::vector<std::array<uint32, LeafCount>> first;
            std::vector<uint32> locations;
            Mask required;
        };

        static void ValidateDirectory(const ISource& input)
        {
            IndexDetail::Require(input.boxes.size() == LeafCount && input.pages.size() == PageCount,
                                 "Unexpected live mesh directory size");
            uint32 next = 0;
            for (uint32 i = 0; i < PageCount; ++i)
            {
                const auto& page = input.pages[i];
                IndexDetail::Require(page.id == FirstPage + i && page.firstLeaf == next &&
                                     page.leafCount > 0 && page.leafCount <= 32 &&
                                     page.leafCount <= LeafCount - next &&
                                     page.bytes == page.leafCount * Walk::LeafTriangles * sizeof(Triangle),
                                     "Invalid live mesh page range");
                next += page.leafCount;
            }
            IndexDetail::Require(next == LeafCount, "Incomplete live mesh directory");
            for (const auto& box : input.boxes)
                for (size_t axis = 0; axis < 3; ++axis)
                    IndexDetail::Require(std::isfinite(box.low[axis]) && std::isfinite(box.high[axis]) &&
                                         box.low[axis] <= box.high[axis], "Invalid live leaf bounds");
        }

        static void ValidateMatrix(const Mat4& matrix)
        {
            for (int column = 0; column < 4; ++column)
                for (int row = 0; row < 4; ++row)
                    IndexDetail::Require(std::isfinite(matrix[column][row]), "Nonfinite live matrix");
        }

        static std::string Encode(const Mask& mask)
        {
            constexpr char digits[] = "0123456789abcdef";
            std::string text;
            text.reserve(2 * ((LeafCount + 7) / 8));
            for (uint32 base = 0; base < LeafCount; base += 8)
            {
                uint32 byte = 0;
                for (uint32 bit = 0; bit < 8 && base + bit < LeafCount; ++bit)
                    if (mask[base + bit])
                        byte |= 1u << bit;
                text.push_back(digits[byte >> 4]);
                text.push_back(digits[byte & 15u]);
            }
            return text;
        }

        static IndexDetail::Box LocalBox(const Bounds& bounds)
        {
            IndexDetail::Box box;
            box.low = bounds.low;
            box.high = bounds.high;
            return box;
        }

        static Assembly Plan(const ISource& input, const Request& request, Result& result)
        {
            ValidateMatrix(request.projection);
            Mat4 widened = request.projection;
            for (int column = 0; column < 4; ++column)
                for (int row = 0; row < 2; ++row)
                    widened[column][row] /= 1.10f;

            std::bitset<IndexDetail::NodeCount> seen;
            std::vector<Candidate> choices;
            for (const auto& actor : request.visible)
            {
                const auto& ids = IndexDetail::NodeIds;
                const auto found = std::find(ids.begin(), ids.end(), actor.node);
                IndexDetail::Require(found != ids.end(), "Unexpected live mesh instance");
                const auto slot = static_cast<size_t>(found - ids.begin());
                IndexDetail::Require(!seen[slot], "Duplicate live mesh instance");
                seen.set(slot);
                ValidateMatrix(actor.world);
                IndexDetail::Require(actor.world[0][3] == 0.f && actor.world[1][3] == 0.f &&
                                     actor.world[2][3] == 0.f && actor.world[3][3] == 1.f,
                                     "Non-affine live mesh instance");
                const Cluster::ClipPlanes planes(widened, actor.world);
                Mask omitted;
                for (uint32 leaf = 0; leaf < LeafCount; ++leaf)
                    if (planes.Excludes(LocalBox(input.boxes[leaf])))
                        omitted.set(leaf);
                if (omitted.all())
                    omitted.reset(0);
                if (omitted.any())
                    choices.push_back({actor, omitted, static_cast<uint32>(omitted.count())});
            }
            std::sort(choices.begin(), choices.end(), [](const Candidate& a, const Candidate& b)
            {
                return a.saved != b.saved ? a.saved > b.saved : a.actor.node < b.actor.node;
            });

            if (input.pageBudget != PageCount)
            {
                // First apply the same upload cap as the ordinary arm.
                // The optional policy only removes complete instance ranges.
                uint32 available = Walk::Capacity;
                std::vector<Option> candidates;
                for (const auto& choice : choices)
                {
                    const uint32 bytes = (LeafCount-choice.saved)*Walk::LeafTriangles*TriangleBytes;
                    if (bytes > available)
                        break;
                    available -= bytes;
                    uint64 demand = 0;
                    for (const auto& page : input.pages)
                    {
                        for (uint32 leaf = page.firstLeaf; leaf < page.firstLeaf + page.leafCount; ++leaf)
                        {
                            if (!choice.omitted[leaf])
                            {
                                demand |= uint64{1} << (page.id - FirstPage);
                                break;
                            }
                        }
                    }
                    candidates.push_back({choice.actor.node, choice.saved, demand});
                }
                const auto selected = ChooseRanges(candidates,input.pageBudget);
                size_t kept = 0;
                for (size_t i=0; i<candidates.size(); ++i)
                {
                    if (selected & (1u << i))
                    {
                        if (kept != i)
                            choices[kept] = std::move(choices[i]);
                        ++kept;
                    }
                }
                choices.resize(kept);
            }
            Assembly assembly;
            uint32 total = 0;
            for (const auto& choice : choices)
            {
                const uint32 count = (LeafCount - choice.saved) * Walk::LeafTriangles * 3u;
                if (total + count > Walk::Capacity / sizeof(uint32))
                    break; // Remaining candidates cost at least this much.
                auto& cut = result.payload.cuts.emplace_back();
                cut.node = choice.actor.node;
                cut.first = total;
                cut.count = count;
                for (int row = 0; row < 3; ++row)
                    for (int column = 0; column < 4; ++column)
                        cut.transform[4 * row + column] = choice.actor.world[column][row];
                cut.omitted.reserve(choice.saved);
                auto& offsets = assembly.first.emplace_back();
                offsets.fill(NoPage);
                for (uint32 leaf = 0; leaf < LeafCount; ++leaf)
                {
                    if (choice.omitted[leaf])
                        cut.omitted.push_back(LocalBox(input.boxes[leaf]));
                    else
                    {
                        offsets[leaf] = total / 3u;
                        total += Walk::LeafTriangles * 3u;
                    }
                }
                assembly.required |= ~choice.omitted;
                result.omissions.push_back(Encode(choice.omitted));
            }
            result.payload.buffer.resize(total * sizeof(uint32));
            if (total)
                assembly.locations.assign(IndexDetail::TriangleCount, NoPage);
            return assembly;
        }

        static bool Consume(const Page& page, const std::vector<Triangle>& triangles,
                            Assembly& assembly, Walk::Payload& payload)
        {
            const uint32 count = page.leafCount * Walk::LeafTriangles;
            if (triangles.size() != count)
                return false;
            for (uint32 i = 0; i < count; ++i)
            {
                const auto& t = triangles[i];
                if (t.ordinal >= IndexDetail::TriangleCount || assembly.locations[t.ordinal] != NoPage ||
                    t.indices[0] >= IndexDetail::VertexCount || t.indices[1] >= IndexDetail::VertexCount ||
                    t.indices[2] >= IndexDetail::VertexCount)
                {
                    // Do not let a corrupt prefix contaminate later page checks.
                    for (uint32 j = 0; j < i; ++j)
                        assembly.locations[triangles[j].ordinal] = NoPage;
                    return false;
                }
                assembly.locations[t.ordinal] = page.firstLeaf * Walk::LeafTriangles + i;
            }
            for (uint32 j = 0; j < page.leafCount; ++j)
            {
                const uint32 leaf = page.firstLeaf + j;
                for (const auto& offsets : assembly.first)
                {
                    if (offsets[leaf] == NoPage)
                        continue;
                    auto* dst = payload.buffer.data() + offsets[leaf] * TriangleBytes;
                    for (uint32 k = 0; k < Walk::LeafTriangles; ++k)
                        std::memcpy(dst + k * TriangleBytes, triangles[j * Walk::LeafTriangles + k].indices.data(),
                                    TriangleBytes);
                }
            }
            return true;
        }

        static void RestoreOrder(const Assembly& assembly, Walk::Payload& payload)
        {
            std::vector<uint32> order;
            for (size_t i = 0; i < payload.cuts.size(); ++i)
            {
                const auto& cut = payload.cuts[i];
                const auto& offsets = assembly.first[i];
                const uint32 length = cut.count / 3u;
                order.clear();
                order.reserve(length);
                // Walking mesh-local ordinals ascending gives the source order.
                for (const uint32 location : assembly.locations)
                {
                    if (location == NoPage)
                        continue;
                    const uint32 offset = offsets[location / Walk::LeafTriangles];
                    if (offset != NoPage)
                        order.push_back(offset - cut.first / 3u + location % Walk::LeafTriangles);
                }
                IndexDetail::Require(order.size() == length, "Incomplete live source triangle coverage");
                auto* base = payload.buffer.data() + cut.first * sizeof(uint32);
                for (uint32 start = 0; start < length; ++start)
                {
                    if (order[start] == start)
                        continue;
                    std::array<uint8, TriangleBytes> saved;
                    std::memcpy(saved.data(), base + start * TriangleBytes, TriangleBytes);
                    uint32 dst = start;
                    while (order[dst] != start)
                    {
                        const uint32 src = order[dst];
                        std::memcpy(base + dst * TriangleBytes, base + src * TriangleBytes, TriangleBytes);
                        order[dst] = dst;
                        dst = src;
                    }
                    std::memcpy(base + dst * TriangleBytes, saved.data(), TriangleBytes);
                    order[dst] = dst;
                }
            }
        }

    public:
        [[nodiscard]] Result Run(ISource& input, const Request& request) const
        {
            ValidateDirectory(input);
            Result result;
            result.payload.page = request.generation;
            auto assembly = Plan(input, request, result);
            std::bitset<PageCount> failed;
            // Classify before changing LRU order. Consume all the hits before
            // the first miss can evict a page needed by this transaction.
            for (const auto& page : input.pages)
            {
                bool needed = false;
                for (uint32 j = 0; j < page.leafCount; ++j)
                {
                    if (assembly.required[page.firstLeaf + j])
                    {
                        needed = true;
                        break;
                    }
                }
                if (!needed)
                    continue;
                result.demand.push_back(page.id);
                switch (input.GetResidency(page.id))
                {
                case PageState::Resident:
                    result.hits.push_back(page.id);
                    break;
                case PageState::Missing:
                    result.reads.push_back(page.id);
                    result.readBytes += page.bytes;
                    break;
                case PageState::Quarantined:
                case PageState::Invalid:
                    failed.set(page.id - FirstPage);
                    break;
                }
            }
            std::vector<Triangle> scratch;
            const auto consume = [&](uint32 id)
            {
                const auto& page = input.pages[id - FirstPage];
                scratch.clear();
                try
                {
                    if (input.Acquire(id, scratch) && Consume(page, scratch, assembly, result.payload))
                        return;
                }
                catch (const std::exception&)
                {
                    // The current batch must fail, but only the source may
                    // quarantine a page. Temporary failures remain retryable.
                }
                failed.set(id - FirstPage);
            };
            for (const auto id : result.hits)
                consume(id);
            for (const auto id : result.reads)
                consume(id);
            result.cacheBytes = input.ResidentBytes();
            IndexDetail::Require(result.cacheBytes <= CpuSlots * 65536u, "Live page cache exceeded its budget");
            for (const uint32 id : result.demand)
                if (failed[id - FirstPage])
                    result.failed.push_back(id);
            if (!result.failed.empty())
            {
                result.payload = {};
                result.payload.page = request.generation;
                result.omissions.clear();
                return result;
            }
            RestoreOrder(assembly, result.payload);
            result.payload.digest = IndexDetail::Digest(result.payload.buffer);
            return result;
        }

    };
}
