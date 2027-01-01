#pragma once

#include "Scene.h"

namespace RVX::Reference
{
    // Immutable position snapshot. Hit indices refer to the original triangle order.
    class Bvh
    {
    public:
        explicit Bvh(const std::vector<Triangle>& triangles);

        // Two-sided, closed interval [tMin, tMax]. A miss resets hit to Hit{}.
        [[nodiscard]] bool Intersect(const Ray& ray, Hit& hit) const noexcept;

    private:
        struct Node
        {
            Vec3 lower;
            uint32 first; // First of two adjacent children, or first primitive.
            Vec3 upper;
            uint32 count; // Zero for internal nodes.
        };

        struct Primitive
        {
            Vec3 a, b, c;
            uint32 index;
        };

        std::vector<Node> m_nodes;
        std::vector<Primitive> m_primitives;
    };

    void TestBvh();
}
