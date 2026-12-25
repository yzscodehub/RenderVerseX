#pragma once

#include "Core/MathTypes.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace RVX::Bay
{
    // Only the derived identity crosses from sample to render thread.
    // The render snapshot independently supplies every measured transform.
    inline std::atomic<uint64> s_cartId{0};

    inline Vec3 CartCenter(uint32 panel, uint64 tick)
    {
#if defined(RVX_BAY_BUDGET)
        const auto warm=WarmupTicks();
        tick=tick>warm ? tick-warm : 1;
#endif
#if defined(RVX_BAY_PARKED)
        // Display control only. The Northline manifest admits tick 120,
        // so hold position B after entry instead of recording a return.
        if (tick > 48) tick = 48;
#endif
        const float t = tick <= 24 || tick >= 96 ? 0.0f :
            tick >= 48 && tick <= 72 ? 1.0f :
            float(tick < 48 ? tick-24 : 96-tick) / 24.0f;
        const float u = t*t*(3.0f-2.0f*t);
        return panel == 2 ? Vec3(-2.65f+0.45f*u,0,-0.55f)
                          : Vec3(-3.05f+0.24f*u,0, 0.60f);
    }

#if defined(RVX_BAY_CART_SAMPLE)
    static SceneECS::SceneEntityRef s_root{};
    static SceneECS::LocalTransform s_authored{};
    static Vec3 s_anchor{};
    static uint32 s_panel=0;

    inline bool MoveCart(SampleContext& context, uint64 tick)
    {
#if defined(RVX_BAY_BUDGET)
        const uint32 limit=WarmupTicks()+120u;
#else
        const uint32 limit=120;
#endif
        if (tick < 1 || tick > limit || !s_root.IsValid() ||
            context.scene.GetEntityRef(s_root.entity) != s_root) return false;
        const auto* current = context.scene.GetRegistry().TryGet<SceneECS::LocalTransform>(s_root.entity);
        if (!current || current->rotation != s_authored.rotation || current->scale != s_authored.scale)
            return false;
        auto pose=s_authored;
        pose.translation += CartCenter(s_panel,tick)-s_anchor;
        return current->translation==pose.translation ||
               context.scene.SetLocalTransform(s_root.entity,pose);
    }

    inline bool BindCart(SampleContext& context, const LoadedSampleModel& model, Vec3 anchor)
    {
        char setting[24]{};
        size_t length=0;
        if (getenv_s(&length,setting,sizeof(setting),"RVX_G291_PANEL") || !length)
            return false;
        const std::string_view panel(setting);
        if (panel=="floor") s_panel=2;
        else if (panel=="seam") s_panel=3;
        else return false;
        const auto root=model.GetRootEntityRef();
        if (!root.IsValid() || !model.IsFullyResident() || s_cartId.load()) return false;
        const auto& registry=context.scene.GetRegistry();
        const auto* authored=registry.TryGet<SceneECS::LocalTransform>(root.entity);
        if (!authored) return false;
        uint64 id=0;
        for (const auto member : model.status.members)
        {
            if (!registry.TryGet<SceneECS::Mesh>(member)) continue;
            if (id) return false;
            id=EcsFrozenSceneBridge::DeriveRenderId(SceneECS::MakeFrozenSceneObjectId(
                root.sceneRuntimeId, member, SceneECS::FrozenSceneObjectType::Mesh));
        }
        if (!id) return false;
        s_root=root;
        s_authored=*authored;
        s_anchor=anchor;
        s_cartId.store(id,std::memory_order_release);
        std::printf("G292Cart %llu %llu %llu\n",
            static_cast<unsigned long long>(root.sceneRuntimeId.GetValue()),
            static_cast<unsigned long long>(root.entity.GetPackedValue()),
            static_cast<unsigned long long>(id));
        return MoveCart(context,1);
    }
#else
    inline bool RecordCart(const RenderPassRecordContext& context, uint32 panel,
                           const RayTracingSceneManager& manager)
    {
        const uint64 id=s_cartId.load(std::memory_order_acquire);
        if (!id || !context.renderScene || (panel!=2 && panel!=3)) return false;
        const auto& records=manager.GetPreparedTLASStructuralSignature().records;
        uint32 index=RVX_INVALID_INDEX;
        for (uint32 i=0; i<records.size(); ++i)
        {
            if (records[i].entityId!=id) continue;
            if (index!=RVX_INVALID_INDEX) return false;
            index=i;
        }
        if (index==RVX_INVALID_INDEX || !records[index].materialId) return false;
        const RenderObject* cart=nullptr;
        for (const auto& obj : context.renderScene->GetObjects())
        {
            if (obj.entityId!=id) continue;
            if (cart || !obj.visible || !obj.drawable || obj.HasSkinningData()) return false;
            cart=&obj;
        }
        if (!cart) return false;
        const Vec3 center=cart->bounds.GetCenter();
        const Vec3 floorCenter(center.x,cart->bounds.GetMin().y,center.z);
        const uint64 tick=uint64(context.effectTime.simulationTick)+1;
#if !defined(RVX_BAY_BUDGET)
        const Vec3 translation(cart->worldMatrix[3]);
        std::printf("G292Pose %llu %llu %llu %llu %u %llu %.9g %.9g %.9g %.9g %.9g %.9g\n",
            static_cast<unsigned long long>(context.identity.frameSequence),
            static_cast<unsigned long long>(tick),static_cast<unsigned long long>(id),
            static_cast<unsigned long long>(cart->objectRevision),index,
            static_cast<unsigned long long>(records[index].materialId),
            floorCenter.x,floorCenter.y,floorCenter.z,translation.x,translation.y,translation.z);
#endif
        return glm::length(floorCenter-CartCenter(panel,tick)) < 0.002f;
    }
#endif
}
