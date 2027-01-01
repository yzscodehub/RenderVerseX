#pragma once

#include "ResolveShader.h"

#include <string>
#include <string_view>

namespace RVX::Test::Visibility
{
    // The caller supplies only the corrected visibility pixel program.
    // Keep the archived shader, including its exhaustive fallback, byte-exact.
    inline bool TryInsertFastFit(std::string& shader)
    {
        constexpr std::string_view dx =
            "#define RVX_VB_Y_SIGN -1.0\n#define RVX_VB_SNAP 0\n#define RVX_VB_CORRECT 1\n";
        constexpr std::string_view vk =
            "#define RVX_VB_Y_SIGN 1.0\n#define RVX_VB_SNAP 0\n#define RVX_VB_CORRECT 1\n";
        constexpr std::string_view function =
            "uint FitAxis(float3 q, float2 basis, float2 dx, float2 dy, float2 axis)";
        constexpr std::string_view context = R"(            if (!isfinite(error)) return 27u;
            if (error < 1.e-6) return 0u;
            float best = error;)";
        constexpr std::string_view anchor = "            float best = error;";
        const std::string_view input(shader);
        const auto start = input.find(function);
        const auto offset = input.find(anchor);
        if ((!input.starts_with(dx) && !input.starts_with(vk)) ||
            input.substr(input.starts_with(dx) ? dx.size() : vk.size()) != RVX_SOURCE ||
            start == std::string_view::npos || input.find("uint FitAxis(") != start ||
            input.rfind("uint FitAxis(") != start || offset == std::string_view::npos ||
            input.rfind(anchor) != offset || input.find(context, start) != offset - (context.size() - anchor.size()) ||
            input.find("[loop] for (uint trial=1u; trial<27u; ++trial)", offset) == std::string_view::npos)
            return false;

        // Treat the original float residual, basis, gradients and scales as
        // fixed inputs. Two distinct integer triples either differ by a common
        // shift (center separation >= 1), or their two edge differences differ
        // by a nonzero integer vector. In the latter case gradient separation
        // is >= sigma_min(D) >= |det D| / ||D||_F, where D has rows gx, gy.
        // With row L1 <= 1.01 this is > .69 |det D| in real arithmetic.
        //
        // The guards leave slack for ordinary binary32 evaluation: each
        // adjustment uses coefficients 0,+/-1,+/-2; with these input bounds
        // allow 1e-5 absolute error per scaled residual component and 1e-6
        // on the determinant. For |det| >= .001 and norm < |det|/8, even
        // two such perturbations leave every other norm > twice this norm
        // with squared gap > 1e-10. Stay inside the .0025 acceptance cap.
        // This does not guarantee identical compiler reassociation of the
        // upstream residual. Full packed-buffer comparisons remain necessary.
        constexpr std::string_view insertion = R"(
            {
                const float2 gx = dx * scale.y;
                const float2 gy = dy * scale.z;
                const float det = gx.x * gy.y - gx.y * gy.x;
                [branch] if (isfinite(det) && abs(det) >= .001 && error <= 64.0 &&
                    all(abs(basis) <= 2.0) && all(abs(dx) <= 4096.0) && all(abs(dy) <= 4096.0) &&
                    abs(gx.x) + abs(gx.y) <= 1.01 && abs(gy.x) + abs(gy.y) <= 1.01)
                {
                    const float limit = min(.0024, (det * det) * (1.0 / 64.0));
                    if (error < limit) return 0u;

                    // Invert only to propose an offset, never to accept it.
                    const float2 edgeChange = float2(gx.y * original.z - gy.y * original.y,
                                                     gy.x * original.y - gx.x * original.z) / det;
                    const float baseChange = -residual.x - dot(basis, edgeChange);
                    const float3 change = round(float3(baseChange, baseChange + edgeChange));
                    if (all(abs(change) <= 1.0))
                    {
                        const float2 e = change.yz-change.xx;
                        const float3 adjustment = float3(change.x+dot(basis,e),dot(dx,e),dot(dy,e));
                        const float3 difference = (residual+adjustment)*scale;
                        const float cost = dot(difference,difference);
                        if (isfinite(cost) && cost < limit)
                        {
                            const float3 trits = 1.5 * abs(change) - 0.5 * change;
                            return uint(dot(trits, float3(1,3,9)));
                        }
                    }
                }
            }
)";
        shader.insert(offset, insertion);
        return true;
    }
}
