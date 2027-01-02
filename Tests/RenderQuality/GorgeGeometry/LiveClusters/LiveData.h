#pragma once

#include "Core/Types.h"

#include <array>
#include <memory>
#include <vector>

namespace RVX::GorgeLab::Live
{
    constexpr uint32 SourceVertices = 80238;
    constexpr uint32 SourceTriangles = 153472;
    constexpr uint32 SourceLeafSize = 128;
    constexpr uint32 LeafCount = SourceTriangles / SourceLeafSize;
    constexpr uint32 CpuSlots = 12;
    constexpr uint32 NoPage = 0xffffffffu;

    // Keep ResourceRuntime types out of the renderer. A single asynchronous
    // consumer owns residency queries and acquisitions for a source session.
    enum class PageState : uint8 { Missing, Resident, Quarantined, Invalid };

    struct Triangle
    {
        uint32 ordinal = 0;
        std::array<uint32,3> indices{};
    };

    struct Page
    {
        uint32 id = NoPage;
        uint32 firstLeaf = 0;
        uint32 leafCount = 0;
        uint32 bytes = 0;
    };

    struct Bounds
    {
        std::array<float,3> low{};
        std::array<float,3> high{};
    };

    struct ISource
    {
        uint32 pageBudget = 38;
        std::vector<Bounds> boxes;
        std::vector<Page> pages;
        virtual ~ISource() = default;
        [[nodiscard]] virtual PageState GetResidency(uint32 pageId) const = 0;
        [[nodiscard]] virtual uint64 ResidentBytes() const = 0;
        [[nodiscard]] virtual bool Acquire(uint32 pageId, std::vector<Triangle>& out) = 0;
        virtual void Close() noexcept = 0;
    };

    // Published before adopted. Replacements, if any, are made by the frame
    // owner between frames. The outstanding job captures its own strong ref.
    inline std::shared_ptr<ISource> source;
    inline constexpr char SourceSha[] = "d26acb330b34e52aa8b5205dedfbf959070e4f9ee52333cacafc53d0323b93c6";
    inline constexpr char DirectorySha[] = "dec27ee059b4b06a2b2345b235b745c97cf4839555a73cdf190adb3800389a06";
}
