#pragma once

#include "GorgeRocks.h"
#include "GorgeSupportData.h"

#include "Render/Renderer/RenderScene.h"
#include "Render/Visibility/RenderVisibility.h"
#include "Resources/RenderResourceRegistry.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <string_view>

namespace RVX::GorgeLab
{
    // This test uses the original 211 position stream only. Half-spaces use
    // unnormalized integer support directions, including negative components.
    using Plane = std::array<double, 4>;

    inline double Support(const Plane& plane, double sign = 1.0)
    {
        std::array<int, 3> axes{0, 1, 2};
        std::sort(axes.begin(), axes.end(), [&](int a, int b) {
            return std::abs(plane[a]) > std::abs(plane[b]);
        });
        constexpr int steps[] = {9, 3, 1};
        int index = 13;
        double value = 0;
        for (int k = 0; k != 3; ++k)
        {
            const int axis = axes[k];
            const double next = k == 2 ? 0 : std::abs(plane[axes[k + 1]]);
            index += sign * plane[axis] < 0 ? -steps[axis] : steps[axis];
            // n = (a-b)u + (b-c)(u+v) + c(u+v+w), a >= b >= c >= 0.
            value += (std::abs(plane[axis]) - next) * kRockSupport[index];
        }
        return value;
    }

    inline bool Outside(const RenderViewSnapshot& view, const Mat4& world,
                        double& worst, double& tolerance)
    {
        if (view.viewportWidth != 2560 || view.viewportHeight != 1440 ||
            view.identity.role != ViewRole::Main || view.identity.subViewIndex != 0 ||
            !view.identity.IsValid() || !(view.nearPlane > 0 && view.farPlane > view.nearPlane))
            return false;

        // Expand by one pixel on each side to cover every subpixel jitter
        // phase when the unjittered static draw preparation is reused.
        const auto& vp = view.viewProjectionMatrix;
        constexpr double guard[] = {1.0 + 2.0 / 2560, 1.0 + 2.0 / 1440};
        Plane p[6]{};
        for (int i = 0; i < 4; ++i)
        {
            for (int j = 0; j < 4; ++j)
            {
                const double w = world[i][j], h = vp[j][3];
                for (int a = 0; a < 2; ++a)
                {
                    p[2*a][i] += w * (guard[a]*h + vp[j][a]);
                    p[2*a+1][i] += w * (guard[a]*h - vp[j][a]);
                }
                p[4][i] += w * vp[j][2];
                p[5][i] += w * (h - vp[j][2]);
            }
        }
        for (const auto& plane : p)
        {
            for (double v : plane)
                if (!std::isfinite(v)) return false;
            if (std::abs(plane[0]) + std::abs(plane[1]) + std::abs(plane[2]) <= 1e-12)
                return false;
        }
        const auto margin = [](double x, double y) {
            return 1e-4 * (1 + std::abs(x) + std::abs(y));
        };
        const double negativeNear = Support(p[4], -1);
        if (!(p[4][3] - negativeNear > margin(p[4][3], negativeNear)))
            return false;
        for (const auto& plane : p)
        {
            const double ub = Support(plane);
            const double separation = ub + plane[3];
            const double error = margin(ub, plane[3]);
            if (separation < -error)
            {
                worst = separation;
                tolerance = error;
                return true;
            }
        }
        return false;
    }

    struct CullingProof
    {
        uint64 sequence = 0;
        uint64 evaluated = 0;
        uint64 costNs = 0;
        uint32 before = 0;
        uint32 after = 0;
        uint32 tested = 0;
        uint32 rejected = 0;
        double upper = 0;
        double tolerance = 0;
    };

    // Render-owner state in the single-view isolated sample. Never clear a
    // coarse candidate. The light-view projection and RT retain their inputs.
    inline CullingProof lastEvaluation;
    inline std::array<CullingProof, 4096> cullingHistory{};
    inline size_t cullingCount = 0;

    inline bool Enabled()
    {
        static const bool enabled = [] {
            char text[16]{};
            size_t size = 0;
            Check(getenv_s(&size, text, sizeof(text), "RVX_N1_BOUNDS") == 0 && size,
                  "Missing object-bound trial mode");
            const std::string_view name(text);
            Check(name == "base" || name == "dop", "Unknown object-bound trial");
            return name == "dop";
        }();
        return enabled;
    }

    template <typename Input, typename Visibility>
    void Refine(const Input& input, Visibility& visibility)
    {
        if (!adopted.load())
            return;
        auto& indices = visibility.cpuVisibleObjectIndices;
        auto& row = lastEvaluation;
        row = {};
        row.evaluated = input.scene.GetAcceptedHeader().sequence;
        row.before = static_cast<uint32>(indices.size());
        if (Enabled() && input.resources && visibility.structurallyValid)
        {
            const auto started = std::chrono::steady_clock::now();
            const auto& view = input.scene.GetView();
            std::erase_if(indices, [&](uint32 index) {
                if (index >= input.scene.GetObjectCount() || index >= visibility.cpuVisibleObjectMask.size())
                    return false;
                const RenderObject& obj = input.scene.GetObject(index);
                if (input.resources->GetExactAssetId(obj.mesh).value != sources.wallAsset ||
                    !obj.meshContentRevision || obj.meshContentRevision != input.resources->GetContentRevision(obj.mesh) ||
                    obj.HasSkinningData() || !IsFiniteRenderVisibilityBounds(obj.bounds) ||
                    input.resources->GetExactAssetId(obj.material).value != 12354976036794099013ULL)
                    return false;
                const Rock rock = sources.Find(sources.wallAsset, obj.entityId);
                Check(rock.node >= 66 && rock.node <= 89 && rock.index == 211, "Unbound support table");
                const uint32 bit = 1U << (rock.node - 66);
                row.tested |= bit;
                if (!Outside(view, obj.worldMatrix, row.upper, row.tolerance))
                    return false;
                row.rejected |= bit;
                visibility.cpuVisibleObjectMask[index] = 0;
                return true;
            });
            visibility.diagnostics.cpuVisibleObjectCount = static_cast<uint32>(indices.size());
            row.costNs = static_cast<uint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - started).count());
        }
        row.after = static_cast<uint32>(indices.size());
    }

    inline void Prepared(uint64 sequence)
    {
        if (lastEvaluation.evaluated)
        {
            Check(cullingCount < cullingHistory.size(), "Culling trace capacity exceeded");
            auto& row = cullingHistory[cullingCount++];
            row = lastEvaluation;
            row.sequence = sequence;
        }
    }

    inline void FlushBounds()
    {
        wchar_t base[4096]{};
        size_t length = 0;
        Check(_wgetenv_s(&length, base, std::size(base), L"RVX_N0_OUTPUT") == 0 && length && cullingCount,
              "Missing object-bound observations");
        const auto path = std::filesystem::path(base).parent_path() / "bounds.csv";
        Check(!std::filesystem::exists(path), "Preserve earlier culling trace");
        std::ofstream out;
        out.exceptions(std::ios::badbit | std::ios::failbit);
        out.imbue(std::locale::classic());
        out.open(path, std::ios::binary);
        out << std::setprecision(17);
        out << "sequence,evaluated,costNs,before,after,tested,rejected,upper,tolerance\n";
        for (size_t i = 0; i < cullingCount; ++i)
        {
            const auto& q = cullingHistory[i];
            out << q.sequence << ',' << q.evaluated << ',' << q.costNs << ',' << q.before << ',' << q.after
                << ',' << q.tested << ',' << q.rejected << ',' << q.upper << ',' << q.tolerance << '\n';
        }
        out.close();
    }
}
