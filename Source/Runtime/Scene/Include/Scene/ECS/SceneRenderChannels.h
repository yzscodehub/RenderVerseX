#pragma once

/**
 * @file SceneRenderChannels.h
 * @brief Collects what the modules hand to the renderer in one frame.
 */

#include "ECS/Registry.h"
#include "RenderContracts/RenderChannel.h"
#include "Scene/ECS/Fragments.h"

#include <memory>
#include <typeindex>
#include <unordered_map>
#include <vector>

namespace RVX::SceneECS
{
    class SceneRenderChannels final
    {
    public:
        explicit SceneRenderChannels(const ECS::Registry& registry) : m_registry(registry) {}

        /**
         * @brief Show an entity in this frame. Call it in the Feature phase of every frame.
         *
         * An entity that is left out, or that is about to be destroyed, is not in the picture.
         * @param revision Must grow when the value changes. The sum of the write versions of the
         *                 fragments that the value is made of does.
         * @param makeValue Returns the value. Only called for a new revision.
         */
        template<typename T, typename MakeValue>
        bool Publish(ECS::EntityHandle entity, uint64 revision, MakeValue&& makeValue)
        {
            const auto* state = m_registry.TryGet<EntityLifecycleState>(entity);
            if (state == nullptr || state->phase != EntityLifecyclePhase::Alive)
            {
                return false;
            }
            Channel<T>& channel = GetChannel<T>();
            const auto [position, isNew] = channel.index.try_emplace(entity, channel.items.size());
            if (isNew)
            {
                channel.items.push_back({.source = {.sceneRuntimeId = m_registry.GetSceneRuntimeId().GetValue(),
                                                    .entitySlot = entity.GetIndex(),
                                                    .entityGeneration = entity.GetGeneration()},
                                         .revision = revision,
                                         .value = makeValue()});
                channel.entities.push_back({entity, m_frame});
                channel.frozen.reset();
                return true;
            }
            RenderChannelItem<T>& item = channel.items[position->second];
            channel.entities[position->second].lastFrame = m_frame;
            if (item.revision != revision)
            {
                item.revision = revision;
                item.value = makeValue();
                channel.frozen.reset();
            }
            return true;
        }

        /** @brief Close this frame. Channels that did not change share their data with the last one. */
        [[nodiscard]] RenderChannelSet Freeze();

    private:
        struct Entry
        {
            ECS::EntityHandle entity;
            uint64 lastFrame = 0;
        };

        class IChannel
        {
        public:
            virtual ~IChannel() = default;
            virtual void Freeze(uint64 frame, RenderChannelSet& destination) = 0;
        };

        template<typename T>
        class Channel final : public IChannel
        {
        public:
            void Freeze(uint64 frame, RenderChannelSet& destination) override
            {
                RemoveLeftOut(frame);
                if (items.empty())
                {
                    return;
                }
                if (frozen == nullptr)
                {
                    frozen = std::make_shared<const RenderChannelItems<T>>(items);
                }
                destination.Set<T>(frozen);
            }

            // The entity at a position belongs to the item at the same position.
            std::vector<RenderChannelItem<T>> items;
            std::vector<Entry> entities;
            std::unordered_map<ECS::EntityHandle, size_t> index;
            std::shared_ptr<const RenderChannelItems<T>> frozen;

        private:
            void RemoveLeftOut(uint64 frame)
            {
                size_t kept = 0;
                for (size_t i = 0; i < entities.size(); ++i)
                {
                    if (entities[i].lastFrame != frame)
                    {
                        index.erase(entities[i].entity);
                        continue;
                    }
                    if (kept != i)
                    {
                        items[kept] = std::move(items[i]);
                        entities[kept] = entities[i];
                        index[entities[kept].entity] = kept;
                    }
                    ++kept;
                }
                if (kept != entities.size())
                {
                    items.erase(items.begin() + static_cast<ptrdiff_t>(kept), items.end());
                    entities.resize(kept);
                    frozen.reset();
                }
            }
        };

        template<typename T>
        [[nodiscard]] Channel<T>& GetChannel()
        {
            std::unique_ptr<IChannel>& channel = FindOrAdd(typeid(T));
            if (channel == nullptr)
            {
                channel = std::make_unique<Channel<T>>();
            }
            return static_cast<Channel<T>&>(*channel);
        }
        [[nodiscard]] std::unique_ptr<IChannel>& FindOrAdd(std::type_index type);

        const ECS::Registry& m_registry;
        std::vector<std::pair<std::type_index, std::unique_ptr<IChannel>>> m_channels;
        uint64 m_frame = 1;
    };
} // namespace RVX::SceneECS
