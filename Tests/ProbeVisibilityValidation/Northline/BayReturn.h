#pragma once

#include "BayCart.h"
#include "Render/RayTracing/RayTracingSceneManager.h"
#include "Render/Renderer/RenderScene.h"

#include <cmath>
#include <cstring>
#include <limits>
#include <type_traits>
#include <vector>

namespace RVX::Bay
{
    // Only the authored rigid cart may change in this isolated host.
    // Its revision is monotonic even when every meaningful input returns
    // to the initial value. Compare the actual transform and all handles.
    struct ReturnObject
    {
        Mat4 world{};
        RenderResourceHandle mesh{}, material{}, fallbackMesh{}, fallbackMaterial{};
        uint64 id{}, revision{}, meshRevision{};
        uint32 layers{}, flags{};
        bool drawable{}, visible{}, castsShadow{}, receivesShadow{};
        bool operator==(const ReturnObject&) const = default;

        static ReturnObject Capture(const RenderObject& obj, uint64 cart)
        {
            return {obj.worldMatrix, obj.mesh, obj.material, obj.fallbackMesh, obj.fallbackMaterial,
                    obj.entityId, obj.entityId == cart ? 0 : obj.objectRevision, obj.meshContentRevision,
                    obj.layerMask, obj.flags, obj.drawable, obj.visible, obj.castsShadow, obj.receivesShadow};
        }
    };

    struct ReturnInputs
    {
        uint64 cart=0;
        uint32 seed=0;
        float32 intensity=0;
        Mat4 camera{}, firstJitter{};
        std::vector<ReturnObject> objects;
        RayTracingTLASStructuralSignature structure;
        std::vector<RayTracingInstanceMaterialMetadata> materials;
        std::vector<RayTracingInstanceAlphaMetadata> geometry;

        void Capture(const RenderPassRecordContext& ctx, const RayTracingSceneManager& manager,
                     uint32 scramble, float32 candela)
        {
            cart=s_cartId.load(std::memory_order_acquire);
            seed=scramble;
            intensity=candela;
            camera=ctx.view.viewProjectionMatrix;
            firstJitter=ctx.view.jitteredViewProjectionMatrix;
            const auto& scene=ctx.renderScene->GetObjects();
            objects.reserve(scene.size());
            for (const auto& obj : scene)
                objects.push_back(ReturnObject::Capture(obj,cart));
            structure=manager.GetPreparedTLASStructuralSignature();
            materials=manager.GetMaterialRecords();
            geometry=manager.GetGeometryRecords();
        }

        template<class T>
        static bool Identical(const std::vector<T>& a, const std::vector<T>& b)
        {
            static_assert(std::is_trivially_copyable_v<T>);
            return !a.empty() && a.size()==b.size() &&
                std::memcmp(a.data(),b.data(),a.size()*sizeof(T)) == 0;
        }

        bool Matches(const RenderPassRecordContext& ctx, const RayTracingSceneManager& manager,
                     uint32 scramble, float32 candela, bool perturb) const
        {
            if (!cart || cart!=s_cartId.load(std::memory_order_acquire) ||
                seed!=scramble || intensity!=candela || camera!=ctx.view.viewProjectionMatrix ||
                firstJitter!=ctx.view.jitteredViewProjectionMatrix ||
                structure!=manager.GetPreparedTLASStructuralSignature() ||
                !Identical(materials,manager.GetMaterialRecords()) ||
                !Identical(geometry,manager.GetGeometryRecords()))
                return false;
            const auto& scene=ctx.renderScene->GetObjects();
            if (objects.size()!=scene.size()) return false;
            uint32 cartCount=0;
            for (size_t i=0; i<objects.size(); ++i)
            {
                const auto& input=scene[i];
                if (input.HasSkinningData()) return false;
                auto current=ReturnObject::Capture(input,cart);
                if (current.id==cart)
                {
                    ++cartCount;
                    // Fault-injection arm only. Never modify the actual ECS
                    // or render snapshot, nor the field used as the oracle.
                    if (perturb)
                    {
                        auto& x=current.world[3][0];
                        x=std::nextafter(x,std::numeric_limits<float32>::infinity());
                    }
                }
                if (current != objects[i]) return false;
            }
            return cartCount==1;
        }

        uint32 RetainedBytes() const
        {
            const auto bytes=sizeof(ReturnInputs)+objects.capacity()*sizeof(ReturnObject)+
                structure.records.capacity()*sizeof(RayTracingTLASStructuralRecord)+
                materials.capacity()*sizeof(RayTracingInstanceMaterialMetadata)+
                geometry.capacity()*sizeof(RayTracingInstanceAlphaMetadata);
            return static_cast<uint32>(bytes);
        }
    };
}
