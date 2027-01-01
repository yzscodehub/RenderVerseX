#pragma once

#include "Render/Renderer/RenderScene.h"
#include "Render/Renderer/ViewData.h"
#include "Resources/RenderResourceRegistry.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_set>
#include <vector>

namespace RVX::SceneGIScreen::Detail
{
    // A screen segment can bypass the TLAS only if it misses every interface,
    // including those outside the frustum and those omitted from RT admission.
    class InterfaceBounds
    {
    public:
        static constexpr uint32 RVX_CAPACITY = 256;

        [[nodiscard]] bool Cover(const RenderObject& object, const RenderResourceRegistry& registry,
                                 const ViewData& view)
        {
            if (!m_seen.insert(&object).second)
                return true; // The uploaded bounds enclose every submesh of this instance.
            const auto* mesh = registry.ResolveMesh(object.mesh);
            if (!mesh || !object.drawable || !object.meshContentRevision ||
                object.meshContentRevision != registry.GetContentRevision(object.mesh) ||
                !object.previousWorldMatrixValid || object.previousWorldMatrix != object.worldMatrix ||
                object.HasSkinningData() || !HasStaticPositions(*mesh, view))
                return false;
            AABB world;
            if (!Transform(mesh->uploadedPositionBounds, object.worldMatrix, world))
                return false;
            if (m_boxes.size() < RVX_CAPACITY)
                m_boxes.push_back(world);
            else
                Merge(world);
            return true;
        }

        [[nodiscard]] const std::vector<AABB>& Boxes() const noexcept { return m_boxes; }

    private:
        static bool HasStaticPositions(const RenderMeshResourceData& mesh, const ViewData& view)
        {
            using Stream = RenderMeshBufferSemantic;
            if (!mesh.createInfo.vertexCount || !mesh.uploadedPositionBounds.IsValid() ||
                std::any_of(mesh.vegetationWindSubmeshes.begin(), mesh.vegetationWindSubmeshes.end(),
                            [](uint8 weighted) { return weighted != 0; }))
                return false;
            bool position = false;
            for (const auto& stream : mesh.buffers)
            {
                // The upload-time wind classifier does not cover every index format.
                if (stream.semantic == Stream::BoneIndices || stream.semantic == Stream::BoneWeights ||
                    (stream.semantic == Stream::UV1 && view.HasVegetationWind()))
                    return false;
                if (stream.semantic != Stream::Position) continue;
                if (position || !stream.buffer || stream.buffer->GetStride() != sizeof(Vec3) ||
                    stream.buffer->GetSize() / sizeof(Vec3) < mesh.createInfo.vertexCount ||
                    !HasFlag(stream.buffer->GetUsage(), RHIBufferUsage::Vertex))
                    return false;
                position = true;
            }
            return position;
        }

        static bool Transform(const AABB& bounds, const Mat4& matrix, AABB& result)
        {
            if (matrix[0][3] != 0 || matrix[1][3] != 0 || matrix[2][3] != 0 || matrix[3][3] != 1)
                return false;
            // Interval evaluation covers rotations, reflections, nonuniform scale
            // and shear. Bound rounding by the pre-cancellation magnitude and
            // include the ray origin offset and minimum tracing distance.
            for (int axis = 0; axis < 3; ++axis)
            {
                double lo = matrix[3][axis], hi = lo, scale = std::abs(lo);
                for (int j = 0; j < 3; ++j)
                {
                    const double coefficient = matrix[j][axis];
                    const double a = coefficient * bounds.GetMin()[j];
                    const double b = coefficient * bounds.GetMax()[j];
                    if (!std::isfinite(a) || !std::isfinite(b)) return false;
                    lo += (std::min)(a, b);
                    hi += (std::max)(a, b);
                    scale += (std::max)(std::abs(a), std::abs(b));
                }
                const double pad = 0.005 + 16.0 * std::numeric_limits<float>::epsilon() * scale;
                if (!std::isfinite(scale) || scale + pad > (std::numeric_limits<float>::max)())
                    return false;
                result.GetMin()[axis] = static_cast<float>(lo - pad);
                result.GetMax()[axis] = static_cast<float>(hi + pad);
            }
            return true;
        }

        void Merge(const AABB& world)
        {
            // Keep the bounded shader loop conservative. Choose the existing
            // box requiring the least additional total extent, with stable ties.
            double least = (std::numeric_limits<double>::max)();
            size_t best = 0;
            for (size_t i = 0; i < m_boxes.size(); ++i)
            {
                double cost = 0;
                for (int axis = 0; axis < 3; ++axis)
                {
                    cost += (std::max)(0.0, double(m_boxes[i].GetMin()[axis]) - world.GetMin()[axis]);
                    cost += (std::max)(0.0, double(world.GetMax()[axis]) - m_boxes[i].GetMax()[axis]);
                }
                if (cost < least)
                {
                    best = i;
                    least = cost;
                }
            }
            m_boxes[best].Expand(world);
        }

        std::unordered_set<const RenderObject*> m_seen;
        std::vector<AABB> m_boxes;
    };
}
