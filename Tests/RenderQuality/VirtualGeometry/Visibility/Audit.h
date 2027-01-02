#pragma once

#include "Common/VirtualGeometryNative.h"
#include "Core/Hash/SHA256.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <locale>
#include <stdexcept>
#include <string>
#include <vector>

namespace RVX::Test::Visibility
{
    struct SurfaceData
    {
        std::vector<std::array<uint32, 2>> ids;
        std::vector<std::array<float, 4>> normalU, velocityV, gradients;
    };

    namespace AuditDetail
    {
        constexpr size_t Width = 2560, Height = 1440, Pixels = Width * Height;
        constexpr double TextureScale = 2048.0;
        constexpr std::array<const char*, 4> Metrics{"normal", "uvTexels", "gradientTexels", "velocityPixels"};
        constexpr std::array<double, 4> Limits{0.001, 0.25, 0.25, 0.02};
        constexpr std::array<const char*, 6> Names{"all", "interior", "boundary", "micro", "regular", "near"};

        template<typename T>
        std::string Digest(const std::vector<T>& values)
        {
            return Hash::FormatSHA256Digest(Hash::ComputeSHA256(values.data(), values.size() * sizeof(T)));
        }

        template<typename T>
        bool Finite(const T& values)
        {
            return std::all_of(values.begin(), values.end(), [](float v) { return std::isfinite(v); });
        }

        inline bool Complete(const SurfaceData& surface)
        {
            return surface.ids.size() == Pixels && surface.normalU.size() == Pixels &&
                   surface.velocityV.size() == Pixels && surface.gradients.size() == Pixels;
        }

        inline bool IsFinite(const SurfaceData& s, size_t i)
        {
            return Finite(s.normalU[i]) && Finite(s.velocityV[i]) && Finite(s.gradients[i]);
        }

        inline bool Clear(const SurfaceData& s, size_t i)
        {
            constexpr std::array<float, 4> zero{};
            return !s.ids[i][0] && !s.ids[i][1] && s.normalU[i] == zero &&
                   s.velocityV[i] == zero && s.gradients[i] == zero;
        }

        struct Distribution
        {
            std::vector<double> values;
            double sum = 0.0, peak = 0.0;
            size_t over = 0, worst = 0;

            void Add(double value, double limit, size_t pixel)
            {
                if (values.empty() || value > peak)
                {
                    worst = pixel;
                    peak = value;
                }
                values.push_back(value);
                sum += value;
                over += value > limit;
            }

            double Quantile(size_t percent)
            {
                const size_t rank = (values.size() * percent + 99) / 100 - 1;
                std::nth_element(values.begin(), values.begin() + rank, values.end());
                return values[rank];
            }

            void Write(std::ostream& out, const SurfaceData& reference, double limit)
            {
                out << "{\"limit\":" << limit << ",\"over\":" << over;
                if (!values.empty())
                {
                    const double p95 = Quantile(95), p99 = Quantile(99);
                    out << ",\"mean\":" << sum / static_cast<double>(values.size())
                        << ",\"p95\":" << p95 << ",\"p99\":" << p99 << ",\"max\":" << peak
                        << ",\"worst\":[" << worst % Width << ',' << worst / Width << ','
                        << reference.ids[worst][0] << ']';
                }
                out << '}';
            }
        };

        struct Group
        {
            size_t covered = 0;
            std::array<Distribution, 4> errors;

            void Add(const std::array<double, 4>& values, size_t pixel)
            {
                for (size_t i = 0; i < values.size(); ++i)
                    errors[i].Add(values[i], Limits[i], pixel);
            }

            void Write(std::ostream& out, const SurfaceData& reference)
            {
                out << "{\"covered\":" << covered << ",\"compared\":" << errors[0].values.size();
                for (size_t i = 0; i < errors.size(); ++i)
                {
                    out << ",\"" << Metrics[i] << "\":";
                    errors[i].Write(out, reference, Limits[i]);
                }
                out << '}';
            }
        };

        // Classify the original triangle, before viewport clipping. Near-plane
        // intersections have no comparable three-corner projected area.
        inline uint8 SizeClass(const VirtualGeometryNative::Workload& work, size_t triangle)
        {
            std::array<double, 3> x{}, y{};
            for (size_t j = 0; j < 3; ++j)
            {
                const auto& p = work.positions[work.original[3 * triangle + j]];
                const auto dot = [&](size_t offset) {
                    const auto& m = work.clipRows;
                    return double(p[0]) * m[offset] + double(p[1]) * m[offset+1] +
                           double(p[2]) * m[offset+2] + m[offset+3];
                };
                const double w = dot(12);
                if (w <= 1.e-5 || dot(8) <= 0.0)
                    return 5;
                x[j] = dot(0) / w * (Width / 2.0);
                y[j] = dot(4) / w * (Height / 2.0);
            }
            const double twiceArea = std::abs((x[1]-x[0])*(y[2]-y[0]) - (x[2]-x[0])*(y[1]-y[0]));
            return twiceArea < 2.0 ? 3 : 4;
        }

        inline bool Boundary(const SurfaceData& s, size_t i)
        {
            const auto key = s.ids[i][0];
            return i % Width == 0 || i % Width == Width-1 || i < Width || i >= Pixels-Width ||
                   s.ids[i-1][0] != key || s.ids[i+1][0] != key ||
                   s.ids[i-Width][0] != key || s.ids[i+Width][0] != key;
        }

        inline std::array<double, 4> Difference(const SurfaceData& a, const SurfaceData& b, size_t i)
        {
            const auto& n = a.normalU[i];
            const auto& m = b.normalU[i];
            const auto& v = a.velocityV[i];
            const auto& w = b.velocityV[i];
            const auto& g = a.gradients[i];
            const auto& h = b.gradients[i];
            const auto gradient = [&](size_t j) {
                return std::hypot(double(g[j])-h[j], double(g[j+1])-h[j+1]);
            };
            return {std::hypot(double(n[0])-m[0], double(n[1])-m[1], double(n[2])-m[2]),
                    TextureScale * std::hypot(double(n[3])-m[3], double(v[2])-w[2]),
                    TextureScale * (std::max)(gradient(0), gradient(2)),
                    std::hypot((double(v[0])-w[0])*1280.0, (double(v[1])-w[1])*720.0)};
        }
    }

    inline void Audit(const VirtualGeometryNative::Workload& work,
                      const SurfaceData& reference, const SurfaceData& resolved,
                      const std::vector<uint32>& ids, const std::vector<float>& originalDepth,
                      const std::vector<float>& visibleDepth, const std::filesystem::path& output)
    {
        using namespace AuditDetail;
        if (!Complete(reference) || !Complete(resolved) || ids.size() != Pixels ||
            originalDepth.size() != Pixels || visibleDepth.size() != Pixels ||
            work.original.empty() || work.surfaces.size() != work.positions.size() ||
            !VirtualGeometryNative::ValidSurfaceTriangles(work.original, work.surfaces) ||
            !Finite(work.clipRows) || !Finite(work.previousClipRows) ||
            !std::filesystem::is_directory(output) || !std::filesystem::is_empty(output))
            throw std::runtime_error("Incomplete visibility inputs or nonempty audit directory");

        const size_t triangles = work.original.size()/3;
        std::vector<uint8> classes(triangles);
        std::array<size_t, 6> unique{};
        std::array<Group, 6> groups;
        size_t invalidIds = 0, idDiff = 0, materialDiff = 0, coverageDiff = 0, depthDiff = 0;
        size_t nonfinite = 0, invalidDepth = 0, badBackground = 0, failed = 0, badStatus = 0;
        size_t wall = 0, rock = 0, moving = 0, active = 0, visible = 0;
        size_t samples = 0, normals = 0, gradients = 0, checkedQuads = 0, matchingQuads = 0;
        float minU = 0, maxU = 0, minV = 0, maxV = 0;
        double minX = 0, minY = 0, maxX = 0, maxY = 0;
        for (size_t i = 0; i < Pixels; ++i)
        {
            const auto key = reference.ids[i][0];
            const auto result = resolved.ids[i][0];
            const float z = originalDepth[i], d = visibleDepth[i];
            const bool finite = IsFinite(reference,i) && IsFinite(resolved,i) && std::isfinite(z) && std::isfinite(d);
            nonfinite += !finite;
            invalidDepth += !(z >= 0 && z <= 1 && d >= 0 && d <= 1);
            depthDiff += std::bit_cast<uint32>(z) != std::bit_cast<uint32>(d);
            idDiff += key != result || key != ids[i];
            invalidIds += key > triangles || result > triangles || ids[i] > triangles;
            coverageDiff += ((key != 0) != (z < 1)) || ((ids[i] != 0) != (d < 1)) ||
                            ((key != 0) != (ids[i] != 0)) || ((key != 0) != (result != 0));
            visible += ids[i] != 0;
            if (resolved.velocityV[i][3] < 0)
                ++failed;
            if (!key)
            {
                badBackground += !Clear(reference,i) || !Clear(resolved,i);
                continue;
            }
            ++groups[0].covered;
            if (key > triangles)
                continue;
            const size_t triangle = key - 1;
            const uint32 material = work.surfaces[work.original[3*triangle]].material;
            const bool materialOK = material && reference.ids[i][1] == material && resolved.ids[i][1] == material;
            materialDiff += !materialOK;
            wall += material == 11;
            rock += material == 12;
            auto& cls = classes[triangle];
            if (!cls)
            {
                cls = SizeClass(work,triangle);
                ++unique[cls];
            }
            const bool edge = Boundary(reference,i);
            Group& boundary = groups[edge ? 2 : 1];
            ++boundary.covered;
            ++groups[cls].covered;
            const auto& v = reference.velocityV[i];
            if (IsFinite(reference,i))
            {
                const auto& n = reference.normalU[i];
                const auto& g = reference.gradients[i];
                if (!samples++)
                {
                    minU = maxU = n[3];
                    minV = maxV = v[2];
                }
                minU = (std::min)(minU, n[3]);
                maxU = (std::max)(maxU, n[3]);
                minV = (std::min)(minV, v[2]);
                maxV = (std::max)(maxV, v[2]);
                normals += n[0]*n[0]+n[1]*n[1]+n[2]*n[2] > 0.25f;
                gradients += std::any_of(g.begin(), g.end(), [](float x) { return std::abs(x) > 1.e-8f; });
                if (!edge)
                {
                    // Cross-check fine derivatives without using the resolve's
                    // barycentric algorithm. Only use same-triangle neighbors.
                    const size_t x = i - i%2, y = i - ((i/Width)%2)*Width;
                    const auto matches = [&](size_t a, size_t b, size_t axis) {
                        const double u = double(reference.normalU[b][3])-reference.normalU[a][3];
                        const double w = double(reference.velocityV[b][2])-reference.velocityV[a][2];
                        return std::hypot(u-g[axis], w-g[axis+1])*TextureScale <= 0.02;
                    };
                    ++checkedQuads;
                    matchingQuads += matches(x,x+1,0) && matches(y,y+Width,2);
                }
            }
            if (std::isfinite(v[0]) && std::isfinite(v[1]))
            {
                if (!active)
                {
                    minX = maxX = v[0];
                    minY = maxY = v[1];
                }
                ++active;
                minX = (std::min)(minX,double(v[0]));
                minY = (std::min)(minY,double(v[1]));
                maxX = (std::max)(maxX,double(v[0]));
                maxY = (std::max)(maxY,double(v[1]));
                moving += v[0] != 0 || v[1] != 0;
            }
            const bool status = v[3] == 1 && resolved.velocityV[i][3] == 1;
            badStatus += !status;
            if (!finite || !status || !materialOK || key != result || key != ids[i])
                continue;
            const auto errors = Difference(reference,resolved,i);
            groups[0].Add(errors,i);
            boundary.Add(errors,i);
            groups[cls].Add(errors,i);
        }

        bool qualified = groups[0].covered > 0 && !invalidIds && !idDiff && !materialDiff && !coverageDiff &&
                         !depthDiff && !nonfinite && !invalidDepth && !badBackground && !failed && !badStatus;
        for (const auto& error : groups[0].errors)
            qualified = qualified && !error.over;
        std::ofstream out;
        out.exceptions(std::ios::failbit | std::ios::badbit);
        out.open(output/"audit.json", std::ios::binary);
        out.imbue(std::locale::classic());
        out << std::setprecision(17) << "{\"schema\":\"RVX.Visibility.Audit.v1\",\"qualified\":"
            << (qualified ? "true" : "false") << ",\"width\":" << Width << ",\"height\":" << Height
            << ",\"triangles\":" << triangles << ",\"covered\":" << groups[0].covered << ",\"visible\":" << visible
            << ",\"materials\":{\"11\":" << wall << ",\"12\":" << rock << '}'
            << ",\"referenceSignals\":{\"finite\":" << samples << ",\"normals\":" << normals
            << ",\"uRange\":" << double(maxU)-minU << ",\"vRange\":" << double(maxV)-minV
            << ",\"gradients\":" << gradients << ",\"interiorChecks\":" << checkedQuads
            << ",\"interiorMatches\":" << matchingQuads << '}'
            << ",\"motionPixels\":" << moving << ",\"motionMin\":[" << minX << ',' << minY
            << "],\"motionMax\":[" << maxX << ',' << maxY << ']'
            << ",\"uniqueTriangles\":{\"micro\":" << unique[3] << ",\"regular\":" << unique[4]
            << ",\"near\":" << unique[5] << '}'
            << ",\"failures\":{\"invalidIds\":" << invalidIds << ",\"idDiff\":" << idDiff
            << ",\"materialDiff\":" << materialDiff << ",\"coverageDiff\":" << coverageDiff
            << ",\"depthDiff\":" << depthDiff << ",\"nonfinite\":" << nonfinite
            << ",\"invalidDepth\":" << invalidDepth << ",\"badBackground\":" << badBackground
            << ",\"resolveFailed\":" << failed << ",\"badStatus\":" << badStatus << '}'
            << ",\"sha256\":{\"original\":" << '"' << Digest(work.original)
            << "\",\"sourceIds\":\"" << Digest(reference.ids) << "\",\"resolvedIds\":\"" << Digest(resolved.ids)
            << "\",\"visibility\":\"" << Digest(ids) << "\",\"originalDepth\":\"" << Digest(originalDepth)
            << "\",\"visibleDepth\":\"" << Digest(visibleDepth) << '"';
        const auto surfaces = [&out](const char* name, const SurfaceData& s) {
            out << ",\"" << name << "NormalU\":\"" << Digest(s.normalU)
                << "\",\"" << name << "VelocityV\":\"" << Digest(s.velocityV)
                << "\",\"" << name << "Gradients\":\"" << Digest(s.gradients) << '"';
        };
        surfaces("source",reference);
        surfaces("resolved",resolved);
        out << "},\"groups\":{";
        for (size_t i = 0; i < groups.size(); ++i)
        {
            if (i) out << ',';
            out << '"' << Names[i] << "\":";
            groups[i].Write(out,reference);
        }
        out << "}}\n";
        out.close();
    }
}
