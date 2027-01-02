#include "Bvh.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <random>
#include <stdexcept>

namespace RVX::Reference
{
    namespace
    {
        constexpr uint32 MaxDepth = 48;
        constexpr int BinCount = 12;
        constexpr float FloatMax = std::numeric_limits<float>::max();

        bool Finite(const Vec3& value)
        {
            return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
        }

        struct Bounds
        {
            Vec3 lower{FloatMax};
            Vec3 upper{-FloatMax};

            void Include(const Bounds& other)
            {
                lower = glm::min(lower, other.lower);
                upper = glm::max(upper, other.upper);
            }

            double HalfArea() const
            {
                const auto d = glm::dvec3(upper) - glm::dvec3(lower);
                return d.x * d.y + d.x * d.z + d.y * d.z;
            }
        };

        struct Entry
        {
            Bounds bounds;
            Vec3 center;
            uint32 index;
        };

        struct Bin
        {
            Bounds bounds;
            uint32 count = 0;

            void Include(const Bin& other)
            {
                bounds.Include(other.bounds);
                count += other.count;
            }

            double Cost() const { return count ? count * bounds.HalfArea() : 0.0; }
        };

        int BinIndex(float center, float start, double scale)
        {
            return std::clamp(static_cast<int>((double(center) - start) * scale), 0, BinCount - 1);
        }
    }

    Bvh::Bvh(const std::vector<Triangle>& triangles)
    {
        if (triangles.size() > std::numeric_limits<uint32>::max() / 2)
            throw std::length_error("BVH exceeds 32-bit node indexing");

        std::vector<Entry> entries;
        entries.reserve(triangles.size());
        for (uint32 i = 0; i < triangles.size(); ++i)
        {
            const auto& vertices = triangles[i].v;
            const Vec3 a = vertices[0].position, b = vertices[1].position, c = vertices[2].position;
            if (!Finite(a) || !Finite(b) || !Finite(c))
                continue;
            const auto normal = glm::cross(glm::dvec3(b) - glm::dvec3(a), glm::dvec3(c) - glm::dvec3(a));
            if (normal == glm::dvec3(0.0))
                continue;
            const Bounds box{glm::min(a, glm::min(b, c)), glm::max(a, glm::max(b, c))};
            entries.push_back({box, box.lower * 0.5f + box.upper * 0.5f, i});
        }
        if (entries.empty())
            return;

        m_nodes.reserve(entries.size());
        m_nodes.emplace_back();
        const auto build = [&](auto& self, uint32 node, uint32 first, uint32 count, uint32 depth) -> void
        {
            const auto begin = entries.begin() + first;
            const auto end = begin + count;
            Bounds box, centers;
            for (auto it = begin; it != end; ++it)
            {
                box.Include(it->bounds);
                centers.Include({it->center, it->center});
            }
            m_nodes[node] = {box.lower, first, box.upper, count};
            if (count <= 4 || depth == MaxDepth)
                return;

            // Charge one parent traversal, then compare the two child surface costs.
            double best = (count - 1) * box.HalfArea();
            int axis = -1, split = 0;
            double bestScale = 0;
            for (int k = 0; k < 3; ++k)
            {
                const double width = double(centers.upper[k]) - centers.lower[k];
                if (width <= 0)
                    continue;
                const double scale = BinCount / width;
                std::array<Bin, BinCount> bins{};
                for (auto it = begin; it != end; ++it)
                {
                    Bin& bin = bins[BinIndex(it->center[k], centers.lower[k], scale)];
                    bin.bounds.Include(it->bounds);
                    ++bin.count;
                }
                std::array<double, BinCount> suffix{};
                Bin right, left;
                for (int i = BinCount - 1; i > 0; --i)
                {
                    right.Include(bins[i]);
                    suffix[i] = right.Cost();
                }
                for (int i = 0; i < BinCount - 1; ++i)
                {
                    left.Include(bins[i]);
                    const double cost = left.Cost() + suffix[i + 1];
                    if (cost < best)
                    {
                        best = cost;
                        axis = k;
                        split = i;
                        bestScale = scale;
                    }
                }
            }
            if (axis < 0)
                return;
            const auto middle = std::partition(begin, end, [&](const Entry& entry)
            {
                return BinIndex(entry.center[axis], centers.lower[axis], bestScale) <= split;
            });
            const auto leftCount = static_cast<uint32>(middle - begin);
            if (leftCount == 0 || leftCount == count)
                return;
            const auto child = static_cast<uint32>(m_nodes.size());
            m_nodes[node].first = child;
            m_nodes[node].count = 0;
            m_nodes.resize(child + 2);
            self(self, child, first, leftCount, depth + 1);
            self(self, child + 1, first + leftCount, count - leftCount, depth + 1);
        };
        build(build, 0, 0, static_cast<uint32>(entries.size()), 0);

        // Keep the original vertices (not reconstructed edges) identical at shared seams.
        m_primitives.reserve(entries.size());
        for (const Entry& entry : entries)
        {
            const auto& v = triangles[entry.index].v;
            m_primitives.push_back({v[0].position, v[1].position, v[2].position, entry.index});
        }
    }

    bool Bvh::Intersect(const Ray& ray, Hit& hit) const noexcept
    {
        hit = Hit{};
        if (m_nodes.empty() || !Finite(ray.origin) || !Finite(ray.direction) ||
            !std::isfinite(ray.tMin) || !(ray.tMin <= ray.tMax) || ray.direction == Vec3(0.0f))
            return false;

        const glm::dvec3 origin(ray.origin), direction(ray.direction);
        glm::dvec3 inverse{};
        int z = 0;
        for (int k = 0; k < 3; ++k)
        {
            if (std::abs(direction[k]) > std::abs(direction[z]))
                z = k;
            inverse[k] = direction[k] == 0.0 ? 0.0 : 1.0 / direction[k];
        }
        const int x = (z + 1) % 3, y = (z + 2) % 3;
        const double sx = direction[x] / direction[z], sy = direction[y] / direction[z];
        double closest = std::min(ray.tMax, FloatMax);
        const auto boxHit = [&](const Node& node, double& nearT)
        {
            nearT = ray.tMin;
            double farT = closest;
            for (int k = 0; k < 3; ++k)
            {
                if (direction[k] == 0.0)
                {
                    if (origin[k] < node.lower[k] || origin[k] > node.upper[k])
                        return false;
                    continue;
                }
                const double a = (node.lower[k] - origin[k]) * inverse[k];
                const double b = (node.upper[k] - origin[k]) * inverse[k];
                nearT = std::max(nearT, std::min(a, b));
                farT = std::min(farT, std::max(a, b));
                if (nearT > farT)
                    return false;
            }
            return true;
        };

        struct Pending { uint32 node; double nearT; };
        Pending stack[MaxDepth + 1];
        double rootT;
        if (!boxHit(m_nodes.front(), rootT))
            return false;
        uint32 size = 0;
        stack[size++] = {0, rootT};
        while (size)
        {
            const Pending current = stack[--size];
            if (current.nearT > closest)
                continue;
            const Node& node = m_nodes[current.node];
            if (node.count == 0)
            {
                Pending a{node.first, 0}, b{node.first + 1, 0};
                const bool left = boxHit(m_nodes[a.node], a.nearT);
                const bool right = boxHit(m_nodes[b.node], b.nearT);
                if (left && right && a.nearT < b.nearT)
                    std::swap(a, b);
                if (left)
                    stack[size++] = a;
                if (right)
                    stack[size++] = b;
                continue;
            }
            for (uint32 i = node.first; i < node.first + node.count; ++i)
            {
                // Shear along the dominant ray axis. The projected edge functions
                // use the same pair of vertices from either side of a shared edge.
                const Primitive& p = m_primitives[i];
                const auto a = glm::dvec3(p.a) - origin;
                const auto b = glm::dvec3(p.b) - origin;
                const auto c = glm::dvec3(p.c) - origin;
                const double ax = a[x] - sx * a[z], ay = a[y] - sy * a[z];
                const double bx = b[x] - sx * b[z], by = b[y] - sy * b[z];
                const double cx = c[x] - sx * c[z], cy = c[y] - sy * c[z];
                const double w = bx * cy - by * cx;
                const double u = cx * ay - cy * ax;
                const double v = ax * by - ay * bx;
                if ((w < 0 || u < 0 || v < 0) && (w > 0 || u > 0 || v > 0))
                    continue;
                const double det = w + u + v;
                if (det == 0.0)
                    continue;
                const double t = (w * a[z] + u * b[z] + v * c[z]) / (det * direction[z]);
                if (!(t >= ray.tMin && t <= closest) || (t == closest && p.index >= hit.triangle))
                    continue;
                closest = t;
                hit = {p.index, static_cast<float>(t), static_cast<float>(u / det), static_cast<float>(v / det)};
            }
        }
        return hit.triangle != ~0u;
    }

    void TestBvh()
    {
        const auto require = [](bool ok, const char* message)
        {
            if (!ok)
                throw std::runtime_error(message);
        };
        const auto triangle = [](Vec3 a, Vec3 b, Vec3 c)
        {
            Triangle result{};
            result.v[0].position = a;
            result.v[1].position = b;
            result.v[2].position = c;
            return result;
        };
        const float nan = std::numeric_limits<float>::quiet_NaN();
        const float infinity = std::numeric_limits<float>::infinity();
        const Ray center{{0.25f, 0.5f, 0}, {0, 0, 2}, 1, 1};
        Hit hit{};
        const auto miss = [&](const Bvh& tree, const Ray& ray)
        {
            hit = {4, 5, 6, 7};
            require(!tree.Intersect(ray, hit) && hit.triangle == ~0u && hit.t == Hit{}.t &&
                    hit.u == 0 && hit.v == 0, "BVH miss did not clear output");
        };
        std::vector<Triangle> triangles;
        miss(Bvh(triangles), center);
        triangles.push_back(triangle({0, 0, 1}, {1, 2, 1}, {2, 4, 1}));
        triangles.push_back(triangle({nan, 0, 1}, {1, 0, 1}, {0, 1, 1}));
        miss(Bvh(triangles), center);
        triangles.push_back(triangle({0, 0, 2}, {1, 0, 2}, {0, 1, 2}));
        triangles.push_back(triangle({1, 1, 2}, {0, 1, 2}, {1, 0, 2}));
        triangles.push_back(triangle({2, 0, 2}, {3, 0, 2}, {2, 1, 2}));
        const Bvh sheet(triangles);
        require(sheet.Intersect(center, hit) && hit.triangle == 2 && hit.t == 1 &&
                hit.u == 0.25f && hit.v == 0.5f, "BVH interval or barycentrics");
        require(sheet.Intersect({{0, 0, 4}, {-0.0f, 0, -1}, 0, infinity}, hit) &&
                hit.triangle == 2 && hit.t == 2, "BVH back face or vertex");
        for (int i = 0; i <= 128; ++i)
        {
            const float f = i / 128.0f;
            require(sheet.Intersect({{f, 1 - f, 0}, {0, 0, 1}}, hit) && hit.triangle == 2,
                    "BVH shared edge crack or unstable tie");
        }
        miss(sheet, {{1.5f, 0.25f, 0}, {0, 0, 1}});
        miss(sheet, {{0, 0, 2}, {1, 0, 0}});
        miss(sheet, {center.origin, center.direction, 0, 0.99f});
        miss(sheet, {center.origin, center.direction, 1.01f, 3});
        miss(sheet, {center.origin, center.direction, 2, 1});
        miss(sheet, {center.origin, center.direction, 0, nan});
        miss(sheet, {center.origin, Vec3(0.0f)});
        miss(sheet, {center.origin, {0, 0, infinity}});
        miss(sheet, {{0, nan, 0}, center.direction});

        // Independent Moller-Trumbore scan over overlapping, non-axis-aligned triangles.
        std::mt19937 random(11939);
        const auto sample = [&]() { return static_cast<float>(random() >> 8) / 8388608.0f - 1.0f; };
        const auto point = [&]() { return Vec3{sample(), sample(), sample()}; };
        triangles.clear();
        for (int i = 0; i < 256; ++i)
        {
            const Vec3 a = point();
            const Vec3 b = a + point() * 0.6f;
            triangles.push_back(triangle(a, b, a + point() * 0.6f));
        }
        const Bvh tree(triangles);
        int hits = 0;
        for (int i = 0; i < 2048; ++i)
        {
            const Vec3 origin = point() * 2.0f;
            const Ray ray{origin, point() - origin, i % 2 ? 0.5f : 0.0f, i % 3 ? 2.0f : 0.8f};
            double nearest = ray.tMax;
            Hit expected{};
            for (uint32 j = 0; j < triangles.size(); ++j)
            {
                const auto& vertices = triangles[j].v;
                const glm::dvec3 a(vertices[0].position), d(ray.direction);
                const auto e1 = glm::dvec3(vertices[1].position) - a;
                const auto e2 = glm::dvec3(vertices[2].position) - a;
                const auto p = glm::cross(d, e2);
                const double det = glm::dot(e1, p);
                if (det == 0)
                    continue;
                const auto s = glm::dvec3(origin) - a;
                const auto q = glm::cross(s, e1);
                const double u = glm::dot(s, p) / det, v = glm::dot(d, q) / det;
                const double t = glm::dot(e2, q) / det;
                if (u < 0 || v < 0 || u + v > 1 || t < ray.tMin || t > nearest)
                    continue;
                nearest = t;
                expected = {j, static_cast<float>(t), static_cast<float>(u), static_cast<float>(v)};
            }
            const bool found = tree.Intersect(ray, hit);
            require(found == (expected.triangle != ~0u) && hit.triangle == expected.triangle &&
                    std::abs(hit.t - expected.t) < 1e-6f && std::abs(hit.u - expected.u) < 1e-6f &&
                    std::abs(hit.v - expected.v) < 1e-6f, "BVH disagrees with brute force");
            hits += found ? 1 : 0;
        }
        require(hits > 0 && hits < 2048, "BVH randomized case lacks coverage");
    }
}
